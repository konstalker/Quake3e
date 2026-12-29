/*
===========================================================================
This file is part of Quake3e, licensed under the GNU General Public License,
version 2 or (at your option) any later version.
===========================================================================
*/

#include "client.h"
#include "../qcommon/frame_pacing.h"
#include <setjmp.h>

// The VM still builds a scene on the game thread. The renderer owns all
// driver calls for a published frame, including both eyes and the present.
// One slot per owner (building, pending, replaying) means publish never waits
// for a free slot or draws an older frame just because it was queued first.
#define RENDER_FRAME_BYTES (2 * 1024 * 1024)

typedef enum {
	DRAW_BEGIN, DRAW_CLEAR, DRAW_ENTITY, DRAW_POLYS, DRAW_LIGHT, DRAW_ADDITIVE,
	DRAW_LINEAR, DRAW_SCENE, DRAW_COLOR, DRAW_PIC, DRAW_BLOOM, DRAW_THROTTLE, DRAW_CONTROL
} drawOp_t;

typedef struct {
	drawOp_t op;
	unsigned int size;
} drawHeader_t;

typedef struct { refEntity_t ent; qboolean intShaderTime; } drawEntity_t;
typedef struct { qhandle_t shader; int numVerts, num; polyVert_t verts[]; } drawPolys_t;
typedef struct { vec3_t start, end; float intensity, r, g, b; } drawLight_t;
typedef struct { vec4_t rgba; qboolean reset; } drawColor_t;
typedef struct { float x, y, w, h, s1, t1, s2, t2; qhandle_t shader; } drawPic_t;

typedef struct {
	unsigned int used;
	qboolean overflow, minimized, speeds;
	float timescale;
	unsigned int epoch;
	uint64_t firstControl;
	int64_t started, published;
	union { double align; byte bytes[RENDER_FRAME_BYTES]; } data;
} drawFrame_t;

#define RENDER_CONTROLS 64

typedef enum { RENDER_REMAP, RENDER_LIGHTING, RENDER_GAMMA } renderControlOp_t;
typedef struct {
	renderControlOp_t op;
	qboolean allow, hasOffset;
	float gamma;
	char oldShader[MAX_QPATH], newShader[MAX_QPATH], offset[MAX_CVAR_VALUE_STRING];
} renderControl_t;

#if defined(_MSC_VER)
#define RENDER_TLS __declspec(thread)
#else
#define RENDER_TLS __thread
#endif

static RENDER_TLS qboolean onRenderer;
static RENDER_TLS const drawFrame_t *renderingFrame;
static RENDER_TLS jmp_buf renderAbort;

static refexport_t renderAPI;
static drawFrame_t frames[3];
static drawFrame_t *building; // game thread only
static sysThread_t *renderThread;
static sysWake_t *renderWake, *renderStarted;
static sysMutex_t *renderMutex;
static qboolean available, forceSync, gammaPending, skipDraw;
static unsigned int resourceEpoch;
static int64_t buildEstimate;
static framePacer_t syncDisplay;
static struct {
	unsigned int barriers, cacheHits, misses, preloaded;
	int64_t barrierUs, barrierPeak, loadUs, loadPeak;
} renderProfile; // game thread only

// A server VM can set shared cvars on the physics thread. Route render
// changes to the window owner without handing OpenGL to the server VM.
static struct {
	char name[MAX_STRING_CHARS], value[MAX_STRING_CHARS];
	qboolean force;
} renderCvars[16];
static int numRenderCvars; // protected by the engine lock, not the mailbox lock

void CL_DeferRenderCvar( const char *name, const char *value, qboolean force ) {
	int i;
	for ( i = 0; i < numRenderCvars; i++ ) {
		if ( !Q_stricmp( name, renderCvars[i].name ) )
			break;
	}
	if ( i == ARRAY_LEN( renderCvars ) || strlen( name ) >= sizeof( renderCvars[i].name ) ||
		strlen( value ) >= sizeof( renderCvars[i].value ) ) {
		Com_Printf( S_COLOR_YELLOW "Cannot defer renderer cvar %s\n", name );
		return;
	}
	Q_strncpyz( renderCvars[i].name, name, sizeof( renderCvars[i].name ) );
	Q_strncpyz( renderCvars[i].value, value, sizeof( renderCvars[i].value ) );
	renderCvars[i].force = force;
	if ( i == numRenderCvars )
		numRenderCvars++;
}

// The mutex protects ownership swaps and small messages only, never drawing.
static struct {
	drawFrame_t *pending, *replaying, *builder;
	int rate;
	int64_t deadline;
	qboolean stop, bound;
	qboolean error, failed;
	uint64_t controlRead, controlWrite;
	renderControl_t controls[RENDER_CONTROLS];
	errorParm_t errorCode;
	char errorMessage[MAXPRINTMSG];
	char log[2 * MAXPRINTMSG];
	int logSize;
	char presentMode[32];
	qboolean presentChanged, swapChanged, swapActive, disableBloom;
	int frontMsec, backMsec;
	unsigned int completed, replaced, recorded, skipped, controlsRun;
	uint64_t recordedBytes;
	int64_t ageSum, agePeak;
} mailbox;

qboolean CL_GameTicks( void ) {
	return cls.state == CA_ACTIVE && !clc.demoplaying && !CL_VideoRecording();
}

qboolean CL_OnRenderThread( void ) {
	return onRenderer;
}

qboolean CL_RenderWorkerActive( void ) {
	return renderThread != NULL;
}

qboolean CL_RecordingDraws( void ) {
	return building != NULL;
}

qboolean CL_RenderDrawSkipped( void ) {
	return skipDraw;
}

qboolean CL_RenderMinimized( void ) {
	return renderingFrame ? renderingFrame->minimized : gw_minimized;
}

int CL_RenderMilliseconds( void ) {
	return Sys_Milliseconds() * (renderingFrame ? renderingFrame->timescale : com_timescale->value);
}

void CL_RenderLog( const char *text ) {
	size_t size = strlen( text ) + 1;
	Sys_LockMutex( renderMutex );
	if ( size <= sizeof( mailbox.log ) - mailbox.logSize ) {
		Com_Memcpy( mailbox.log + mailbox.logSize, text, size );
		mailbox.logSize += (int)size;
	}
	Sys_UnlockMutex( renderMutex );
}

void NORETURN CL_RenderError( errorParm_t code, const char *message ) {
	Sys_LockMutex( renderMutex );
	mailbox.error = mailbox.failed = qtrue;
	mailbox.errorCode = code;
	Q_strncpyz( mailbox.errorMessage, message, sizeof( mailbox.errorMessage ) );
	mailbox.stop = qtrue;
	mailbox.pending = NULL;
	Sys_UnlockMutex( renderMutex );
	Q_longjmp( renderAbort, 1 );
}

void CL_RenderPresentMode( const char *value ) {
	Sys_LockMutex( renderMutex );
	Q_strncpyz( mailbox.presentMode, value, sizeof( mailbox.presentMode ) );
	mailbox.presentChanged = qtrue;
	Sys_UnlockMutex( renderMutex );
}

void CL_RenderSwapInterval( qboolean active ) {
	Sys_LockMutex( renderMutex );
	mailbox.swapChanged = qtrue;
	mailbox.swapActive = active;
	Sys_UnlockMutex( renderMutex );
}

void CL_RenderDisableBloom( void ) {
	Sys_LockMutex( renderMutex );
	mailbox.disableBloom = qtrue;
	Sys_UnlockMutex( renderMutex );
}

void CL_RequestColorMappings( void ) {
	// WSI can send messages to the window owner while presenting. Never
	// join the renderer inside a focus/monitor notification on that window.
	gammaPending = qtrue;
}

// Only the context owner runs controls. Slot publication and dequeueing
// share the mailbox lock; the actual work does not run under either lock.
static void CL_ApplyRenderControls( uint64_t through ) {
	if ( !renderMutex )
		return;
	for ( ;; ) {
		renderControl_t job;
		Sys_LockMutex( renderMutex );
		if ( mailbox.controlRead >= through || mailbox.controlRead == mailbox.controlWrite || mailbox.failed ) {
			Sys_UnlockMutex( renderMutex );
			return;
		}
		job = mailbox.controls[mailbox.controlRead++ & (RENDER_CONTROLS - 1)];
		mailbox.controlsRun++;
		Sys_UnlockMutex( renderMutex );
		switch ( job.op ) {
		case RENDER_REMAP:
			if ( !renderAPI.RemapRegisteredShader( job.oldShader, job.newShader, job.hasOffset ? job.offset : NULL ) )
				Com_Error( ERR_DROP, "Registered shader changed during a queued remap" );
			break;
		case RENDER_LIGHTING: renderAPI.VertexLighting( job.allow ); break;

		case RENDER_GAMMA: renderAPI.SetGammaValue( job.gamma ); break;
		}
	}
}

static void CL_ReplayDraws( const drawFrame_t *frame ) {
	unsigned int offset;
	CL_ApplyRenderControls( frame->firstControl );
	for ( offset = 0; offset < frame->used; ) {
		const drawHeader_t *h = (const void *)(frame->data.bytes + offset);
		const void *data = h + 1;
		offset += h->size;
		switch ( h->op ) {
		case DRAW_BEGIN: renderAPI.BeginFrame( *(const stereoFrame_t *)data ); break;
		case DRAW_CLEAR: renderAPI.ClearScene(); break;
		case DRAW_ENTITY: {
			const drawEntity_t *d = data;
			renderAPI.AddRefEntityToScene( &d->ent, d->intShaderTime );
			break;
		}
		case DRAW_POLYS: {
			const drawPolys_t *d = data;
			renderAPI.AddPolyToScene( d->shader, d->numVerts, d->verts, d->num );
			break;
		}
		case DRAW_LIGHT:
		case DRAW_ADDITIVE:
		case DRAW_LINEAR: {
			const drawLight_t *d = data;
			if ( h->op == DRAW_LIGHT )
				renderAPI.AddLightToScene( d->start, d->intensity, d->r, d->g, d->b );
			else if ( h->op == DRAW_ADDITIVE )
				renderAPI.AddAdditiveLightToScene( d->start, d->intensity, d->r, d->g, d->b );
			else
				renderAPI.AddLinearLightToScene( d->start, d->end, d->intensity, d->r, d->g, d->b );
			break;
		}
		case DRAW_SCENE: renderAPI.RenderScene( data ); break;
		case DRAW_COLOR: {
			const drawColor_t *d = data;
			renderAPI.SetColor( d->reset ? NULL : d->rgba );
			break;
		}
		case DRAW_PIC: {
			const drawPic_t *d = data;
			renderAPI.DrawStretchPic( d->x, d->y, d->w, d->h, d->s1, d->t1, d->s2, d->t2, d->shader );
			break;
		}
		case DRAW_BLOOM: renderAPI.FinishBloom(); break;
		case DRAW_THROTTLE: renderAPI.ThrottleBackend(); break;
		case DRAW_CONTROL: CL_ApplyRenderControls( *(const uint64_t *)data ); break;
		}
	}
}

static void CL_RenderLoop( void ) {
	framePacer_t display = { 0 };
	for ( ;; ) {
		drawFrame_t *frame;
		int64_t now, delay, age;
		uint64_t through;
		int front = 0, back = 0;

		Sys_LockMutex( renderMutex );
		if ( mailbox.stop ) {
			Sys_UnlockMutex( renderMutex );
			return;
		}
		now = Sys_Microseconds();
		Frame_SetRate( &display, mailbox.rate, now );
		mailbox.deadline = display.deadline;
		frame = mailbox.pending;
		delay = display.deadline - now;
		if ( !frame || delay > 0 ) {
			// A pending/built frame may still need the old version. If there
			// is no such frame, apply controls even when no image is due.
			through = frame ? frame->firstControl :
				(mailbox.builder ? mailbox.builder->firstControl : mailbox.controlWrite);
			if ( mailbox.controlRead < through ) {
				Sys_UnlockMutex( renderMutex );
				CL_ApplyRenderControls( through );
			} else {
				Sys_UnlockMutex( renderMutex );
				if ( frame )
					Sys_WaitWakeTimeout( renderWake, (int)delay );
				else
					Sys_WaitWake( renderWake );
			}
			continue;
		}
		mailbox.replaying = frame;
		mailbox.pending = NULL;
		Frame_Advance( &display, now );
		mailbox.deadline = display.deadline;
		Sys_UnlockMutex( renderMutex );

		renderingFrame = frame;
		CL_ReplayDraws( frame );
		renderAPI.EndFrame( frame->speeds ? &front : NULL, frame->speeds ? &back : NULL );
		age = Sys_Microseconds() - frame->started;
		renderingFrame = NULL;

		Sys_LockMutex( renderMutex );
		mailbox.replaying = NULL;
		mailbox.frontMsec = front;
		mailbox.backMsec = back;
		mailbox.completed++;
		mailbox.ageSum += age;
		mailbox.agePeak = MAX( mailbox.agePeak, age );
		Sys_UnlockMutex( renderMutex );
	}
}

static int CL_RenderWorker( void *unused ) {
	(void)unused;
	onRenderer = qtrue;
	if ( !Q_setjmp( renderAbort ) ) {
		mailbox.bound = GLimp_SetCurrent( qtrue );
		Sys_SignalWake( renderStarted );
		if ( !mailbox.bound )
			return 0;
		CL_RenderLoop();
	} else if ( !mailbox.bound ) {
		Sys_SignalWake( renderStarted );
		return 0;
	}
	renderingFrame = NULL;
	GLimp_SetCurrent( qfalse );
	return 0;
}

static void CL_StopRenderWorker( void ) {
	int64_t start, elapsed;
	qboolean yielded;
	if ( !renderThread )
		return;

	start = Sys_Microseconds();
	Sys_LockMutex( renderMutex );
	mailbox.stop = qtrue;
	mailbox.pending = NULL;
	mailbox.builder = NULL;
	Sys_UnlockMutex( renderMutex );
	Sys_SignalWake( renderWake );
	// During a pinned remote draw only main can change the map or the
	// context. Let the network worker progress while present drains, not
	// while replaying the prefix or mutating renderer/FS state below.
	yielded = cl.draw.active && clc.backendNetwork && !com_sv_running->integer && Com_YieldEngineLock();
	Sys_WaitThread( renderThread );
	if ( yielded )
		Com_LockEngine();
	renderThread = NULL;
	mailbox.replaying = NULL;
	if ( !GLimp_SetCurrent( qtrue ) )
		Com_Error( ERR_FATAL, "Could not restore the graphics context to the main thread" );
	elapsed = Sys_Microseconds() - start;
	renderProfile.barriers++;
	renderProfile.barrierUs += elapsed;
	renderProfile.barrierPeak = MAX( renderProfile.barrierPeak, elapsed );
}

static qboolean CL_StartRenderWorker( void ) {
	if ( renderThread )
		return qtrue;
	if ( !available )
		return qfalse;
	if ( !renderMutex )
		renderMutex = Sys_CreateMutex();
	if ( !renderWake )
		renderWake = Sys_CreateWake();
	if ( !renderStarted )
		renderStarted = Sys_CreateWake();
	if ( renderMutex && renderWake && renderStarted && GLimp_SetCurrent( qfalse ) ) {
		mailbox.stop = qfalse;
		mailbox.bound = qfalse;
		mailbox.deadline = 0;
		renderThread = Sys_CreateThread( "renderer", CL_RenderWorker, NULL );
		if ( renderThread ) {
			qboolean yielded = clc.backendNetwork && !com_sv_running->integer && Com_YieldEngineLock();
			Sys_WaitWake( renderStarted );
			if ( yielded )
				Com_LockEngine();
			if ( mailbox.bound )
				return qtrue;
			CL_StopRenderWorker();
		} else if ( !GLimp_SetCurrent( qtrue ) ) {
			Com_Error( ERR_FATAL, "Could not restore the graphics context to the main thread" );
		}
	}
	available = qfalse;
	Com_Printf( S_COLOR_YELLOW "Render worker unavailable; using synchronous drawing\n" );
	return qfalse;
}

void CL_SyncRenderer( void ) {
	if ( CL_OnRenderThread() )
		Com_Error( ERR_DROP, "Renderer attempted a main-thread operation" );
	CL_StopRenderWorker();
	if ( building && !building->overflow ) {
		const drawFrame_t *prefix = building;
		building = NULL;
		// A legacy call can require a synchronous result mid-frame. Apply
		// the commands already issued before performing that operation.
		if ( !mailbox.failed )
			CL_ReplayDraws( prefix );
	}
	CL_ApplyRenderControls( mailbox.controlWrite );
}

void CL_ForceSyncFrame( void ) {
	CL_SyncRenderer();
	forceSync = qtrue;
}

void CL_AbortRender( void ) {
	building = NULL;
	skipDraw = forceSync = qfalse;
	syncDisplay.rate = 0;
	CL_StopRenderWorker();
	if ( mailbox.failed )
		mailbox.controlRead = mailbox.controlWrite;
	else
		CL_ApplyRenderControls( mailbox.controlWrite );
	SCR_AbortScreen();
}

void CL_CheckRenderEvents( void ) {
	int i, count = numRenderCvars;
	numRenderCvars = 0;
	for ( i = 0; i < count; i++ )
		Cvar_Set2( renderCvars[i].name, renderCvars[i].value, renderCvars[i].force );

	if ( renderMutex ) {
		char log[sizeof( mailbox.log )], error[MAXPRINTMSG], present[sizeof( mailbox.presentMode )];
		int offset, size;
		qboolean hasError, presentChanged, swapChanged, swapActive, disableBloom;
		errorParm_t code;

		Sys_LockMutex( renderMutex );
		size = mailbox.logSize;
		Com_Memcpy( log, mailbox.log, size );
		mailbox.logSize = 0;
		hasError = mailbox.error;
		code = mailbox.errorCode;
		if ( hasError )
			Com_Memcpy( error, mailbox.errorMessage, sizeof( error ) );
		mailbox.error = qfalse;
		presentChanged = mailbox.presentChanged;
		if ( presentChanged )
			Com_Memcpy( present, mailbox.presentMode, sizeof( present ) );
		mailbox.presentChanged = qfalse;
		swapChanged = mailbox.swapChanged;
		swapActive = mailbox.swapActive;
		mailbox.swapChanged = qfalse;
		disableBloom = mailbox.disableBloom;
		mailbox.disableBloom = qfalse;
		Sys_UnlockMutex( renderMutex );

		for ( offset = 0; offset < size; offset += strlen( log + offset ) + 1 )
			Com_Printf( "%s", log + offset );
		if ( hasError ) {
			CL_AbortRender();
			Com_Error( code, "%s", error );
		}
		if ( swapChanged )
			Com_SetSwapIntervalActive( swapActive );
		if ( presentChanged )
			Cvar_Set( "r_presentMode", present );
		if ( disableBloom )
			Cvar_Set( "r_bloom", "0" );
	}
	if ( gammaPending ) {
		gammaPending = qfalse;
		if ( re.SetColorMappings )
			re.SetColorMappings();
	}
}

void CL_ReportRenderQueue( void ) {
	unsigned int completed = 0, replaced = 0, recorded = 0, skipped = 0, controls = 0;
	uint64_t bytes = 0;
	int64_t ageSum = 0, agePeak = 0;
	if ( renderMutex ) {
		Sys_LockMutex( renderMutex );
		completed = mailbox.completed;
		replaced = mailbox.replaced;
		recorded = mailbox.recorded;
		skipped = mailbox.skipped;
		controls = mailbox.controlsRun;
		bytes = mailbox.recordedBytes;
		ageSum = mailbox.ageSum;
		agePeak = mailbox.agePeak;
		mailbox.completed = mailbox.replaced = mailbox.recorded = mailbox.skipped = mailbox.controlsRun = 0;
		mailbox.recordedBytes = mailbox.ageSum = mailbox.agePeak = 0;
		Sys_UnlockMutex( renderMutex );
	}
	if ( completed || recorded || skipped || controls )
		Com_Printf( "Render queue: %u completed, %u superseded, %u recorded, %u uncopied, %u controls, %.0f KiB, age (us avg/peak) %.0f/%.0f\n",
			completed, replaced, recorded, skipped, controls, bytes / 1024.0, completed ? (double)ageSum / completed : 0.0, (double)agePeak );
	if ( renderProfile.barriers || renderProfile.misses || renderProfile.cacheHits || renderProfile.preloaded )
		Com_Printf( "Render resources: %u cached, %u misses, %u preloaded, load (us avg/peak) %.0f/%.0f, %u barriers (us avg/peak) %.0f/%.0f\n",
			renderProfile.cacheHits, renderProfile.misses, renderProfile.preloaded,
			renderProfile.misses ? (double)renderProfile.loadUs / renderProfile.misses : 0.0, (double)renderProfile.loadPeak,
			renderProfile.barriers, renderProfile.barriers ? (double)renderProfile.barrierUs / renderProfile.barriers : 0.0, (double)renderProfile.barrierPeak );
	Com_Memset( &renderProfile, 0, sizeof( renderProfile ) );
}

void CL_BeginRenderTick( void ) {
	int rate, i, tickUs;
	int64_t now;
	qboolean rateChanged;
	skipDraw = qfalse;
	if ( !renderAPI.BeginFrame )
		return;
	if ( !CL_GameTicks() || forceSync || Cvar_CheckGroup( CVG_RENDERER ) ) {
		syncDisplay.rate = 0;
		CL_SyncRenderer();
		return;
	}

	rate = Com_FrameRateMilliHz(); // may query the OS display; window owner only
	if ( CIN_HasVideos() || Cvar_VariableIntegerValue( "r_debugSurface" ) || !CL_StartRenderWorker() ) {
		CL_SyncRenderer();
		// Video shaders and unsupported contexts need synchronous drawing,
		// not an extra GPU submission on every intermediate prediction tick.
		if ( rate > 0 && rate < CL_CmdFPS() * 1000 ) {
			now = Sys_Microseconds();
			Frame_SetRate( &syncDisplay, rate, now );
			if ( now < syncDisplay.deadline )
				skipDraw = qtrue;
			else
				Frame_Advance( &syncDisplay, now );
		} else {
			syncDisplay.rate = 0;
		}
		return;
	}
	syncDisplay.rate = 0;
	tickUs = 1000000 / MAX( 1, CL_CmdFPS() );
	now = Sys_Microseconds();
	Sys_LockMutex( renderMutex );
	rateChanged = mailbox.rate != rate;
	if ( rateChanged ) {
		mailbox.rate = rate;
		mailbox.deadline = 0;
	}
	if ( rate > 0 && rate < CL_CmdFPS() * 1000 && mailbox.deadline && (mailbox.pending || mailbox.replaying) ) {
		int64_t period = 1000000000 / rate;
		int64_t lead = tickUs + MIN( buildEstimate, period / 2 );
		// Refresh a candidate near the display deadline. If the driver
		// overruns, keep a fresh frame without building every game tick.
		if ( now + lead < mailbox.deadline ||
			(mailbox.replaying && mailbox.pending && now >= mailbox.deadline &&
			 now - mailbox.pending->published < 2 * tickUs) ) {
			mailbox.skipped++;
			skipDraw = qtrue;
			Sys_UnlockMutex( renderMutex );
			return;
		}
	}
	for ( i = 0; i < ARRAY_LEN( frames ); i++ ) {
		if ( &frames[i] != mailbox.pending && &frames[i] != mailbox.replaying ) {
			building = &frames[i];
			break;
		}
	}
	building->firstControl = mailbox.controlWrite;
	mailbox.builder = building;
	Sys_UnlockMutex( renderMutex );
	if ( rateChanged )
		Sys_SignalWake( renderWake );
	building->used = 0;
	building->overflow = qfalse;
	building->epoch = resourceEpoch;
	building->started = now;
	building->minimized = gw_minimized;
	building->speeds = com_speeds && com_speeds->integer;
	building->timescale = com_timescale ? com_timescale->value : 1.0f;
}

static void *CL_PushDraw( drawOp_t op, size_t bytes ) {
	drawHeader_t *h;
	size_t space = RENDER_FRAME_BYTES - building->used;
	if ( building->overflow )
		return NULL;
	if ( bytes + sizeof( *h ) > space ) {
		building->overflow = qtrue;
		return NULL;
	}
	h = (void *)(building->data.bytes + building->used);
	h->op = op;
	h->size = PAD( sizeof( *h ) + bytes, sizeof( building->data.align ) );
	building->used += h->size;
	return h + 1;
}

static qboolean CL_EnqueueRenderControl( const renderControl_t *job ) {
	uint64_t sequence, *marker;
	if ( !renderThread )
		return qfalse;
	Sys_LockMutex( renderMutex );
	if ( mailbox.stop || mailbox.controlWrite - mailbox.controlRead == RENDER_CONTROLS ) {
		Sys_UnlockMutex( renderMutex );
		return qfalse;
	}
	mailbox.controls[mailbox.controlWrite & (RENDER_CONTROLS - 1)] = *job;
	sequence = ++mailbox.controlWrite;
	Sys_UnlockMutex( renderMutex );
	if ( building && (marker = CL_PushDraw( DRAW_CONTROL, sizeof( *marker ) )) != NULL )
		*marker = sequence;
	Sys_SignalWake( renderWake );
	return qtrue;
}

static qboolean CL_EnqueueGamma( float gamma ) {
	renderControl_t job = { 0 };
	// Vulkan rebuilds pipelines for this value. Never do that mid-frame
	// or on platforms that need to program the monitor's gamma ramp.
	if ( building || !renderThread || !renderAPI.SetGammaValue || !renderAPI.CanSetColorMappingsAsync ||
		!renderAPI.CanSetColorMappingsAsync() )
		return qfalse;
	job.op = RENDER_GAMMA;
	job.gamma = gamma;
	return CL_EnqueueRenderControl( &job );
}

qboolean CL_QueueRenderGamma( const cvar_t *var, const char *value ) {
	return !(var->flags & CVAR_LATCH) && !Q_stricmp( var->name, "r_gamma" ) && CL_EnqueueGamma( Q_atof( value ) );
}

static void CL_DrawBegin( stereoFrame_t stereo ) {
	stereoFrame_t *d;
	if ( skipDraw )
		return;
	if ( !building ) {
		CL_SyncRenderer();
		renderAPI.BeginFrame( stereo );
	} else if ( (d = CL_PushDraw( DRAW_BEGIN, sizeof( *d ) )) != NULL ) {
		*d = stereo;
	}
}

static void CL_DrawEnd( int *front, int *back ) {
	drawFrame_t *frame = building;
	qboolean wake;
	int64_t buildUs;
	building = NULL;
	if ( skipDraw ) {
		skipDraw = qfalse;
		return;
	}
	if ( !frame ) {
		CL_SyncRenderer();
		renderAPI.EndFrame( front, back );
		forceSync = forceSync && renderAPI.HasPendingCapture && renderAPI.HasPendingCapture();
		return;
	}
	if ( frame->overflow ) {
		static int64_t lastWarning;
		int64_t now = Sys_Microseconds();
		Sys_LockMutex( renderMutex );
		mailbox.builder = NULL;
		Sys_UnlockMutex( renderMutex );
		Sys_SignalWake( renderWake );
		if ( !lastWarning || now - lastWarning >= 1000000 ) {
			lastWarning = now;
			Com_Printf( S_COLOR_YELLOW "Render command buffer full; dropping frame\n" );
		}
		return;
	}

	frame->published = Sys_Microseconds();
	buildUs = frame->published - frame->started;
	buildEstimate = (buildEstimate * 7 + buildUs) / 8;
	Sys_LockMutex( renderMutex );
	mailbox.builder = NULL;
	wake = !mailbox.pending && !mailbox.stop;
	if ( !mailbox.stop && frame->epoch == resourceEpoch ) {
		if ( mailbox.pending )
			mailbox.replaced++;
		mailbox.pending = frame;
		mailbox.recorded++;
		mailbox.recordedBytes += frame->used;
	}
	if ( front )
		*front = mailbox.frontMsec;
	if ( back )
		*back = mailbox.backMsec;
	Sys_UnlockMutex( renderMutex );
	if ( wake )
		Sys_SignalWake( renderWake );
}

static void CL_DrawClear( void ) {
	if ( skipDraw )
		return;
	if ( building )
		CL_PushDraw( DRAW_CLEAR, 0 );
	else {
		CL_SyncRenderer();
		renderAPI.ClearScene();
	}
}

static void CL_DrawEntity( const refEntity_t *ent, qboolean intShaderTime ) {
	drawEntity_t *d;
	if ( skipDraw )
		return;
	if ( !building ) {
		CL_SyncRenderer();
		renderAPI.AddRefEntityToScene( ent, intShaderTime );
	} else if ( (d = CL_PushDraw( DRAW_ENTITY, sizeof( *d ) )) != NULL ) {
		d->ent = *ent;
		d->intShaderTime = intShaderTime;
	}
}

static void CL_DrawPolys( qhandle_t shader, int numVerts, const polyVert_t *verts, int num ) {
	drawPolys_t *d;
	size_t bytes;
	if ( skipDraw )
		return;
	if ( !building ) {
		CL_SyncRenderer();
		renderAPI.AddPolyToScene( shader, numVerts, verts, num );
		return;
	}
	if ( !shader || numVerts <= 0 || num <= 0 || building->overflow )
		return;
	if ( (size_t)numVerts > (RENDER_FRAME_BYTES - sizeof( *d )) / sizeof( *verts ) / (size_t)num ) {
		building->overflow = qtrue;
		return;
	}
	bytes = (size_t)numVerts * num * sizeof( *verts );
	d = CL_PushDraw( DRAW_POLYS, sizeof( *d ) + bytes );
	if ( d ) {
		d->shader = shader;
		d->numVerts = numVerts;
		d->num = num;
		Com_Memcpy( d->verts, verts, bytes );
	}
}

static void CL_RecordLight( drawOp_t op, const vec3_t start, const vec3_t end, float intensity, float r, float g, float b ) {
	drawLight_t *d = CL_PushDraw( op, sizeof( *d ) );
	if ( d ) {
		VectorCopy( start, d->start );
		if ( end )
			VectorCopy( end, d->end );
		d->intensity = intensity;
		d->r = r;
		d->g = g;
		d->b = b;
	}
}

static void CL_DrawLight( const vec3_t org, float intensity, float r, float g, float b ) {
	if ( skipDraw )
		return;
	if ( building )
		CL_RecordLight( DRAW_LIGHT, org, NULL, intensity, r, g, b );
	else {
		CL_SyncRenderer();
		renderAPI.AddLightToScene( org, intensity, r, g, b );
	}
}

static void CL_DrawAdditive( const vec3_t org, float intensity, float r, float g, float b ) {
	if ( skipDraw )
		return;
	if ( building )
		CL_RecordLight( DRAW_ADDITIVE, org, NULL, intensity, r, g, b );
	else {
		CL_SyncRenderer();
		renderAPI.AddAdditiveLightToScene( org, intensity, r, g, b );
	}
}

static void CL_DrawLinear( const vec3_t start, const vec3_t end, float intensity, float r, float g, float b ) {
	if ( skipDraw )
		return;
	if ( building )
		CL_RecordLight( DRAW_LINEAR, start, end, intensity, r, g, b );
	else {
		CL_SyncRenderer();
		renderAPI.AddLinearLightToScene( start, end, intensity, r, g, b );
	}
}

static void CL_DrawScene( const refdef_t *fd ) {
	refdef_t *d;
	if ( skipDraw )
		return;
	if ( !building ) {
		CL_SyncRenderer();
		renderAPI.RenderScene( fd );
	} else if ( (d = CL_PushDraw( DRAW_SCENE, sizeof( *d ) )) != NULL ) {
		*d = *fd;
	}
}

static void CL_DrawColor( const float *rgba ) {
	drawColor_t *d;
	if ( skipDraw )
		return;
	if ( !building ) {
		CL_SyncRenderer();
		renderAPI.SetColor( rgba );
	} else if ( (d = CL_PushDraw( DRAW_COLOR, sizeof( *d ) )) != NULL ) {
		d->reset = !rgba;
		if ( rgba )
			Com_Memcpy( d->rgba, rgba, sizeof( d->rgba ) );
	}
}

static void CL_DrawPic( float x, float y, float w, float h, float s1, float t1, float s2, float t2, qhandle_t shader ) {
	drawPic_t *d;
	if ( skipDraw )
		return;
	if ( !building ) {
		CL_SyncRenderer();
		renderAPI.DrawStretchPic( x, y, w, h, s1, t1, s2, t2, shader );
	} else if ( (d = CL_PushDraw( DRAW_PIC, sizeof( *d ) )) != NULL ) {
		drawPic_t pic = { x, y, w, h, s1, t1, s2, t2, shader };
		*d = pic;
	}
}

static void CL_DrawBloom( void ) {
	if ( skipDraw )
		return;
	if ( building )
		CL_PushDraw( DRAW_BLOOM, 0 );
	else {
		CL_SyncRenderer();
		renderAPI.FinishBloom();
	}
}

static void CL_DrawThrottle( void ) {
	if ( skipDraw )
		return;
	if ( building )
		CL_PushDraw( DRAW_THROTTLE, 0 );
	else {
		CL_SyncRenderer();
		renderAPI.ThrottleBackend();
	}
}

// Resource creation returns a handle to the VM immediately. Cache lookups
// (including missing media the renderer already caches) until registration.
#define RENDER_MEDIA_CACHE 8192

static struct {
	char name[MAX_QPATH];
	refMediaKind_t kind;
	qhandle_t handle;
} mediaCache[RENDER_MEDIA_CACHE];
static struct {
	char name[MAX_QPATH];
	int size;
	fontInfo_t font;
} fontCache[16];

// Only remember real, successful live registration misses. Revisit them
// during registration on the same map/game, after the mod registers media.
static struct {
	char world[MAX_QPATH], game[MAX_QPATH];
	int count;
	struct { refMediaKind_t kind; char name[MAX_QPATH]; } items[32];
} precache;
static qboolean mapRegistration;

static void CL_RememberLateMedia( refMediaKind_t kind, const char *name ) {
	int i;
	if ( !mapRegistration || precache.count == ARRAY_LEN( precache.items ) )
		return;
	for ( i = 0; i < precache.count; i++ ) {
		if ( precache.items[i].kind == kind && !strcmp( precache.items[i].name, name ) )
			return;
	}
	precache.items[i].kind = kind;
	Q_strncpyz( precache.items[i].name, name, sizeof( precache.items[i].name ) );
	precache.count++;
}

static void CL_ClearMediaCache( void ) {
	Com_Memset( mediaCache, 0, sizeof( mediaCache ) );
	Com_Memset( fontCache, 0, sizeof( fontCache ) );
}

static qhandle_t CL_RegisterMedia( refMediaKind_t kind, const char *name, qhandle_t (*reg)(const char *) ) {
	const char *p;
	unsigned int index, probe, hash = 2166136261u;
	qhandle_t handle;
	// Invalid handles need neither a context handoff nor a driver call.
	if ( !name || !*name || strlen( name ) >= MAX_QPATH )
		return 0;
	if ( !available ) {
		CL_SyncRenderer();
		return reg( name );
	}
	for ( p = name; *p; p++ )
		hash = (hash ^ (unsigned char)*p) * 16777619u;
	index = (hash * 4u + kind) & (RENDER_MEDIA_CACHE - 1);
	for ( probe = 0; probe < 32; probe++, index = (index + 1) & (RENDER_MEDIA_CACHE - 1) ) {
		if ( !mediaCache[index].name[0] )
			break;
		if ( mediaCache[index].kind == kind && !strcmp( mediaCache[index].name, name ) )
			return mediaCache[index].handle;
	}
	if ( renderAPI.FindRegisteredMedia && renderAPI.FindRegisteredMedia( kind, name, &handle ) ) {
		renderProfile.cacheHits++;
	} else {
		qboolean live = renderThread != NULL && CL_GameTicks();
		int64_t start, elapsed;
		CL_SyncRenderer();
		start = Sys_Microseconds();
		handle = reg( name );
		if ( live ) {
			elapsed = Sys_Microseconds() - start;
			renderProfile.misses++;
			renderProfile.loadUs += elapsed;
			renderProfile.loadPeak = MAX( renderProfile.loadPeak, elapsed );
			if ( handle )
				CL_RememberLateMedia( kind, name );
		}
	}
	Q_strncpyz( mediaCache[index].name, name, sizeof( mediaCache[index].name ) );
	mediaCache[index].kind = kind;
	mediaCache[index].handle = handle;
	return handle;
}

static qhandle_t CL_RegisterModel( const char *name ) { return CL_RegisterMedia( REF_MEDIA_MODEL, name, renderAPI.RegisterModel ); }
static qhandle_t CL_RegisterSkin( const char *name ) { return CL_RegisterMedia( REF_MEDIA_SKIN, name, renderAPI.RegisterSkin ); }
static qhandle_t CL_RegisterShader( const char *name ) { return CL_RegisterMedia( REF_MEDIA_SHADER, name, renderAPI.RegisterShader ); }
static qhandle_t CL_RegisterNoMip( const char *name ) { return CL_RegisterMedia( REF_MEDIA_NOMIP, name, renderAPI.RegisterShaderNoMip ); }

static void CL_RenderShutdown( refShutdownCode_t code ) {
	// Quiesce the current resource epoch before the driver can free it.
	CL_AbortRender();
	resourceEpoch++;
	mapRegistration = qfalse;
	mailbox.presentChanged = mailbox.swapChanged = mailbox.disableBloom = qfalse;
	renderAPI.Shutdown( code );
}

static void CL_RenderBeginRegistration( glconfig_t *config ) {
	CL_AbortRender();
	mailbox.failed = qfalse;
	resourceEpoch++;
	buildEstimate = 0;
	mapRegistration = qfalse;
	CL_ClearMediaCache();
	renderAPI.BeginRegistration( config );
}

static void CL_RenderEndRegistration( void ) {
	int i;
	CL_SyncRenderer();
	if ( mapRegistration && renderAPI.FindRegisteredMedia ) {
		for ( i = 0; i < precache.count; i++ ) {
			const char *name = precache.items[i].name;
			qhandle_t handle;
			if ( renderAPI.FindRegisteredMedia( precache.items[i].kind, name, &handle ) )
				continue;
			switch ( precache.items[i].kind ) {
			case REF_MEDIA_MODEL: handle = CL_RegisterModel( name ); break;
			case REF_MEDIA_SKIN: handle = CL_RegisterSkin( name ); break;
			case REF_MEDIA_SHADER: handle = CL_RegisterShader( name ); break;
			case REF_MEDIA_NOMIP: handle = CL_RegisterNoMip( name ); break;
			default: handle = 0; break;
			}
			if ( handle )
				renderProfile.preloaded++;
		}
	}
	renderAPI.EndRegistration();
}

static void CL_RenderLoadWorld( const char *name ) {
	const char *game;
	CL_SyncRenderer();
	resourceEpoch++;
	CL_ClearMediaCache();
	renderAPI.LoadWorld( name );
	game = FS_GetCurrentGameDir();
	mapRegistration = strlen( name ) < sizeof( precache.world ) && strlen( game ) < sizeof( precache.game );
	if ( mapRegistration && (strcmp( name, precache.world ) || strcmp( game, precache.game )) ) {
		Q_strncpyz( precache.world, name, sizeof( precache.world ) );
		Q_strncpyz( precache.game, game, sizeof( precache.game ) );
		precache.count = 0;
	}
}

static void CL_RenderWorldVis( const byte *vis ) {
	CL_SyncRenderer();
	renderAPI.SetWorldVisData( vis );
}

static void CL_RenderRegisterFont( const char *name, int size, fontInfo_t *font ) {
	int i;
	if ( !available || !name || strlen( name ) >= MAX_QPATH ) {
		CL_SyncRenderer();
		renderAPI.RegisterFont( name, size, font );
		return;
	}
	for ( i = 0; i < ARRAY_LEN( fontCache ); i++ ) {
		if ( !fontCache[i].name[0] )
			break;
		if ( fontCache[i].size == size && !strcmp( fontCache[i].name, name ) ) {
			*font = fontCache[i].font;
			return;
		}
	}
	CL_SyncRenderer();
	if ( i == ARRAY_LEN( fontCache ) ) {
		renderAPI.RegisterFont( name, size, font );
		return;
	}
	fontCache[i].font.name[0] = '\0';
	renderAPI.RegisterFont( name, size, &fontCache[i].font );
	if ( fontCache[i].font.name[0] ) {
		Q_strncpyz( fontCache[i].name, name, sizeof( fontCache[i].name ) );
		fontCache[i].size = size;
		*font = fontCache[i].font;
	}
}

static void CL_RenderRemap( const char *old, const char *name, const char *offset ) {
	renderControl_t job = { 0 };
	if ( renderThread && renderAPI.RemapRegisteredShader && renderAPI.CanRemapRegisteredShader &&
		old && name && strlen( old ) < sizeof( job.oldShader ) && strlen( name ) < sizeof( job.newShader ) &&
		(!offset || strlen( offset ) < sizeof( job.offset )) && renderAPI.CanRemapRegisteredShader( old, name ) ) {
		job.op = RENDER_REMAP;
		Q_strncpyz( job.oldShader, old, sizeof( job.oldShader ) );
		Q_strncpyz( job.newShader, name, sizeof( job.newShader ) );
		job.hasOffset = offset != NULL;
		if ( offset )
			Q_strncpyz( job.offset, offset, sizeof( job.offset ) );
		if ( CL_EnqueueRenderControl( &job ) )
			return;
	}
	CL_SyncRenderer();
	renderAPI.RemapShader( old, name, offset );
}

static void CL_RenderVertexLighting( qboolean allow ) {
	renderControl_t job = { 0 };
	job.op = RENDER_LIGHTING;
	job.allow = allow;
	if ( !CL_EnqueueRenderControl( &job ) ) {
		CL_SyncRenderer();
		renderAPI.VertexLighting( allow );
	}
}

static qboolean CL_RenderEntityToken( char *buffer, int size ) {
	CL_SyncRenderer();
	return renderAPI.GetEntityToken( buffer, size );
}

static void CL_RenderSync( void ) {
	CL_SyncRenderer();
	renderAPI.SyncRender();
}

static void CL_RenderColors( void ) {
	if ( !CL_EnqueueGamma( Cvar_VariableValue( "r_gamma" ) ) ) {
		CL_SyncRenderer();
		renderAPI.SetColorMappings();
	}
}

static void CL_RenderCapture( int h, int w, byte *capture, byte *encode, qboolean mjpeg ) {
	CL_ForceSyncFrame();
	renderAPI.TakeVideoFrame( h, w, capture, encode, mjpeg );
}

static void CL_RenderRaw( int x, int y, int w, int h, int cols, int rows, byte *data, int client, qboolean dirty ) {
	if ( skipDraw )
		return;
	CL_SyncRenderer();
	renderAPI.DrawStretchRaw( x, y, w, h, cols, rows, data, client, dirty );
}

static void CL_RenderUpload( int w, int h, int cols, int rows, byte *data, int client, qboolean dirty ) {
	CL_SyncRenderer();
	renderAPI.UploadCinematic( w, h, cols, rows, data, client, dirty );
}

void CL_ShutdownRenderQueue( void ) {
	CL_AbortRender();
	Sys_DestroyWake( renderWake );
	Sys_DestroyWake( renderStarted );
	Sys_DestroyMutex( renderMutex );
	renderWake = renderStarted = NULL;
	renderMutex = NULL;
	Com_Memset( &renderAPI, 0, sizeof( renderAPI ) );
	Com_Memset( &mailbox, 0, sizeof( mailbox ) );
	numRenderCvars = 0;
	gammaPending = qfalse;
	available = qfalse;
}

void CL_InitRenderQueue( void ) {
	renderAPI = re;
	CL_ClearMediaCache();
	// The legacy OpenGL2 frontend also supports extended refdefs and has
	// different renderer imports in the draw path. Keep it synchronous.
	available = renderAPI.HasPendingCapture != NULL;
#define WRAP(field, proxy) if ( re.field ) re.field = proxy
	WRAP( BeginFrame, CL_DrawBegin );
	WRAP( EndFrame, CL_DrawEnd );
	WRAP( ClearScene, CL_DrawClear );
	WRAP( AddRefEntityToScene, CL_DrawEntity );
	WRAP( AddPolyToScene, CL_DrawPolys );
	WRAP( AddLightToScene, CL_DrawLight );
	WRAP( AddAdditiveLightToScene, CL_DrawAdditive );
	WRAP( AddLinearLightToScene, CL_DrawLinear );
	WRAP( RenderScene, CL_DrawScene );
	WRAP( SetColor, CL_DrawColor );
	WRAP( DrawStretchPic, CL_DrawPic );
	WRAP( FinishBloom, CL_DrawBloom );
	WRAP( ThrottleBackend, CL_DrawThrottle );
	WRAP( Shutdown, CL_RenderShutdown );
	WRAP( BeginRegistration, CL_RenderBeginRegistration );
	WRAP( EndRegistration, CL_RenderEndRegistration );
	WRAP( RegisterModel, CL_RegisterModel );
	WRAP( RegisterSkin, CL_RegisterSkin );
	WRAP( RegisterShader, CL_RegisterShader );
	WRAP( RegisterShaderNoMip, CL_RegisterNoMip );
	WRAP( RegisterFont, CL_RenderRegisterFont );
	WRAP( LoadWorld, CL_RenderLoadWorld );
	WRAP( SetWorldVisData, CL_RenderWorldVis );
	WRAP( RemapShader, CL_RenderRemap );
	WRAP( GetEntityToken, CL_RenderEntityToken );
	WRAP( VertexLighting, CL_RenderVertexLighting );
	WRAP( SyncRender, CL_RenderSync );
	WRAP( SetColorMappings, CL_RenderColors );
	WRAP( TakeVideoFrame, CL_RenderCapture );
	WRAP( DrawStretchRaw, CL_RenderRaw );
	WRAP( UploadCinematic, CL_RenderUpload );
#undef WRAP
}
