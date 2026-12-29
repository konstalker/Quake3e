// Linux, after the default release build (SDL2, dynamic renderer):
// find build/release-linux-x86_64/client -name '*.o' > build/render-worker-objects.txt
// cc -std=gnu11 -O2 -fno-strict-aliasing -DUSE_CURL -DUSE_CURL_DLOPEN -DUSE_RENDERER_DLOPEN -DUSE_VULKAN_API -DUSE_OPENGL_API tools/render_worker_test.c @build/render-worker-objects.txt -Wl,--wrap=main,--wrap=GLimp_SetCurrent,--wrap=Sys_WaitThread,--wrap=Com_Error,--wrap=FS_FOpenFileRead,--wrap=FS_Read,--wrap=FS_FCloseFile -lSDL2 -ldl -lm -pthread -o build/render-worker && build/render-worker
#undef NDEBUG
#include "../code/client/client.h"
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <sys/wait.h>
#include <unistd.h>

enum {
	FRAME_HELD = 1, FRAME_LATEST = FRAME_HELD + 128,
	FRAME_RESTART, FRAME_PACED, FRAME_DISCARD, FRAME_FALLBACK, FRAME_ERROR,
	FRAME_ADMISSION
};

static pthread_t mainThread;
static _Thread_local qboolean current;
static _Atomic qboolean bound = qtrue;
static qboolean failBind, failedBind, checkingError;
static atomic_int blocked, presented;
static int frameCount;
static atomic_int controlsApplied, admissionPresented;
static atomic_int cachedLookups;
static int admitted, skipped;

static qboolean OnMain( void ) {
	return pthread_equal( pthread_self(), mainThread ) ? qtrue : qfalse;
}

static void WaitFor( atomic_int *value, int target ) {
	int64_t deadline = Sys_Microseconds() + 2000000;
	while ( atomic_load( value ) != target ) {
		if ( Sys_Microseconds() >= deadline ) {
			fprintf( stderr, "render worker timeout: wanted %d, got %d\n", target, atomic_load( value ) );
			abort();
		}
		Sys_SleepUs( 100 );
	}
}

// Model a single context, initially current on main. A renderer callback
// must run on the very thread that acquired it, not just any non-main thread.
qboolean __wrap_GLimp_SetCurrent( qboolean bind ) {
	qboolean previous;
	assert( current != bind );
	if ( bind && !OnMain() && failBind ) {
		assert( !atomic_load( &bound ) );
		failedBind = qtrue;
		return qfalse;
	}
	previous = atomic_exchange( &bound, bind );
	assert( previous == current );
	current = bind;
	return qtrue;
}

// Keep the pending frame unambiguously pending until main joins the worker.
void __real_Sys_WaitThread( sysThread_t *thread );
void __wrap_Sys_WaitThread( sysThread_t *thread ) {
	if ( atomic_load( &blocked ) == FRAME_PACED ) {
		assert( OnMain() );
		atomic_store( &blocked, 0 );
	}
	__real_Sys_WaitThread( thread );
}

#define ERROR_TEXT "mock render failure"
void NORETURN QDECL __wrap_Com_Error( errorParm_t code, const char *fmt, ... ) {
	char message[MAXPRINTMSG];
	va_list args;
	va_start( args, fmt );
	vsnprintf( message, sizeof( message ), fmt, args );
	va_end( args );
	if ( OnMain() && checkingError && code == ERR_DROP && strstr( message, ERROR_TEXT ) )
		_exit( 0 );
	fprintf( stderr, "unexpected Com_Error(%d): %s\n", code, message );
	abort();
}

// Only the context owner touches the replay cursor. Both eyes belong to
// one frame; neither a second left eye nor an EndFrame between eyes is legal.
typedef enum { WANT_BEGIN, WANT_CLEAR, WANT_ENTITY, WANT_POLYS, WANT_SCENE, WANT_END } command_t;
static command_t nextCommand;
static stereoFrame_t eye = STEREO_LEFT;
static int frame, tag;

static void Command( command_t command, command_t next ) {
	assert( current && OnMain() == failBind );
	assert( CL_OnRenderThread() == !failBind );
	assert( nextCommand == command );
	nextCommand = next;
}

static void Begin( stereoFrame_t stereo ) {
	Command( WANT_BEGIN, WANT_CLEAR );
	assert( stereo == eye );
}

static void Clear( void ) {
	Command( WANT_CLEAR, WANT_ENTITY );
}

static void Entity( const refEntity_t *ent, qboolean intShaderTime ) {
	Command( WANT_ENTITY, WANT_POLYS );
	if ( eye == STEREO_LEFT )
		frame = ent->frame;
	tag = 2 * frame + (eye == STEREO_RIGHT);
	assert( frame > 0 && ent->frame == frame && ent->origin[0] == tag );
	assert( ent->rotation == -tag && intShaderTime == (eye == STEREO_RIGHT) );
}

static void Polys( qhandle_t shader, int numVerts, const polyVert_t *verts, int num ) {
	int i;
	Command( WANT_POLYS, WANT_SCENE );
	assert( shader == tag && numVerts == 3 && num == 2 );
	for ( i = 0; i < 6; i++ ) {
		assert( verts[i].xyz[0] == tag + i );
		assert( verts[i].modulate.rgba[3] == 255 - i );
	}
}

static void Scene( const refdef_t *fd ) {
	Command( WANT_SCENE, eye == STEREO_LEFT ? WANT_BEGIN : WANT_END );
	assert( fd->time == tag && fd->vieworg[1] == -tag );
	assert( fd->text[MAX_RENDER_STRINGS - 1][0] == (eye == STEREO_LEFT ? 'L' : 'R') );
	eye = STEREO_RIGHT;
}

static void End( int *front, int *back ) {
	Command( WANT_END, WANT_BEGIN );
	eye = STEREO_LEFT;
	if ( frame == FRAME_ERROR )
		CL_RenderError( ERR_DROP, ERROR_TEXT );
	if ( frame == FRAME_HELD || frame == FRAME_PACED ) {
		atomic_store( &blocked, frame );
		WaitFor( &blocked, 0 );
	}
	assert( CL_RenderMinimized() == (frame == FRAME_LATEST) );
	if ( frame == FRAME_LATEST )
		assert( atomic_load( &controlsApplied ) == 3 );
	if ( frame >= FRAME_ADMISSION )
		atomic_fetch_add( &admissionPresented, 1 );
	if ( front )
		*front = 0;
	if ( back )
		*back = 0;
	frameCount++;
	atomic_store( &presented, frame );
}

static void NoOp( void ) {}
static qboolean NoPendingCapture( void ) { return qfalse; }

static qboolean FindMedia( refMediaKind_t kind, const char *name, qhandle_t *handle ) {
	assert( OnMain() && !current && kind == REF_MEDIA_MODEL );
	assert( !strcmp( name, "models/known.md3" ) );
	*handle = 42;
	atomic_fetch_add( &cachedLookups, 1 );
	return qtrue;
}

static qhandle_t UnexpectedRegistration( const char *name ) {
	(void)name;
	abort();
}

static qboolean CanRemap( const char *old, const char *name ) {
	assert( OnMain() && !strcmp( old, "stable" ) && !strcmp( name, "replace" ) );
	return qtrue;
}

static qboolean Remap( const char *old, const char *name, const char *offset ) {
	int expected = offset ? 2 : 0;
	assert( CL_OnRenderThread() && current );
	assert( !strcmp( old, "stable" ) && !strcmp( name, "replace" ) );
	assert( !offset || !strcmp( offset, "0.5" ) );
	assert( atomic_fetch_add( &controlsApplied, 1 ) == expected );
	return qtrue;
}

static void UnexpectedRemap( const char *old, const char *name, const char *offset ) {
	(void)old; (void)name; (void)offset;
	abort();
}

static qboolean CanSetGamma( void ) { return qtrue; }
static void SetGamma( float gamma ) {
	assert( CL_OnRenderThread() && current && gamma == 1.5f );
	assert( atomic_fetch_add( &controlsApplied, 1 ) == 1 );
}

static void InitClient( void ) {
	static cvar_t off = { .string = "0" }, on = { .string = "1", .integer = 1, .value = 1 };
	mainThread = pthread_self();
	current = qtrue;
	Sys_Milliseconds();
	com_cl_running = com_timescale = com_yieldCPU = cl_noprint = &on;
	com_sv_running = com_dedicated = com_developer = com_speeds = com_timedemo = &off;
	cl_paused = sv_paused = com_maxfps = com_fpsSync = r_swapInterval = &off;
	gw_active = qtrue;
	cls.state = CA_ACTIVE;
	cls.rendererStarted = cls.cgameStarted = qtrue;
	cls.glconfig.vidWidth = 640;
	cls.glconfig.vidHeight = 480;
	cls.glconfig.stereoEnabled = qtrue;
	re.BeginFrame = Begin;
	re.ClearScene = Clear;
	re.AddRefEntityToScene = Entity;
	re.AddPolyToScene = Polys;
	re.RenderScene = Scene;
	re.EndFrame = End;
	re.SyncRender = re.ThrottleBackend = NoOp;
	re.HasPendingCapture = NoPendingCapture;
	re.FindRegisteredMedia = FindMedia;
	re.RegisterModel = UnexpectedRegistration;
	re.CanRemapRegisteredShader = CanRemap;
	re.RemapRegisteredShader = Remap;
	re.RemapShader = UnexpectedRemap;
	re.SetGammaValue = SetGamma;
	re.CanSetColorMappingsAsync = CanSetGamma;
	CL_InitRenderQueue();
}

static void SubmitEye( int id, stereoFrame_t stereo ) {
	// Reuse the same storage across both eyes and all ticks. Destroy each
	// payload immediately, before EndFrame can publish even the first tick.
	static refEntity_t ent;
	static polyVert_t verts[6];
	static refdef_t fd;
	int i, value = 2 * id + (stereo == STEREO_RIGHT);
	re.BeginFrame( stereo );
	re.ClearScene();
	ent.frame = id;
	ent.origin[0] = value;
	ent.rotation = -value;
	re.AddRefEntityToScene( &ent, stereo == STEREO_RIGHT );
	memset( &ent, 0, sizeof( ent ) );
	for ( i = 0; i < 6; i++ ) {
		verts[i].xyz[0] = value + i;
		verts[i].modulate.rgba[3] = 255 - i;
	}
	re.AddPolyToScene( value, 3, verts, 2 );
	memset( verts, 0, sizeof( verts ) );
	fd.time = value;
	fd.vieworg[1] = -value;
	fd.text[MAX_RENDER_STRINGS - 1][0] = stereo == STEREO_LEFT ? 'L' : 'R';
	re.RenderScene( &fd );
	memset( &fd, 0, sizeof( fd ) );
}

static void Tick( int id ) {
	CL_CheckRenderEvents();
	cls.framecount++;
	cls.realtime += 2;
	CL_MouseEvent( id, -id, cls.realtime );
	CL_BeginRenderTick();
	if ( CL_RenderDrawSkipped() )
		skipped++;
	else
		admitted++;
	SubmitEye( id, STEREO_LEFT );
	SubmitEye( id, STEREO_RIGHT );
	re.EndFrame( NULL, NULL );
}

static void Stop( int count, int last ) {
	CL_SyncRenderer();
	assert( current && !CL_OnRenderThread() );
	assert( nextCommand == WANT_BEGIN && eye == STEREO_LEFT );
	assert( frameCount == count && atomic_load( &presented ) == last );
}

static int openVideos;
static qboolean validHeader;
int __wrap_FS_FOpenFileRead( const char *path, fileHandle_t *file, qboolean unique ) {
	assert( !strcmp( path, "video/test.roq" ) && !openVideos );
	*file = ++openVideos;
	return 16;
}
int __wrap_FS_Read( void *buf, int size, fileHandle_t file ) {
	static const byte header[16] = { 0x84, 0x10, 0, 0, 0, 0, 30, 0, 1, 0x10, 8 };
	assert( size == sizeof( header ) && file == 1 );
	if ( validHeader )
		memcpy( buf, header, size );
	else
		memset( buf, 0, size );
	return size;
}
void __wrap_FS_FCloseFile( fileHandle_t file ) {
	assert( file == 1 && openVideos == 1 );
	openVideos--;
}

static void TestVideo( void ) {
	int handle;
	cl_inGameVideo = com_timescale;
	assert( CIN_PlayCinematic( "test.roq", 0, 0, 64, 64, CIN_shader ) == -1 );
	assert( !CIN_HasVideos() && !openVideos );
	validHeader = qtrue;
	handle = CIN_PlayCinematic( "test.roq", 0, 0, 64, 64, CIN_shader );
	assert( handle >= 0 && CIN_HasVideos() && openVideos == 1 );
	assert( CIN_StopCinematic( handle ) == FMV_EOF );
	assert( !CIN_HasVideos() && !openVideos && CIN_RunCinematic( handle ) == FMV_EOF );
}

static void TestMailbox( void ) {
	cvar_t gamma = { .name = "r_gamma" };
	char target[] = "replace";
	char offset[] = "0.5";
	int i;
	Tick( FRAME_HELD );
	WaitFor( &blocked, FRAME_HELD );
	assert( !re.RegisterModel( "" ) && !re.RegisterModel( NULL ) );
	assert( re.RegisterModel( "models/known.md3" ) == 42 && atomic_load( &cachedLookups ) == 1 );
	re.RemapShader( "stable", target, NULL );
	assert( CL_QueueRenderGamma( &gamma, "1.5" ) );
	re.RemapShader( "stable", target, offset );
	memset( target, 0, sizeof( target ) );
	memset( offset, 0, sizeof( offset ) );
	assert( !current && !atomic_load( &controlsApplied ) );
	gw_minimized = qtrue;
	for ( i = FRAME_HELD + 1; i <= FRAME_LATEST; i++ )
		Tick( i );
	gw_minimized = qfalse;

	// A frame that exceeds capacity must not replace the last complete one.
	CL_BeginRenderTick();
	re.BeginFrame( STEREO_LEFT );
	re.AddPolyToScene( 1, INT_MAX, NULL, 2 );
	re.EndFrame( NULL, NULL );
	assert( cl.mouse.count == FRAME_LATEST && !atomic_load( &presented ) );
	atomic_store( &blocked, 0 );
	// Sync is not a flush: wait for replay first, then check for stale frames.
	WaitFor( &presented, FRAME_LATEST );
	Stop( 2, FRAME_LATEST );
}

static void TestRestart( void ) {
	static cvar_t limit = { .string = "10", .integer = 10, .value = 10 };
	cvar_t *unlimited = com_maxfps;
	int64_t start;
	com_maxfps = &limit;
	assert( Com_FrameRateMilliHz() == 10000 );
	start = Sys_Microseconds();
	Tick( FRAME_RESTART );
	WaitFor( &presented, FRAME_RESTART );
	while ( atomic_load( &blocked ) != FRAME_PACED ) {
		assert( Sys_Microseconds() - start < 1000000 );
		Tick( FRAME_PACED );
		Sys_SleepUs( 3000 );
	}
	assert( Sys_Microseconds() - start >= 90000 );
	Tick( FRAME_DISCARD );
	Stop( 4, FRAME_PACED );
	com_maxfps = unlimited;
}

static void TestAdmission( void ) {
	static cvar_t cap = { .string = "60", .integer = 60, .value = 60 };
	cvar_t *unlimited = com_maxfps;
	int i = 0;
	int64_t start = Sys_Microseconds();
	admitted = skipped = 0;
	com_maxfps = &cap;
	while ( Sys_Microseconds() - start < 330000 ) {
		Tick( FRAME_ADMISSION + i++ );
		Sys_SleepUs( 2000 );
	}
	CL_SyncRenderer();
	assert( current && admitted + skipped == i );
	assert( skipped > admitted && atomic_load( &admissionPresented ) >= 12 );
	printf( "Render admission: %d recorded, %d skipped of %d ticks, %d displayed\n",
		admitted, skipped, i, atomic_load( &admissionPresented ) );
	com_maxfps = unlimited;
}

// The engine's error path is noreturn and normally tears down the client.
// Fork before starting any threads; only main's deferred report may exit 0.
static void TestDeferredError( void ) {
	int status;
	pid_t pid = fork();
	assert( pid >= 0 );
	if ( !pid ) {
		alarm( 5 );
		InitClient();
		Tick( FRAME_ERROR );
		checkingError = qtrue;
		for ( ;; ) {
			CL_CheckRenderEvents();
			Sys_SleepUs( 100 );
		}
	}
	assert( waitpid( pid, &status, 0 ) == pid );
	assert( WIFEXITED( status ) && WEXITSTATUS( status ) == 0 );
}

int __wrap_main( void ) {
	static cvar_t cap = { .string = "1", .integer = 1, .value = 1 };
	alarm( 15 ); // also bound deadlocks inside a tick or a join
	TestDeferredError();
	InitClient();
	TestVideo();
	TestMailbox();
	TestRestart();
	TestAdmission();
	failBind = qtrue;
	Tick( FRAME_FALLBACK );
	assert( atomic_load( &presented ) == FRAME_FALLBACK );
	Stop( 5 + atomic_load( &admissionPresented ), FRAME_FALLBACK );
	assert( failedBind );
	com_maxfps = &cap;
	Tick( FRAME_FALLBACK );
	Tick( FRAME_DISCARD );
	assert( atomic_load( &presented ) == FRAME_FALLBACK );
	puts( "PASS: video cleanup, render admission, ordered controls, registered lookup, mailbox, stereo, pacing, restart, capped fallback and deferred error" );
	return 0;
}
