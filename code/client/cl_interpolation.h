// Render-only resampling for the cgame syscall boundary. The VM owns all
// simulation state; only copies of the submitted scene may be moved here.
#ifndef CL_INTERPOLATION_H
#define CL_INTERPOLATION_H

#include <float.h>
#include <limits.h>

// Three raw positions, stored relative to the newest one for precision.
typedef struct {
	unsigned time;
	vec3_t origin, delta, previousDelta;
	int span, previousSpan;
	qboolean valid;
} clMotion_t;

static float CL_MotionLimit( int dt ) {
	return 1.0f + 2.0f * dt;
}

// A rendered sample can span several ticks, or several frames can share
// one tick. Always measure from raw positions, never the displayed result.
static void CL_MotionOffset( clMotion_t *m, unsigned time, const vec3_t origin, int lagUs, vec3_t offset ) {
	int i, dt = (int)(time - m->time);
	vec3_t delta;
	float t, span, maxMove = CL_MotionLimit( dt );
	qboolean older;

	VectorClear( offset );
	VectorSubtract( origin, m->origin, delta );
	if ( !m->valid || dt < 0 || dt > 100 || !(DotProduct( delta, delta ) <= maxMove * maxMove) ) {
		m->span = m->previousSpan = 0;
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
	if ( !m->span || !lagUs )
		return;

	// t is measured from the right endpoint of the selected interval.
	// With two samples we can interpolate but cannot confirm a velocity.
	older = lagUs > m->span * 1000 && m->previousSpan;
	span = older ? m->previousSpan : m->span;
	t = -(float)lagUs / 1000.0f + (older ? m->span : 0);
	t = MAX( t, -span );
	if ( !m->previousSpan ) {
		VectorScale( m->delta, MIN( t, 0.0f ) / span, offset );
		return;
	}

	for ( i = 0; i < 3; i++ ) {
		float v0 = m->previousDelta[i] / m->previousSpan;
		float v1 = m->delta[i] / m->span;
		float v = older ? v0 : v1;
		// The second divided difference fits the three samples even on
		// unequal ticks. Bound both endpoint slopes to avoid overshoot.
		float k = (v1 - v0) / (m->span + m->previousSpan);
		float limit = fabsf( v ) / span;
		k = MAX( -limit, MIN( k, limit ) );
		if ( t > 0 ) {
			// Continue only a confirmed direction, along the endpoint
			// tangent rather than extrapolating a parabola indefinitely.
			offset[i] = v0 * v1 > 0 ? t * (v1 + k * span) : 0;
		} else {
			offset[i] = t * (v + k * (t + span)) - (older ? m->delta[i] : 0);
		}
	}
	if ( t > 0 ) {
		float length2 = DotProduct( offset, offset );
		if ( length2 > 16.0f )
			VectorScale( offset, 4.0f / sqrtf( length2 ), offset );
	}
}

typedef struct {
	int index;
	float best, second;
} clMatch_t;

typedef struct {
	refEntityType_t type;
	int model, skin, skinNum, shader, flags;
	int slot, next;
	clMotion_t motion;
	vec3_t predicted;
	clMatch_t match;
} clModelMotion_t;

typedef struct {
	refEntity_t ent;
	qboolean intShaderTime;
} clSceneEntity_t;

static struct {
	clSceneEntity_t queue[MAX_GENTITIES];
	int count;
	qboolean collecting, interpolateView;
	float predict;
	clMotion_t view;
	int cmdRate, clientNum, teleport, serverId;
	unsigned scene, modelTime;
	int modelCount;
	clModelMotion_t models[2][MAX_GENTITIES];
} renderMotion;

static cvar_t *cl_interpolation, *cl_interpolationPredict;

static void CL_ResetInterpolation( void ) {
	renderMotion.view.valid = qfalse;
	renderMotion.modelCount = 0;
}

static void CL_SampleViewSettings( void ) {
	renderMotion.interpolateView = !Cvar_VariableIntegerValue( "cg_nopredict" ) &&
		!Cvar_VariableIntegerValue( "cg_thirdPerson" ) && !Cvar_VariableIntegerValue( "g_synchronousClients" );
	renderMotion.predict = cl_interpolationPredict->value;
}

static void CL_BeginInterpolation( void ) {
	renderMotion.count = 0;
	renderMotion.collecting = cl_interpolation->integer && cls.state == CA_ACTIVE &&
		cl.snap.valid && !clc.demoplaying && cl.cmdTiming.running && cl.cmdTiming.haveStamp &&
		com_timescale->value == 1.0f && !CL_CheckPaused() && !Cvar_VariableIntegerValue( "fixedtime" );
	if ( !renderMotion.collecting ) {
		CL_ResetInterpolation();
	} else if ( cl.draw.active ) {
		// Pin settings before unlocking for the VM. Synchronous draws can
		// still pick up changes made by the VM when it submits its view.
		CL_SampleViewSettings();
	}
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
	// Beam endpoints can move independently. Never translate them as a unit.
	if ( (ent->reType != RT_MODEL && ent->reType != RT_SPRITE) ||
		(ent->renderfx & (RF_FIRST_PERSON | RF_DEPTHHACK | RF_CROSSHAIR)) )
		return -1;
	return ((unsigned)ent->hModel * 31 + (unsigned)ent->customSkin * 17 + ent->customShader +
		(unsigned)ent->reType * 127 + (unsigned)ent->skinNum * 7 + (unsigned)ent->renderfx) % MAX_GENTITIES;
}

static const float *CL_ModelOrigin( const refEntity_t *ent ) {
	// Multipart player models share this anchor even while their tags animate.
	if ( ent->reType == RT_MODEL && (ent->renderfx & RF_LIGHTING_ORIGIN) )
		return ent->lightingOrigin;
	return ent->origin;
}

// Project onto the map diagonal. For a displacement of at most maxMove,
// the projected change is at most sqrt(3)/4 of a cell. Rounding the old
// sample to the nearest cell lets us check just two cells for the new one.
static int CL_ModelBucket( int slot, const vec3_t origin, float scale, float bias ) {
	float cell = (origin[0] + origin[1] + origin[2]) * scale + bias;
	if ( !(fabsf( cell ) < (float)INT_MAX) )
		return -1;
	return ( (unsigned)slot + (unsigned)(int)floorf( cell ) ) % MAX_GENTITIES;
}

static void CL_ConsiderMatch( clMatch_t *m, int index, float distance2 ) {
	if ( distance2 < m->best ) {
		m->second = m->best;
		m->best = distance2;
		m->index = index;
	} else if ( distance2 < m->second ) {
		m->second = distance2;
	}
}

static qboolean CL_HasUniqueMatch( const clMatch_t *m ) {
	return m->index >= 0 && m->second > m->best * 1.25f + 0.001f;
}

// refEntity_t has no entity number. Match in both directions before changing
// any history, so draw order can't decide who inherits a track at a crossing.
static void CL_InterpolateModels( unsigned time ) {
	const clMatch_t unmatched = { -1, FLT_MAX, FLT_MAX };
	clModelMotion_t *prev = renderMotion.models[renderMotion.scene & 1];
	clModelMotion_t *curr = renderMotion.models[(++renderMotion.scene) & 1];
	int heads[MAX_GENTITIES] = { 0 };
	byte sizes[MAX_GENTITIES] = { 0 };
	int dt = (int)(time - renderMotion.modelTime);
	float maxMove, scale;
	int i, j;

	if ( dt < 0 || dt > 100 ) {
		renderMotion.modelCount = 0;
		dt = 0;
	}
	maxMove = CL_MotionLimit( dt );
	scale = 0.25f / maxMove;
	for ( i = 0; i < renderMotion.modelCount; i++ ) {
		clModelMotion_t *p = &prev[i];
		int slot;
		if ( p->slot < 0 )
			continue;
		slot = CL_ModelBucket( p->slot, p->motion.origin, scale, 0.5f );
		if ( slot < 0 || sizes[slot] > MAX_CLIENTS )
			continue;
		// Bound work for large clouds of identical particle sprites.
		sizes[slot]++;
		p->next = heads[slot];
		heads[slot] = i + 1;
		p->match = unmatched;
		VectorCopy( p->motion.origin, p->predicted );
		if ( p->motion.span ) {
			float steps = MIN( 2.0f, (float)dt / p->motion.span );
			VectorMA( p->predicted, steps, p->motion.delta, p->predicted );
		}
	}

	for ( i = 0; i < renderMotion.count; i++ ) {
		const refEntity_t *ent = &renderMotion.queue[i].ent;
		clModelMotion_t *m = &curr[i];
		const float *origin = CL_ModelOrigin( ent );
		int cell, side;
		m->slot = CL_ModelSlot( ent );
		if ( m->slot < 0 )
			continue;
		m->type = ent->reType;
		m->model = ent->hModel;
		m->skin = ent->customSkin;
		m->skinNum = ent->skinNum;
		m->shader = ent->customShader;
		m->flags = ent->renderfx;
		m->match = unmatched;
		cell = CL_ModelBucket( m->slot, origin, scale, 0 );
		if ( cell < 0 || sizes[cell] > MAX_CLIENTS || sizes[(cell + 1) % MAX_GENTITIES] > MAX_CLIENTS )
			continue;
		for ( side = 0; side < 2; side++ ) {
			int head = heads[(cell + side) % MAX_GENTITIES];
			for ( j = head - 1; j >= 0; j = prev[j].next - 1 ) {
				clModelMotion_t *p = &prev[j];
				float distance2;
				if ( p->type != m->type || p->model != m->model || p->skin != m->skin || p->skinNum != m->skinNum ||
					p->shader != m->shader || p->flags != m->flags || DistanceSquared( origin, p->motion.origin ) > maxMove * maxMove )
					continue;
				distance2 = DistanceSquared( origin, p->predicted );
				CL_ConsiderMatch( &m->match, j, distance2 );
				CL_ConsiderMatch( &p->match, i, distance2 );
			}
		}
	}

	for ( i = 0; i < renderMotion.count; i++ ) {
		refEntity_t *ent = &renderMotion.queue[i].ent;
		clModelMotion_t *m = &curr[i];
		vec3_t offset;
		if ( m->slot < 0 )
			continue;
		j = m->match.index;
		if ( CL_HasUniqueMatch( &m->match ) && prev[j].match.index == i && CL_HasUniqueMatch( &prev[j].match ) )
			m->motion = prev[j].motion;
		else
			m->motion.valid = qfalse;
		// World trajectories already follow cgame time. Never apply the
		// local command delay or camera prediction to a remote player.
		CL_MotionOffset( &m->motion, time, CL_ModelOrigin( ent ), 1000 - com_frameFractionUs, offset );
		CL_OffsetEntity( ent, offset );
	}
	renderMotion.modelCount = renderMotion.count;
	renderMotion.modelTime = time;
}

static void CL_InterpolateView( refdef_t *view ) {
	const clCmdTiming_t *cmd = cl.draw.active ? &cl.draw.cmdTiming : &cl.cmdTiming;
	const playerState_t *ps = cl.draw.active ? &cl.draw.snap.ps : &cl.snap.ps;
	int age = (int)((unsigned)com_frameTime - cmd->time);

	int cadence = cmd->rate ? cmd->rate : 1000 / MAX( 1, cmd->step );
	int delayUs = ( (999 + cadence) / cadence ) * 1000;
	int teleport = ps->eFlags & EF_TELEPORT_BIT;
	int leadUs, lagUs, i;
	vec3_t offset;

	if ( renderMotion.cmdRate != cadence ||
		renderMotion.clientNum != ps->clientNum || renderMotion.teleport != teleport || renderMotion.serverId != cl.serverId ) {
		CL_ResetInterpolation();
		renderMotion.cmdRate = cadence;
		renderMotion.clientNum = ps->clientNum;
		renderMotion.teleport = teleport;
		renderMotion.serverId = cl.serverId;
	}
	CL_InterpolateModels( view->time );
	if ( !cl.draw.active )
		CL_SampleViewSettings();
	if ( !cmd->step || age < -cmd->step || age > 2 * cmd->step || (ps->pm_flags & PMF_FOLLOW) ||
		ps->pm_type > PM_SPECTATOR || !renderMotion.interpolateView ) {
		renderMotion.view.valid = qfalse;
		return;
	}

	// A movement window may finish between worker polls. The lead shifts
	// the target on the render clock; don't clamp it to the poll phase.
	// With prediction off retain just the old sub-ms timestamp correction.
	leadUs = MIN( 8000, (int)(delayUs * renderMotion.predict) );
	lagUs = delayUs - leadUs - age * 1000 - com_frameFractionUs;
	lagUs = MAX( lagUs, leadUs ? -8000 : -1000 );
	CL_MotionOffset( &renderMotion.view, cmd->lastStamp, view->vieworg, lagUs, offset );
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
