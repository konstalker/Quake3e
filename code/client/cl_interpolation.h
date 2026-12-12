// Render-only resampling for the cgame syscall boundary. The VM owns all
// simulation state; only copies of the submitted scene may be moved here.
#ifndef CL_INTERPOLATION_H
#define CL_INTERPOLATION_H

typedef struct {
	unsigned time;
	vec3_t origin, delta, previousDelta;
	int span, previousSpan;
	qboolean valid;
} clMotion_t;

// A rendered sample can span several ticks, or several frames can share
// one tick. Always measure from raw positions, never the displayed result.
static void CL_MotionOffset( clMotion_t *m, unsigned time, const vec3_t origin, int lagUs, vec3_t offset ) {
	int dt = (int)(time - m->time);
	vec3_t delta;
	float limit, fraction;

	VectorClear( offset );
	VectorSubtract( origin, m->origin, delta );
	limit = 1.0f + 2.0f * dt;
	if ( !m->valid || dt < 0 || dt > 100 || !(DotProduct( delta, delta ) <= limit * limit) ) {
		m->span = 0;
	} else if ( dt > 0 ) {
		m->previousSpan = m->span;
		if ( m->span )
			VectorCopy( m->delta, m->previousDelta );
		VectorCopy( delta, m->delta );
		m->span = dt;
	}
	if ( dt || !m->valid || !m->span ) {
		VectorCopy( origin, m->origin );
		m->time = time;
		m->valid = qtrue;
	}
	if ( !m->span || lagUs <= 0 )
		return;
	// Non-divisible command and pmove periods (e.g. 3 and 8 ms) can
	// put the render target just before the penultimate sample.
	if ( lagUs > m->span * 1000 && m->previousSpan ) {
		lagUs -= m->span * 1000;
		fraction = MIN( 1.0f, lagUs / (1000.0f * m->previousSpan) );
		VectorScale( m->delta, -1.0f, offset );
		VectorMA( offset, -fraction, m->previousDelta, offset );
	} else {
		fraction = MIN( 1.0f, lagUs / (1000.0f * m->span) );
		VectorScale( m->delta, -fraction, offset );
	}
}

// Base cgame rounds command times UP to the pmove grid. Account for the
// phase between grids even when the command clock starts off a tick boundary.
static unsigned CL_ViewTick( const clCmdTiming_t *cmd, int pmove, int ageUs, int *lagUs ) {
	unsigned stamp = cmd->lastStamp;
	int lead = (pmove - stamp % pmove) % pmove;
	int a = cmd->step, b = pmove;
	while ( b ) {
		int remainder = a % b;
		a = b;
		b = remainder;
	}
	// The smallest rounding lead is constant modulo gcd(step, pmove).
	*lagUs = (cmd->step + lead - lead % a) * 1000 - ageUs;
	return stamp + lead;
}

// refEntity_t has no entity number. Only follow models with a unique
// signature in both scenes. A hash collision disables matching, not drawing.
typedef struct {
	int model, skin, skinNum, shader, flags;
	clMotion_t motion;
	unsigned scene;
} clModelMotion_t;

typedef struct {
	refEntity_t ent;
	qboolean intShaderTime;
} clSceneEntity_t;

static struct {
	clSceneEntity_t queue[MAX_GENTITIES];
	int count;
	qboolean collecting;
	clMotion_t view;
	int cmdStep, pmove, clientNum, teleport, serverId;
	unsigned scene;
	clModelMotion_t models[MAX_GENTITIES];
} renderMotion;

static cvar_t *cl_interpolation, *cl_interpolateEntities;

static void CL_ResetInterpolation( void ) {
	renderMotion.view.valid = qfalse;
	renderMotion.scene += 2; // invalidate all model histories without clearing the queue
}

static void CL_BeginInterpolation( void ) {
	renderMotion.count = 0;
	renderMotion.collecting = cl_interpolation->integer && cls.state == CA_ACTIVE &&
		cl.snap.valid && !clc.demoplaying && cl.cmdTiming.running && cl.cmdTiming.haveStamp &&
		com_timescale->value == 1.0f && !CL_CheckPaused() && !Cvar_VariableIntegerValue( "fixedtime" );
	if ( !renderMotion.collecting )
		CL_ResetInterpolation();
}

static void CL_FlushEntities( void ) {
	int i;
	for ( i = 0; i < renderMotion.count; i++ ) {
		clSceneEntity_t *item = &renderMotion.queue[i];
		re.AddRefEntityToScene( &item->ent, item->intShaderTime );
	}
	renderMotion.count = 0;
}

// The camera arrives after the models. Preserve submission order and both
// shader-time ABIs; on overflow pass the entire scene through untouched.
static void CL_SubmitEntity( const refEntity_t *ent, qboolean intShaderTime ) {
	if ( renderMotion.collecting && renderMotion.count == ARRAY_LEN( renderMotion.queue ) ) {
		CL_FlushEntities();
		CL_ResetInterpolation();
		renderMotion.collecting = qfalse;
	}
	if ( renderMotion.collecting ) {
		clSceneEntity_t *item = &renderMotion.queue[renderMotion.count++];
		item->ent = *ent;
		item->intShaderTime = intShaderTime;
	} else {
		re.AddRefEntityToScene( ent, intShaderTime );
	}
}

static void CL_OffsetEntity( refEntity_t *ent, const vec3_t offset ) {
	VectorAdd( ent->origin, offset, ent->origin );
	VectorAdd( ent->oldorigin, offset, ent->oldorigin );
	if ( ent->renderfx & RF_LIGHTING_ORIGIN )
		VectorAdd( ent->lightingOrigin, offset, ent->lightingOrigin );
}

static int CL_ModelSlot( const refEntity_t *ent ) {
	if ( ent->reType != RT_MODEL || !ent->hModel || (ent->renderfx & (RF_FIRST_PERSON | RF_DEPTHHACK | RF_THIRD_PERSON)) )
		return -1;
	return ((unsigned)ent->hModel * 31 + (unsigned)ent->customSkin * 17 + ent->customShader) % MAX_GENTITIES;
}

static void CL_InterpolateModels( unsigned time ) {
	int i, slot;
	byte used[MAX_GENTITIES] = { 0 };
	unsigned scene = ++renderMotion.scene;

	if ( !cl_interpolateEntities->integer )
		return;
	for ( i = 0; i < renderMotion.count; i++ ) {
		slot = CL_ModelSlot( &renderMotion.queue[i].ent );
		if ( slot >= 0 && used[slot] < 2 )
			used[slot]++;
	}
	for ( i = 0; i < renderMotion.count; i++ ) {
		refEntity_t *ent = &renderMotion.queue[i].ent;
		clModelMotion_t *m;
		vec3_t offset;
		slot = CL_ModelSlot( ent );
		if ( slot < 0 || used[slot] != 1 )
			continue;
		m = &renderMotion.models[slot];
		if ( scene - m->scene != 1 || m->model != ent->hModel || m->skin != ent->customSkin ||
			m->skinNum != ent->skinNum || m->shader != ent->customShader || m->flags != ent->renderfx ) {
			m->motion.valid = qfalse;
		}
		m->scene = scene;
		m->model = ent->hModel;
		m->skin = ent->customSkin;
		m->skinNum = ent->skinNum;
		m->shader = ent->customShader;
		m->flags = ent->renderfx;
		// World trajectories are evaluated at integer cgame time, NOT at
		// local command ticks. Do not apply a second pmove delay to them.
		CL_MotionOffset( &m->motion, time, ent->origin, 1000 - com_frameFractionUs, offset );
		CL_OffsetEntity( ent, offset );
	}
}

static void CL_InterpolateView( refdef_t *view ) {
	const clCmdTiming_t *cmd = &cl.cmdTiming;
	const playerState_t *ps = &cl.snap.ps;
	int age = (int)((unsigned)com_frameTime - cmd->time);
	int pmoveFixed, pmoveMsec;
	CL_PmoveStep( &pmoveFixed, &pmoveMsec );
	int pmove = pmoveFixed ? pmoveMsec : 1;
	int teleport = ps->eFlags & EF_TELEPORT_BIT;
	int lagUs, i;
	unsigned tick;
	vec3_t offset;

	if ( pmove < 1 || pmove > 33 )
		pmove = 1;
	if ( renderMotion.cmdStep != cmd->step || renderMotion.pmove != pmove ||
		renderMotion.clientNum != ps->clientNum || renderMotion.teleport != teleport || renderMotion.serverId != cl.serverId ) {
		CL_ResetInterpolation();
		renderMotion.cmdStep = cmd->step;
		renderMotion.pmove = pmove;
		renderMotion.clientNum = ps->clientNum;
		renderMotion.teleport = teleport;
		renderMotion.serverId = cl.serverId;
	}
	CL_InterpolateModels( view->time );
	if ( age < -cmd->step || age > 2 * cmd->step || (ps->pm_flags & PMF_FOLLOW) ||
		ps->pm_type > PM_SPECTATOR || Cvar_VariableIntegerValue( "cg_nopredict" ) ||
		Cvar_VariableIntegerValue( "cg_thirdPerson" ) || Cvar_VariableIntegerValue( "g_synchronousClients" ) ) {
		renderMotion.view.valid = qfalse;
		return;
	}
	tick = CL_ViewTick( cmd, pmove, age * 1000 + com_frameFractionUs, &lagUs );
	CL_MotionOffset( &renderMotion.view, tick, view->vieworg, lagUs, offset );
	VectorAdd( view->vieworg, offset, view->vieworg );
	for ( i = 0; i < renderMotion.count; i++ ) {
		refEntity_t *ent = &renderMotion.queue[i].ent;
		if ( (ent->renderfx & RF_FIRST_PERSON) && (ent->reType == RT_MODEL || ent->reType == RT_SPRITE) )
			CL_OffsetEntity( ent, offset );
	}
}

static void CL_SubmitScene( const refdef_t *fd ) {
	refdef_t view;
	if ( renderMotion.collecting && !(fd->rdflags & RDF_NOWORLDMODEL) ) {
		renderMotion.collecting = qfalse;
		if ( (fd->rdflags & RDF_HYPERSPACE) || fd->time != cl.serverTime ) {
			CL_ResetInterpolation();
		} else {
			view = *fd;
			CL_InterpolateView( &view );
			fd = &view;
		}
	}
	CL_FlushEntities();
	re.RenderScene( fd );
}

#endif
