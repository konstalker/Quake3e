/*
===========================================================================
Copyright (C) 1999-2005 Id Software, Inc.

This file is part of Quake III Arena source code.

Quake III Arena source code is free software; you can redistribute it
and/or modify it under the terms of the GNU General Public License as
published by the Free Software Foundation; either version 2 of the License,
or (at your option) any later version.

Quake III Arena source code is distributed in the hope that it will be
useful, but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with Quake III Arena source code; if not, write to the Free Software
Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA  02110-1301  USA
===========================================================================
*/
// cl.input.c  -- builds an intended movement command to send to the server

#include "client.h"
#include <limits.h>

// Local windows use the event clock, not the render frame time. Subtract
// unsigned timestamps before comparing so the millisecond clock can wrap.
#define CL_CMD_DEFAULT_FPS	500
#define CL_CMD_MAX_CATCHUP_MSEC	200
#define CL_CMD_RESYNC_MSEC		200	// tolerate ordinary snapshot jitter

static cvar_t	*cl_cmdFPS;
static cvar_t	*cl_pmoveFPS;

int CL_CmdFPS( void ) {
	return cl_cmdFPS ? cl_cmdFPS->integer : CL_CMD_DEFAULT_FPS;
}

static int CL_PmoveFPS( void ) {
	int fps = cl_pmoveFPS ? cl_pmoveFPS->integer : 125;
	int backend = CL_CmdFPS();
	return fps ? MIN( backend, MAX( 30, fps ) ) : backend;
}

/*
===============================================================================

KEY BUTTONS

Continuous button event tracking is complicated by the fact that two different
input sources (say, mouse button 1 and the control key) can both press the
same button, but the button should only be released when both of the
pressing key have been released.

When a key event issues a button command (+forward, +attack, etc), it appends
its key number as argv(1) so it can be matched up with the release.

argv(2) will be set to the time the event happened, which allows exact
control even at low framerates when the down and up events may both get queued
at the same time.

===============================================================================
*/


static cvar_t *cl_nodelta;

static cvar_t *cl_showSend;

static cvar_t *cl_sensitivity;
static cvar_t *cl_mouseAccel;
static cvar_t *cl_mouseAccelOffset;
static cvar_t *cl_mouseAccelStyle;
static cvar_t *cl_showMouseRate;

static cvar_t *cl_run;
static cvar_t *cl_freelook;

static cvar_t *cl_yawspeed;
static cvar_t *cl_pitchspeed;
static cvar_t *cl_anglespeedkey;

static cvar_t *cl_maxpackets;
static cvar_t *cl_packetdup;

static cvar_t *m_pitch;
static cvar_t *m_yaw;
static cvar_t *m_forward;
static cvar_t *m_side;
static cvar_t *m_filter;


static void IN_CenterView( void ) {
	cl.viewangles[PITCH] = -SHORT2ANGLE(cl.snap.ps.delta_angles[PITCH]);
}

static void IN_MLookDown( void ) {
	cl.keys.mlooking = qtrue;
}


static void IN_MLookUp( void ) {
	cl.keys.mlooking = qfalse;
	if ( !cl_freelook->integer ) {
		IN_CenterView ();
	}
}


static void IN_KeyDown( kbutton_t *b ) {
	const char *c;
	int	k;

	c = Cmd_Argv(1);
	if ( c[0] ) {
		k = atoi(c);
	} else {
		k = -1;		// typed manually at the console for continuous down
	}

	if ( k == b->down[0] || k == b->down[1] ) {
		return;		// repeating key
	}

	if ( !b->down[0] ) {
		b->down[0] = k;
	} else if ( !b->down[1] ) {
		b->down[1] = k;
	} else {
		Com_Printf ("Three keys down for a button!\n");
		return;
	}

	if ( b->active ) {
		return;		// still down
	}

	// save timestamp for partial frame summing
	c = Cmd_Argv(2);
	b->downtime = atoi(c);
	b->consumed = qfalse;

	b->active = qtrue;
	b->wasPressed = qtrue;
}


static qboolean IN_ReleaseKey( kbutton_t *b ) {
	const char *c;
	int		k;

	c = Cmd_Argv(1);
	if ( c[0] ) {
		k = atoi(c);
	} else {
		// typed manually at the console, assume for unsticking, so clear all
		b->down[0] = b->down[1] = 0;
		b->active = qfalse;
		return qfalse;
	}

	if ( b->down[0] == k ) {
		b->down[0] = 0;
	} else if ( b->down[1] == k ) {
		b->down[1] = 0;
	} else {
		return qfalse;	// key up without corresponding down (menu pass through)
	}
	if ( b->down[0] || b->down[1] ) {
		return qfalse;	// some other key is still holding it down
	}

	b->active = qfalse;
	return qtrue;
}


// Only movement keys need interval history. Buttons use active/wasPressed.
static void IN_KeyUp( kbutton_t *b ) {
	unsigned uptime;
	int		msec, step;

	if ( !IN_ReleaseKey( b ) ) {
		return;
	}

	uptime = atoi( Cmd_Argv( 2 ) );
	msec = (int)(uptime - b->downtime);
	if ( uptime && (b->downtime || b->consumed) && msec > 0 ) {
		if ( b->intervalCount < KBUTTON_MAX_INTERVALS ) {
			b->intervals[b->intervalCount].start = b->downtime;
			b->intervals[b->intervalCount].end = uptime;
			b->intervalCount++;
			return;
		}
	} else if ( b->consumed ) {
		// A delayed (or synthetic, untimed) release cannot undo or replay
		// the portion already sampled while the key was still held.
		return;
	} else {
		msec = 500 / CL_PmoveFPS();
	}

	step = (999 + CL_PmoveFPS()) / CL_PmoveFPS();
	b->msec = msec >= step - b->msec ? step : b->msec + msec;
}


/*
===============
CL_KeyState

Return the fraction of [time - step, time) spent down. Keep only
unconsumed time, including for a press that has no release yet.
===============
*/
static float CL_KeyState( kbutton_t *key ) {
	int		step = cl.cmdTiming.step;
	unsigned start = cl.cmdTiming.time - step;
	int		msec = key->msec;
	int		i, kept = 0;

	key->msec = 0;
	for ( i = 0; i < key->intervalCount; i++ ) {
		int s = (int)(key->intervals[i].start - start);
		int e = (int)(key->intervals[i].end - start);

		if ( e <= 0 ) {
			// Both edges arrived late. Credit this unseen tap once.
			int duration = (int)(key->intervals[i].end - key->intervals[i].start);
			msec += duration < step ? duration : step;
		} else if ( s < step ) {
			msec += (e < step ? e : step) - (s > 0 ? s : 0);
		}
		if ( e > step ) {
			key->intervals[kept] = key->intervals[i];
			if ( s < step ) {
				key->intervals[kept].start = cl.cmdTiming.time;
			}
			kept++;
		}
	}
	key->intervalCount = kept;

	if ( key->active ) {
		int s = key->downtime ? (int)(key->downtime - start) : 0;
		if ( s < step ) {
			msec += step - (s > 0 ? s : 0);
			key->downtime = cl.cmdTiming.time;
			key->consumed = qtrue;
		}

	}

	return msec >= step ? 1.0f : (float)msec / step;
}


static void CL_ClearButtonIntervals( kbutton_t *b, unsigned now ) {
	b->intervalCount = 0;
	b->msec = 0;
	b->downtime = now;
	b->consumed = b->active;
}

// Keep held keys across a pause, but not queued taps or mouse/filter data.
static void CL_DiscardPendingInput( unsigned now ) {
	unsigned i;

	CL_ClearButtonIntervals( &cl.keys.left, now );
	CL_ClearButtonIntervals( &cl.keys.right, now );
	CL_ClearButtonIntervals( &cl.keys.forward, now );
	CL_ClearButtonIntervals( &cl.keys.back, now );
	CL_ClearButtonIntervals( &cl.keys.lookup, now );
	CL_ClearButtonIntervals( &cl.keys.lookdown, now );
	CL_ClearButtonIntervals( &cl.keys.moveleft, now );
	CL_ClearButtonIntervals( &cl.keys.moveright, now );
	CL_ClearButtonIntervals( &cl.keys.up, now );
	CL_ClearButtonIntervals( &cl.keys.down, now );
	for ( i = 0; i < ARRAY_LEN( cl.keys.buttons ); i++ ) {
		cl.keys.buttons[i].wasPressed = qfalse;
	}
	cl.mouse.first = cl.mouse.count = 0;
	cl.mouse.carryX = cl.mouse.carryY = 0;
	cl.mouse.lastTime = now;
}


static void IN_UpDown(void) {IN_KeyDown(&cl.keys.up);}
static void IN_UpUp(void) {IN_KeyUp(&cl.keys.up);}
static void IN_DownDown(void) {IN_KeyDown(&cl.keys.down);}
static void IN_DownUp(void) {IN_KeyUp(&cl.keys.down);}
static void IN_LeftDown(void) {IN_KeyDown(&cl.keys.left);}
static void IN_LeftUp(void) {IN_KeyUp(&cl.keys.left);}
static void IN_RightDown(void) {IN_KeyDown(&cl.keys.right);}
static void IN_RightUp(void) {IN_KeyUp(&cl.keys.right);}
static void IN_ForwardDown(void) {IN_KeyDown(&cl.keys.forward);}
static void IN_ForwardUp(void) {IN_KeyUp(&cl.keys.forward);}
static void IN_BackDown(void) {IN_KeyDown(&cl.keys.back);}
static void IN_BackUp(void) {IN_KeyUp(&cl.keys.back);}
static void IN_LookupDown(void) {IN_KeyDown(&cl.keys.lookup);}
static void IN_LookupUp(void) {IN_KeyUp(&cl.keys.lookup);}
static void IN_LookdownDown(void) {IN_KeyDown(&cl.keys.lookdown);}
static void IN_LookdownUp(void) {IN_KeyUp(&cl.keys.lookdown);}
static void IN_MoveleftDown(void) {IN_KeyDown(&cl.keys.moveleft);}
static void IN_MoveleftUp(void) {IN_KeyUp(&cl.keys.moveleft);}
static void IN_MoverightDown(void) {IN_KeyDown(&cl.keys.moveright);}
static void IN_MoverightUp(void) {IN_KeyUp(&cl.keys.moveright);}

static void IN_SpeedDown(void) {IN_KeyDown(&cl.keys.speed);}
static void IN_SpeedUp(void) {IN_ReleaseKey(&cl.keys.speed);}
static void IN_StrafeDown(void) {IN_KeyDown(&cl.keys.strafe);}
static void IN_StrafeUp(void) {IN_ReleaseKey(&cl.keys.strafe);}

static void IN_Button0Down(void) {IN_KeyDown(&cl.keys.buttons[0]);}
static void IN_Button0Up(void) {IN_ReleaseKey(&cl.keys.buttons[0]);}
static void IN_Button1Down(void) {IN_KeyDown(&cl.keys.buttons[1]);}
static void IN_Button1Up(void) {IN_ReleaseKey(&cl.keys.buttons[1]);}
static void IN_Button2Down(void) {IN_KeyDown(&cl.keys.buttons[2]);}
static void IN_Button2Up(void) {IN_ReleaseKey(&cl.keys.buttons[2]);}
static void IN_Button3Down(void) {IN_KeyDown(&cl.keys.buttons[3]);}
static void IN_Button3Up(void) {IN_ReleaseKey(&cl.keys.buttons[3]);}
static void IN_Button4Down(void) {IN_KeyDown(&cl.keys.buttons[4]);}
static void IN_Button4Up(void) {IN_ReleaseKey(&cl.keys.buttons[4]);}
static void IN_Button5Down(void) {IN_KeyDown(&cl.keys.buttons[5]);}
static void IN_Button5Up(void) {IN_ReleaseKey(&cl.keys.buttons[5]);}
static void IN_Button6Down(void) {IN_KeyDown(&cl.keys.buttons[6]);}
static void IN_Button6Up(void) {IN_ReleaseKey(&cl.keys.buttons[6]);}
static void IN_Button7Down(void) {IN_KeyDown(&cl.keys.buttons[7]);}
static void IN_Button7Up(void) {IN_ReleaseKey(&cl.keys.buttons[7]);}
static void IN_Button8Down(void) {IN_KeyDown(&cl.keys.buttons[8]);}
static void IN_Button8Up(void) {IN_ReleaseKey(&cl.keys.buttons[8]);}
static void IN_Button9Down(void) {IN_KeyDown(&cl.keys.buttons[9]);}
static void IN_Button9Up(void) {IN_ReleaseKey(&cl.keys.buttons[9]);}
static void IN_Button10Down(void) {IN_KeyDown(&cl.keys.buttons[10]);}
static void IN_Button10Up(void) {IN_ReleaseKey(&cl.keys.buttons[10]);}
static void IN_Button11Down(void) {IN_KeyDown(&cl.keys.buttons[11]);}
static void IN_Button11Up(void) {IN_ReleaseKey(&cl.keys.buttons[11]);}
static void IN_Button12Down(void) {IN_KeyDown(&cl.keys.buttons[12]);}
static void IN_Button12Up(void) {IN_ReleaseKey(&cl.keys.buttons[12]);}
static void IN_Button13Down(void) {IN_KeyDown(&cl.keys.buttons[13]);}
static void IN_Button13Up(void) {IN_ReleaseKey(&cl.keys.buttons[13]);}
static void IN_Button14Down(void) {IN_KeyDown(&cl.keys.buttons[14]);}
static void IN_Button14Up(void) {IN_ReleaseKey(&cl.keys.buttons[14]);}
static void IN_Button15Down(void) {IN_KeyDown(&cl.keys.buttons[15]);}
static void IN_Button15Up(void) {IN_ReleaseKey(&cl.keys.buttons[15]);}


//==========================================================================


/*
================
CL_AdjustAngles

Moves the local angle positions
================
*/
static void CL_AdjustAngles( void ) {
	float	speed;

	// fixed cmd window, scaled by timescale like the old frametime
	// was, but independent of the render framerate
	speed = 0.001f * cl.cmdTiming.step * com_timescale->value;
	if ( cl.keys.speed.active ) {
		speed *= cl_anglespeedkey->value;
	}

	if ( !cl.keys.strafe.active ) {
		cl.viewangles[YAW] -= speed*cl_yawspeed->value*CL_KeyState (&cl.keys.right);
		cl.viewangles[YAW] += speed*cl_yawspeed->value*CL_KeyState (&cl.keys.left);
	}

	cl.viewangles[PITCH] -= speed*cl_pitchspeed->value * CL_KeyState (&cl.keys.lookup);
	cl.viewangles[PITCH] += speed*cl_pitchspeed->value * CL_KeyState (&cl.keys.lookdown);
}


/*
================
CL_KeyMove

Sets the usercmd_t based on key states
================
*/
static void CL_KeyMove( usercmd_t *cmd ) {
	int		movespeed;
	int		forward, side, up;

	//
	// adjust for speed key / running
	// the walking flag is to keep animations consistent
	// even during acceleration and deceleration
	//
	if ( cl.keys.speed.active ^ cl_run->integer ) {
		movespeed = 127;
		cmd->buttons &= ~BUTTON_WALKING;
	} else {
		cmd->buttons |= BUTTON_WALKING;
		movespeed = 64;
	}

	forward = 0;
	side = 0;
	up = 0;
	if ( cl.keys.strafe.active ) {
		side += movespeed * CL_KeyState (&cl.keys.right);
		side -= movespeed * CL_KeyState (&cl.keys.left);
	}

	side += movespeed * CL_KeyState (&cl.keys.moveright);
	side -= movespeed * CL_KeyState (&cl.keys.moveleft);


	up += movespeed * CL_KeyState (&cl.keys.up);
	up -= movespeed * CL_KeyState (&cl.keys.down);

	forward += movespeed * CL_KeyState (&cl.keys.forward);
	forward -= movespeed * CL_KeyState (&cl.keys.back);

	cmd->forwardmove = ClampCharMove( forward );
	cmd->rightmove = ClampCharMove( side );
	cmd->upmove = ClampCharMove( up );
}


static clMouseSample_t *CL_MouseSample( unsigned index ) {
	return &cl.mouse.samples[(cl.mouse.first + index) % CL_MOUSE_QUEUE_SIZE];
}

/*
=================
CL_MouseEvent
=================
*/
void CL_MouseEvent( int dx, int dy, int time ) {
	clMouseSample_t *sample;
	unsigned i, pos;

	if ( Key_GetCatcher() & KEYCATCH_UI ) {
		VM_Call( uivm, 2, UI_MOUSE_EVENT, dx, dy );
		return;
	} else if ( Key_GetCatcher() & KEYCATCH_CGAME ) {
		VM_Call( cgvm, 2, CG_MOUSE_EVENT, dx, dy );
		return;
	}

	// Normally just append. A late event must not get stuck behind a
	// future sample, and only identical timestamps can share a bucket.
	for ( pos = cl.mouse.count; pos > 0; pos-- ) {
		sample = CL_MouseSample( pos - 1 );
		if ( sample->time == (unsigned)time ) {
			sample->dx += dx;
			sample->dy += dy;
			return;
		}
		if ( (int)(time - sample->time) > 0 ) {
			break;
		}
	}

	if ( cl.mouse.count == CL_MOUSE_QUEUE_SIZE ) {
		// On overflow sacrifice timing of the oldest motion, not distance.
		sample = CL_MouseSample( 1 );
		sample->dx += CL_MouseSample( 0 )->dx;
		sample->dy += CL_MouseSample( 0 )->dy;
		cl.mouse.first++;
		cl.mouse.count--;
		if ( pos > 0 ) {
			pos--;
		}
	}
	for ( i = cl.mouse.count; i > pos; i-- ) {
		*CL_MouseSample( i ) = *CL_MouseSample( i - 1 );
	}
	sample = CL_MouseSample( pos );
	sample->time = time;
	sample->dx = dx;
	sample->dy = dy;
	cl.mouse.count++;
}


/*
=================
CL_JoystickEvent

Joystick values stay set until changed
=================
*/
void CL_JoystickEvent( int axis, int value, int time ) {
	if ( axis < 0 || axis >= MAX_JOYSTICK_AXIS ) {
		Com_Error( ERR_DROP, "CL_JoystickEvent: bad axis %i", axis );
	} else {
		cl.joystickAxis[axis] = value;
	}
}


/*
=================
CL_JoystickMove
=================
*/
static void CL_JoystickMove( usercmd_t *cmd ) {
	//int		movespeed;
	float	anglespeed;

	if ( cl.keys.speed.active ^ cl_run->integer ) {
		//movespeed = 2;
	} else {
		//movespeed = 1;
		cmd->buttons |= BUTTON_WALKING;
	}

	anglespeed = 0.001f * cl.cmdTiming.step * com_timescale->value;
	if ( cl.keys.speed.active ) {
		anglespeed *= cl_anglespeedkey->value;
	}

	if ( !cl.keys.strafe.active ) {
		cl.viewangles[YAW] += anglespeed * cl_yawspeed->value * cl.joystickAxis[AXIS_SIDE];
	} else {
		cmd->rightmove = ClampCharMove( cmd->rightmove + cl.joystickAxis[AXIS_SIDE] );
	}

	if ( cl.keys.mlooking ) {
		cl.viewangles[PITCH] += anglespeed * cl_pitchspeed->value * cl.joystickAxis[AXIS_FORWARD];
	} else {
		cmd->forwardmove = ClampCharMove( cmd->forwardmove + cl.joystickAxis[AXIS_FORWARD] );
	}

	cmd->upmove = ClampCharMove( cmd->upmove + cl.joystickAxis[AXIS_UP] );
}


/*
=================
CL_MouseMove
=================
*/
static void CL_MouseMove( usercmd_t *cmd )
{
	int64_t dx = 0, dy = 0;
	float mx, my;
	unsigned accumMsec;

	// A motion report ends at its timestamp. Consume it once, in the
	// first window ending at or after that time (also handles late input).
	while ( cl.mouse.count ) {
		const clMouseSample_t *sample = CL_MouseSample( 0 );
		if ( (int)(sample->time - cl.cmdTiming.time) > 0 ) {
			break;
		}
		dx += sample->dx;
		dy += sample->dy;
		cl.mouse.first++;
		cl.mouse.count--;
	}

	// Carry only the unapplied half. Toggling m_filter neither replays
	// unfiltered motion nor loses the tail of the last filtered window.
	mx = cl.mouse.carryX;
	my = cl.mouse.carryY;
	cl.mouse.carryX = m_filter->integer ? dx * 0.5f : 0;
	cl.mouse.carryY = m_filter->integer ? dy * 0.5f : 0;
	mx += dx - cl.mouse.carryX;
	my += dy - cl.mouse.carryY;
	if ( mx == 0.0f && my == 0.0f ) {
		return;
	}

	// Acceleration measures elapsed cmd time, not render or batch time.
	accumMsec = cl.cmdTiming.time - cl.mouse.lastTime;
	if ( !accumMsec ) {
		accumMsec = 1;
	}
	cl.mouse.lastTime = cl.cmdTiming.time;

	if ( cl_mouseAccel->value != 0.0f )
	{
		if ( cl_mouseAccelStyle->integer == 0 )
		{
			float accelSensitivity;
			float rate;

			rate = sqrt(mx * mx + my * my) / (float) accumMsec;

			accelSensitivity = cl_sensitivity->value + rate * cl_mouseAccel->value;
			mx *= accelSensitivity;
			my *= accelSensitivity;

			if ( cl_showMouseRate->integer )
				Com_Printf( "rate: %f, accelSensitivity: %f\n", rate, accelSensitivity );
		}
		else
		{
			float rate[2];
			float power[2];
			float offset = cl_mouseAccelOffset->value;

			// clip at a small positive number to avoid division
			// by zero (or indeed going backwards!)
			if ( offset < 0.001f ) {
				offset = 0.001f;
			}

			// sensitivity remains pretty much unchanged at low speeds
			// cl_mouseAccel is a power value to how the acceleration is shaped
			// cl_mouseAccelOffset is the rate for which the acceleration will have doubled the non accelerated amplification
			// NOTE: decouple the config cvars for independent acceleration setup along X and Y?

			rate[0] = fabsf( mx ) / (float) accumMsec;
			rate[1] = fabsf( my ) / (float) accumMsec;
			power[0] = powf( rate[0] / offset, cl_mouseAccel->value );
			power[1] = powf( rate[1] / offset, cl_mouseAccel->value );

			mx = cl_sensitivity->value * (mx + ((mx < 0) ? -power[0] : power[0]) * offset);
			my = cl_sensitivity->value * (my + ((my < 0) ? -power[1] : power[1]) * offset);

			if(cl_showMouseRate->integer)
				Com_Printf("ratex: %f, ratey: %f, powx: %f, powy: %f\n", rate[0], rate[1], power[0], power[1]);
		}
	}
	else
	{
		mx *= cl_sensitivity->value;
		my *= cl_sensitivity->value;
	}

	// ingame FOV
	mx *= cl.cgameSensitivity;
	my *= cl.cgameSensitivity;

	// add mouse X/Y movement to cmd
	if ( cl.keys.strafe.active )
		cmd->rightmove = ClampCharMove( cmd->rightmove + m_side->value * mx );
	else
		cl.viewangles[YAW] -= m_yaw->value * mx;

	if ( (cl.keys.mlooking || cl_freelook->integer) && !cl.keys.strafe.active )
		cl.viewangles[PITCH] += m_pitch->value * my;
	else
		cmd->forwardmove = ClampCharMove( cmd->forwardmove - m_forward->value * my );
}


/*
==============
CL_CmdButtons
==============
*/
static void CL_CmdButtons( usercmd_t *cmd ) {
	unsigned i;

	//
	// figure button bits
	// send a button bit even if the key was pressed and released in
	// less than a frame
	//
	for ( i = 0 ; i < ARRAY_LEN( cl.keys.buttons ); i++ ) {
		if ( cl.keys.buttons[i].active || cl.keys.buttons[i].wasPressed ) {
			cmd->buttons |= 1 << i;
		}
		cl.keys.buttons[i].wasPressed = qfalse;
	}

	if ( Key_GetCatcher() ) {
		cmd->buttons |= BUTTON_TALK;
	}

	// allow the game to know if any key at all is
	// currently pressed, even if it isn't bound to anything
	if ( anykeydown && Key_GetCatcher() == 0 ) {
		cmd->buttons |= BUTTON_ANY;
	}
}


/*
==============
CL_FinishMove
==============
*/
static void CL_FinishMove( usercmd_t *cmd ) {
	int		i;

	// copy the state that the cgame is currently sending
	cmd->weapon = cl.cgameUserCmdValue;

	cmd->serverTime = (int)cl.cmdTiming.lastStamp;

	for (i=0 ; i<3 ; i++) {
		cmd->angles[i] = ANGLE2SHORT(cl.viewangles[i]);
	}
}


/*
=================
CL_CreateCmd
=================
*/
static usercmd_t CL_CreateCmd( void ) {
	usercmd_t	cmd;
	vec3_t		oldAngles;

	VectorCopy( cl.viewangles, oldAngles );

	// keyboard angle adjustment
	CL_AdjustAngles ();

	Com_Memset( &cmd, 0, sizeof( cmd ) );

	CL_CmdButtons( &cmd );

	// get basic movement from keyboard
	CL_KeyMove( &cmd );

	// get basic movement from mouse
	CL_MouseMove( &cmd );

	// get basic movement from joystick
	CL_JoystickMove( &cmd );

	// check to make sure the angles haven't wrapped
	if ( cl.viewangles[PITCH] - oldAngles[PITCH] > 90 ) {
		cl.viewangles[PITCH] = oldAngles[PITCH] + 90;
	} else if ( oldAngles[PITCH] - cl.viewangles[PITCH] > 90 ) {
		cl.viewangles[PITCH] = oldAngles[PITCH] - 90;
	}

	// store out the final values
	CL_FinishMove( &cmd );

	// draw debug graphs of turning for mouse testing
	if ( cl_debugMove->integer ) {
		if ( cl_debugMove->integer == 1 ) {
			SCR_DebugGraph( fabsf( cl.viewangles[YAW] - oldAngles[YAW] ) );
		} else if ( cl_debugMove->integer == 2 ) {
			SCR_DebugGraph( fabsf( cl.viewangles[PITCH] - oldAngles[PITCH] ) );
		}
	}

	return cmd;
}


/*
=================
CL_UpdateCmdClock

Observe a snapshot once, against its local observation time, even if no
window is due. Never compare a historical window directly to this "now".
=================
*/
static void CL_UpdateCmdClock( unsigned now, int dropped ) {
	clCmdTiming_t *t = &cl.cmdTiming;
	unsigned offset;
	int error;

	if ( !cl.snap.valid || (t->haveSnapshot && cl.snap.messageNum == t->snapNum) ) {
		// A listen server also discards simulation time on a long stall.
		if ( dropped && com_sv_running->integer ) {
			t->serverDelta -= dropped;
		}
		return;
	}

	offset = (unsigned)cl.snap.serverTime - (cl.snap.receivedTime ? (unsigned)cl.snap.receivedTime : now);
	error = (int)(offset - t->serverDelta);
	if ( !t->haveSnapshot || (int)(cl.snap.serverTime - t->snapTime) < 0 ||
		((cl.snap.snapFlags ^ t->snapFlags) & SNAPFLAG_SERVERCOUNT) ||
		((t->snapFlags & SNAPFLAG_NOT_ACTIVE) && !(cl.snap.snapFlags & SNAPFLAG_NOT_ACTIVE)) ) {
		// Priming commands and commands from the previous map don't
		// establish the new level's clock (zero is a valid timestamp).
		t->haveStamp = qfalse;
		t->serverDelta = offset;
	} else if ( clc.backendNetwork ) {
		// A queue draining can put serverTime far ahead of our commands.
		// Only our own authoritative player state can establish that the
		// server has actually simulated past the current input timeline.
		unsigned localStamp = t->lastStamp + (now - t->time);
		t->serverDelta = offset;
		if ( t->haveStamp && cl.snap.ps.clientNum == clc.clientNum && !(cl.snap.ps.pm_flags & PMF_FOLLOW) &&
			(int)((unsigned)cl.snap.ps.commandTime - localStamp) > CL_CMD_RESYNC_MSEC ) {
			t->haveStamp = qfalse;
			t->serverDelta = (unsigned)cl.snap.ps.commandTime - now;
		}
	} else if ( dropped || error > 500 || error < -500 ) {
		t->serverDelta = offset;
	} else if ( error > 100 || error < -100 ) {
		t->serverDelta += error / 2;
	} else {
		t->serverDelta += error > 2 ? 2 : error < -2 ? -2 : error;
	}
	t->snapNum = cl.snap.messageNum;
	t->snapFlags = cl.snap.snapFlags;
	t->snapTime = cl.snap.serverTime;
	t->haveSnapshot = qtrue;
}


/*
=================
CL_PacketDue

Accumulate fractional packets per simulated step. A full packet of fresh
commands takes precedence over rate limiting; duplicates use spare room.
=================
*/
static qboolean CL_PacketDue( qboolean last ) {
	clCmdTiming_t *t = &cl.cmdTiming;
	int previous, capacity = MAX_PACKET_USERCMDS;
	qboolean full;

	if ( clc.demoplaying || cls.state == CA_CINEMATIC ) {
		return qfalse;
	}

	previous = (clc.netchan.outgoingSequence - 1) & CL_OUTPACKET_MASK;
	if ( clc.backendNetwork && cl_packetdup->integer && !*clc.downloadTempName ) {
		// A stalled poll may produce several packets. Leave room to repeat
		// each batch in the next packets, without increasing the normal
		// packet rate when the requested history cannot fit on the wire.
		int pps = cl_maxpackets->integer;
		int normal = (t->rate + pps - 1) / pps;
		int batch = MAX_PACKET_USERCMDS / (1 + cl_packetdup->integer);
		capacity = MIN( MAX_PACKET_USERCMDS, MAX( normal, batch ) );
	}
	full = (unsigned)cl.cmdNumber - cl.outPackets[previous].p_cmdNumber >= capacity;
	if ( *clc.downloadTempName && t->time - t->lastPacketTime < 50 ) {
		return full;
	}

	// Deliver the latest input immediately, but pack catch-up windows
	// together rather than overflowing the loopback packet queue.
	if ( clc.netchan.remoteAddress.type == NA_LOOPBACK ||
		( cl_lanForcePackets->integer && clc.netchan.isLANAddress ) ) {
		return full || last;
	}

	// Accumulate the rate ratio, not rounded command lengths. At 120 Hz
	// the 8/8/9 ms pattern must still send every command at a 120 pps cap.
	t->packetAcc += MIN( cl_maxpackets->integer, t->rate );
	if ( t->packetAcc >= t->rate ) {
		// A delayed worker can complete several movement windows at once.
		// Send their history together, not a burst of overdue datagrams.
		if ( clc.backendNetwork && !last && !full )
			return qfalse;
		t->packetAcc %= t->rate;
		return qtrue;
	}
	if ( full ) {
		t->packetAcc = 0;
	}
	return full;
}


/*
=================
CL_CreateNewCommandsAt

Generate only complete windows. The clock offset is selected once per
batch; each command is stamped at its own window end, not the pump time.
=================
*/
static void CL_CreateNewCommandsAt( unsigned now ) {
	clCmdTiming_t *t = &cl.cmdTiming;
	unsigned offset;
	int i, limit, dropped = 0, rate = CL_PmoveFPS();
	unsigned count, skip = 0;
	int minDelta = 0, maxDelta = 0;

	if ( !t->running || (int)(now - t->lastNow) < 0 || (int)(now - t->time) < 0 ) {
		// Freeze command time through a pause or a local clock reset.
		// Never extrapolate the old snapshot over the missing interval.
		if ( t->running || cl.cmdNumber ) {
			CL_DiscardPendingInput( now );
		}
		t->time = t->lastPacketTime = cl.mouse.lastTime = now;
		t->packetAcc = 0;
		t->phase = 0;

		if ( t->haveStamp ) {
			t->serverDelta = t->lastStamp - now;
		} else {
			t->haveSnapshot = qfalse;
			t->serverDelta = cl.serverTime - now;
		}
		t->running = qtrue;
	}
	if ( t->rate != rate ) {
		t->rate = rate;
		t->phase = 0;
		t->packetAcc = 0;
	}
	t->lastNow = now;
	// The worker polls at cl_cmdFPS. Only complete movement windows
	// consume queued input and advance the shared usercmd history.
	count = (((uint64_t)(now - t->time) + 1) * rate - 1 - t->phase) / 1000;
	limit = CL_CMD_MAX_CATCHUP_MSEC * rate / 1000;
	if ( count > (unsigned)limit ) {
		skip = count - limit;
		dropped = ((uint64_t)skip * 1000 + t->phase) / rate;
	}

	CL_UpdateCmdClock( now, dropped );
	if ( !count ) {
		return;
	}

	offset = t->serverDelta;
	if ( t->haveStamp ) {
		unsigned fixed = t->lastStamp - t->time;
		int drift = (int)(offset - fixed);

		// Snapshot jitter must not stretch individual pmove steps. Rebase
		// only on a clock discontinuity or when skipping stale windows.
		if ( clc.backendNetwork ) {
			// Arrival offsets measure downstream delay as well as clock drift.
			// Never add that delay to movement. A correction can only shorten
			// a gap already left by skipped local windows, not a pmove step.
			offset = fixed + MAX( -dropped, MIN( drift, 0 ) );
		} else if ( !dropped && drift >= -CL_CMD_RESYNC_MSEC && drift <= CL_CMD_RESYNC_MSEC ) {
			offset = fixed;
		} else if ( drift < -dropped ) {
			// The server may have simulated less than our catch-up budget.
			// Keep only complete windows newer than the last generated stamp.
			while ( skip < count ) {
				unsigned end = t->time + ((uint64_t)(skip + 1) * 1000 + t->phase) / rate;
				if ( (int)(end + offset - t->lastStamp) > 0 )
					break;
				skip++;
			}
			dropped = ((uint64_t)skip * 1000 + t->phase) / rate;
		}
	}
	t->time += dropped;
	t->phase = ((uint64_t)skip * 1000 + t->phase) % rate;
	count -= skip;
	if ( dropped > INT_MAX - t->pendingDropped ) {
		t->pendingDropped = INT_MAX;
	} else {
		t->pendingDropped += dropped;
	}
	if ( !count ) {
		return;
	}
	for ( i = 0; i < (int)count; i++ ) {
		unsigned stamp;
		int delta;

		t->phase += 1000;
		t->step = t->phase / rate;
		t->phase %= rate;
		t->time += t->step;
		stamp = t->time + offset;
		delta = (int)(stamp - t->lastStamp);
		if ( t->haveStamp && delta > 0 ) {
			if ( !minDelta || delta < minDelta ) {
				minDelta = delta;
			}
			if ( delta > maxDelta ) {
				maxDelta = delta;
			}
		}
		t->lastStamp = stamp;
		t->haveStamp = qtrue;
		cl.cmdNumber = (int)((unsigned)cl.cmdNumber + 1);
		cl.cmds[cl.cmdNumber & CL_CMD_MASK] = CL_CreateCmd();


		if ( CL_PacketDue( i == (int)count - 1 ) ) {
			CL_WritePacket( 0 );
		}
	}
	Com_RecordCmdBatch( count, t->pendingDropped, minDelta, maxDelta );
	t->pendingDropped = 0;
}


/*
=================
CL_ReadyToSendPacket

Gameplay packet cadence is handled per cmd step in
CL_PacketDue(); this realtime-based check remains only for
the connecting handshake, where no cmd steps exist yet.
=================
*/
static qboolean CL_ReadyToSendPacket( void ) {
	int		oldPacketNum;
	int		delta;

	// don't send anything if playing back a demo
	if ( clc.demoplaying || cls.state == CA_CINEMATIC ) {
		return qfalse;
	}

	// If we are downloading, we send no less than 50ms between packets
	delta = (int)((unsigned)Sys_Milliseconds() - clc.lastPacketSentTime);
	if ( *clc.downloadTempName && delta < 50 ) {
		return qfalse;
	}

	// if we don't have a valid gamestate yet, only send one packet a second
	if ( cls.state != CA_ACTIVE && cls.state != CA_PRIMED &&
		!*clc.downloadTempName &&
		delta < RETRANSMIT_TIMEOUT ) {
		return qfalse;
	}

	// send every frame for loopbacks
	if ( clc.netchan.remoteAddress.type == NA_LOOPBACK ) {
		return qtrue;
	}

	// send every frame for LAN
	if ( cl_lanForcePackets->integer && clc.netchan.isLANAddress ) {
		return qtrue;
	}

	oldPacketNum = (clc.netchan.outgoingSequence - 1) & CL_OUTPACKET_MASK;
	// p_realtime is a Sys_Milliseconds() wall-clock stamp (see CL_WritePacket)
	delta = Sys_Milliseconds() - cl.outPackets[ oldPacketNum ].p_realtime;
	if ( delta < 1000 / cl_maxpackets->integer ) {
		// the accumulated commands will go out in the next packet
		return qfalse;
	}

	return qtrue;
}


/*
===================
CL_WritePacket

Create and send the command packet to the server
Including both the reliable commands and the usercmds

During normal gameplay, a client packet will contain something like:

4	sequence number
2	qport
4	serverid
4	acknowledged sequence number
4	clc.serverCommandSequence
<optional reliable commands>
1	clc_move or clc_moveNoDelta
1	command count
<count * usercmds>

===================
*/
void CL_WritePacket( int repeat ) {
	msg_t		buf;
	byte		data[ MAX_MSGLEN_BUF ];
	int			i, j, n;
	usercmd_t	*cmd, *oldcmd;
	usercmd_t	nullcmd;
	int			packetNum;
	int			oldPacketNum;
	int			count, key;

	// don't send anything if playing back a demo
	if ( clc.demoplaying || cls.state == CA_CINEMATIC ) {
		return;
	}

	Com_Memset( &nullcmd, 0, sizeof(nullcmd) );
	oldcmd = &nullcmd;

	MSG_Init( &buf, data, MAX_MSGLEN );

	MSG_Bitstream( &buf );
	// write the current serverId so the server
	// can tell if this is from the current gameState
	MSG_WriteLong( &buf, cl.serverId );

	// write the last message we received, which can
	// be used for delta compression, and is also used
	// to tell if we dropped a gamestate
	MSG_WriteLong( &buf, clc.serverMessageSequence );

	// write the last reliable message we received
	MSG_WriteLong( &buf, clc.serverCommandSequence );

	// write any unacknowledged clientCommands
	n = clc.reliableSequence - clc.reliableAcknowledge;
	for ( i = 0; i < n; i++ ) {
		const int index = clc.reliableAcknowledge + 1 + i;
		MSG_WriteByte( &buf, clc_clientCommand );
		MSG_WriteLong( &buf, index );
		MSG_WriteString( &buf, clc.reliableCommands[ index & ( MAX_RELIABLE_COMMANDS - 1 ) ] );
	}

	// CL_PacketDue guarantees that all fresh commands fit. Trim only
	// the oldest duplicates when cl_packetdup requests more history.
	oldPacketNum = (clc.netchan.outgoingSequence - 1 - cl_packetdup->integer) & CL_OUTPACKET_MASK;
	count = (int)((unsigned)cl.cmdNumber - cl.outPackets[oldPacketNum].p_cmdNumber);
	if ( count > MAX_PACKET_USERCMDS ) {
		count = MAX_PACKET_USERCMDS;
	}
	if ( count >= 1 ) {
		if ( cl_showSend->integer ) {
			Com_Printf( "(%i)", count );
		}

		// begin a client move command
		if ( cl_nodelta->integer || !cl.snap.valid || clc.demowaiting || clc.serverMessageSequence != cl.snap.messageNum ) {
			MSG_WriteByte( &buf, clc_moveNoDelta );
		} else {
			MSG_WriteByte( &buf, clc_move );
		}

		// write the command count
		MSG_WriteByte( &buf, count );

		// use the checksum feed in the key
		key = clc.checksumFeed;
		// also use the message acknowledge
		key ^= clc.serverMessageSequence;
		// also use the last acknowledged server command in the key
		key ^= MSG_HashKey(clc.serverCommands[ clc.serverCommandSequence & CL_SERVER_COMMAND_MASK ], 32);

		// write the oldest command first
		for ( i = 0 ; i < count ; i++ ) {
			j = ((unsigned)cl.cmdNumber - count + i + 1) & CL_CMD_MASK;
			cmd = &cl.cmds[j];
			MSG_WriteDeltaUsercmdKey (&buf, key, oldcmd, cmd);
			oldcmd = cmd;
		}
	}

	//
	// deliver the message
	//
	packetNum = clc.netchan.outgoingSequence & CL_OUTPACKET_MASK;
	// wall-clock stamp for ping measurement: cls.realtime only advances
	// per rendered frame, which would quantize ping to the frame interval
	cl.outPackets[ packetNum ].p_realtime = Sys_Milliseconds();
	cl.outPackets[ packetNum ].p_serverTime = oldcmd->serverTime;
	cl.outPackets[ packetNum ].p_cmdNumber = cl.cmdNumber;
	cl.outPackets[ packetNum ].p_hasCmd = count > 0;
	cl.cmdTiming.lastPacketTime = cl.cmdTiming.time;
	clc.lastPacketSentTime = cl.outPackets[ packetNum ].p_realtime;

	if ( cl_showSend->integer ) {
		Com_Printf( "%i ", buf.cursize );
	}

	MSG_WriteByte( &buf, clc_EOF );

	if ( buf.overflowed ) {
		if ( cls.state >= CA_CONNECTED && cls.state != CA_CINEMATIC ) {
			cls.state = CA_CONNECTING; // to avoid recursive error
		}
		Com_Error( ERR_DROP, "%s: message overflowed", __func__ );
	}

	if ( repeat == 0 || clc.netchan.remoteAddress.type == NA_LOOPBACK ) {
		CL_Netchan_Transmit( &clc.netchan, &buf );
	} else {
		CL_Netchan_Enqueue( &clc.netchan, &buf, repeat + 1 );
		NET_FlushPacketQueue( 0 );
	}
}


/*
=================
CL_SendCmdAt

Builds fixed-step usercmds up to "now" and sends due packets
(see CL_CreateNewCommandsAt/CL_PacketDue). Called from
Com_PhysicsStep on the physics thread (and, as a fallback if
that thread could not be created, from the Com_Frame wait-loop
pump with the current event time), so gameplay network traffic
runs on the cl_cmdFPS cadence even between rendered frames.
While connecting (no gamestate, hence no cmd steps) packets
are still sent at the old realtime-based retransmit cadence.
=================
*/
void CL_SendCmdAt( int now ) {
	if ( cls.state < CA_CONNECTED ) {
		return;
	}

	if ( com_sv_running->integer && sv_paused->integer && cl_paused->integer ) {
		cl.cmdTiming.running = qfalse;
		CL_DiscardPendingInput( now );
		return;
	}

	if ( cls.state < CA_PRIMED ) {
		Com_Memset( &cl.cmdTiming, 0, sizeof( cl.cmdTiming ) );
		CL_DiscardPendingInput( now );
		// No cmd steps yet, but reliable commands still need to go out.
		if ( CL_ReadyToSendPacket() ) {
			CL_WritePacket( 0 );
		}
		return;
	}

	// Demos still create commands; CL_PacketDue suppresses transmission.
	CL_CreateNewCommandsAt( now );
}




/*
============
CL_InitInput
============
*/
void CL_InitInput( void ) {
	Cmd_AddCommand ("centerview",IN_CenterView);

	Cmd_AddCommand ("+moveup",IN_UpDown);
	Cmd_AddCommand ("-moveup",IN_UpUp);
	Cmd_AddCommand ("+movedown",IN_DownDown);
	Cmd_AddCommand ("-movedown",IN_DownUp);
	Cmd_AddCommand ("+left",IN_LeftDown);
	Cmd_AddCommand ("-left",IN_LeftUp);
	Cmd_AddCommand ("+right",IN_RightDown);
	Cmd_AddCommand ("-right",IN_RightUp);
	Cmd_AddCommand ("+forward",IN_ForwardDown);
	Cmd_AddCommand ("-forward",IN_ForwardUp);
	Cmd_AddCommand ("+back",IN_BackDown);
	Cmd_AddCommand ("-back",IN_BackUp);
	Cmd_AddCommand ("+lookup", IN_LookupDown);
	Cmd_AddCommand ("-lookup", IN_LookupUp);
	Cmd_AddCommand ("+lookdown", IN_LookdownDown);
	Cmd_AddCommand ("-lookdown", IN_LookdownUp);
	Cmd_AddCommand ("+strafe", IN_StrafeDown);
	Cmd_AddCommand ("-strafe", IN_StrafeUp);
	Cmd_AddCommand ("+moveleft", IN_MoveleftDown);
	Cmd_AddCommand ("-moveleft", IN_MoveleftUp);
	Cmd_AddCommand ("+moveright", IN_MoverightDown);
	Cmd_AddCommand ("-moveright", IN_MoverightUp);
	Cmd_AddCommand ("+speed", IN_SpeedDown);
	Cmd_AddCommand ("-speed", IN_SpeedUp);
	Cmd_AddCommand ("+attack", IN_Button0Down);
	Cmd_AddCommand ("-attack", IN_Button0Up);
	Cmd_AddCommand ("+button0", IN_Button0Down);
	Cmd_AddCommand ("-button0", IN_Button0Up);
	Cmd_AddCommand ("+button1", IN_Button1Down);
	Cmd_AddCommand ("-button1", IN_Button1Up);
	Cmd_AddCommand ("+button2", IN_Button2Down);
	Cmd_AddCommand ("-button2", IN_Button2Up);
	Cmd_AddCommand ("+button3", IN_Button3Down);
	Cmd_AddCommand ("-button3", IN_Button3Up);
	Cmd_AddCommand ("+button4", IN_Button4Down);
	Cmd_AddCommand ("-button4", IN_Button4Up);
	Cmd_AddCommand ("+button5", IN_Button5Down);
	Cmd_AddCommand ("-button5", IN_Button5Up);
	Cmd_AddCommand ("+button6", IN_Button6Down);
	Cmd_AddCommand ("-button6", IN_Button6Up);
	Cmd_AddCommand ("+button7", IN_Button7Down);
	Cmd_AddCommand ("-button7", IN_Button7Up);
	Cmd_AddCommand ("+button8", IN_Button8Down);
	Cmd_AddCommand ("-button8", IN_Button8Up);
	Cmd_AddCommand ("+button9", IN_Button9Down);
	Cmd_AddCommand ("-button9", IN_Button9Up);
	Cmd_AddCommand ("+button10", IN_Button10Down);
	Cmd_AddCommand ("-button10", IN_Button10Up);
	Cmd_AddCommand ("+button11", IN_Button11Down);
	Cmd_AddCommand ("-button11", IN_Button11Up);
	Cmd_AddCommand ("+button12", IN_Button12Down);
	Cmd_AddCommand ("-button12", IN_Button12Up);
	Cmd_AddCommand ("+button13", IN_Button13Down);
	Cmd_AddCommand ("-button13", IN_Button13Up);
	Cmd_AddCommand ("+button14", IN_Button14Down);
	Cmd_AddCommand ("-button14", IN_Button14Up);
	Cmd_AddCommand ("+button15", IN_Button15Down);
	Cmd_AddCommand ("-button15", IN_Button15Up);
	Cmd_AddCommand ("+mlook", IN_MLookDown);
	Cmd_AddCommand ("-mlook", IN_MLookUp);

	cl_nodelta = Cvar_Get( "cl_nodelta", "0", CVAR_DEVELOPER );
	Cvar_SetDescription( cl_nodelta, "Flag server to disable delta compression on server snapshots." );
	cl_debugMove = Cvar_Get( "cl_debugMove", "0", 0 );
	Cvar_CheckRange( cl_debugMove, "0", "2", CV_INTEGER );
	Cvar_SetDescription( cl_debugMove, "Prints a graph of view angle deltas.\n 0: Disabled\n 1: Yaw\n 2: Pitch" );

	cl_showSend = Cvar_Get( "cl_showSend", "0", CVAR_TEMP );
	Cvar_SetDescription( cl_showSend, "Prints client to server packet information." );

	cl_yawspeed = Cvar_Get( "cl_yawspeed", "140", CVAR_ARCHIVE_ND );
	Cvar_SetDescription( cl_yawspeed, "Side-to-side turning speed using keys (+left and +right)." );
	cl_pitchspeed = Cvar_Get( "cl_pitchspeed", "140", CVAR_ARCHIVE_ND );
	Cvar_SetDescription( cl_pitchspeed, "Up and down pitching speed using keys (+lookup and +lookdown)." );
	cl_anglespeedkey = Cvar_Get( "cl_anglespeedkey", "1.5", 0 );
	Cvar_SetDescription( cl_anglespeedkey, "Set the speed that the direction keys (not mouse) change the view angle." );

	cl_cmdFPS = Cvar_Get( "cl_cmdFPS", "500", CVAR_ARCHIVE_ND | CVAR_PROTECTED );
	Cvar_CheckRange( cl_cmdFPS, "50", "1000", CV_INTEGER );
	Cvar_SetDescription( cl_cmdFPS, "Live client game tick rate (input, prediction, audio) and network scheduler frequency, independent of display FPS." );


	cl_pmoveFPS = Cvar_Get( "pmove_FPS", "125", CVAR_ARCHIVE_ND | CVAR_PROTECTED );
	Cvar_CheckRange( cl_pmoveFPS, "0", "1000", CV_INTEGER );
	Cvar_SetDescription( cl_pmoveFPS, "Movement commands per second for prediction and server, capped at cl_cmdFPS. 0 uses cl_cmdFPS; minimum positive rate is 30." );

	cl_maxpackets = Cvar_Get ("cl_maxpackets", "125", CVAR_ARCHIVE );
	Cvar_CheckRange( cl_maxpackets, "15", "125", CV_INTEGER );
	Cvar_SetDescription( cl_maxpackets, "Target client packets per second, independent of render framerate. A full packet of new usercmds is sent early to avoid losing input." );
	cl_packetdup = Cvar_Get( "cl_packetdup", "1", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( cl_packetdup, "0", "5", CV_INTEGER );
	Cvar_SetDescription( cl_packetdup, "Repeat movement commands from this many previous packets, up to the protocol limit of 32 commands per packet." );

	cl_run = Cvar_Get( "cl_run", "1", CVAR_ARCHIVE_ND );
	Cvar_SetDescription( cl_run, "Persistent player running movement." );
	cl_sensitivity = Cvar_Get( "sensitivity", "5", CVAR_ARCHIVE );
	Cvar_SetDescription( cl_sensitivity, "Sets base mouse sensitivity (mouse speed)." );
	cl_mouseAccel = Cvar_Get( "cl_mouseAccel", "0", CVAR_ARCHIVE_ND );
	Cvar_SetDescription( cl_mouseAccel, "Toggle the use of mouse acceleration the mouse speeds up or becomes more sensitive as it continues in one direction." );
	cl_freelook = Cvar_Get( "cl_freelook", "1", CVAR_ARCHIVE_ND );
	Cvar_SetDescription( cl_freelook, "Allow pitching or up/down look with mouse." );

	// 0: legacy mouse acceleration
	// 1: new implementation
	cl_mouseAccelStyle = Cvar_Get( "cl_mouseAccelStyle", "0", CVAR_ARCHIVE_ND );
	Cvar_SetDescription( cl_mouseAccelStyle, "Choose between two different mouse acceleration styles." );
	// offset for the power function (for style 1, ignored otherwise)
	// this should be set to the max rate value
	cl_mouseAccelOffset = Cvar_Get( "cl_mouseAccelOffset", "5", CVAR_ARCHIVE_ND );
	Cvar_CheckRange( cl_mouseAccelOffset, "0.001", "50000", CV_FLOAT );
	Cvar_SetDescription( cl_mouseAccelOffset, "Sets how much base mouse delta will be doubled by acceleration. Requires 'cl_mouseAccelStyle 1'." );

	cl_showMouseRate = Cvar_Get( "cl_showMouseRate", "0", 0 );
	Cvar_SetDescription( cl_showMouseRate, "Prints mouse acceleration info when 'cl_mouseAccel' has a value set (rate of mouse samples per frame)." );

	m_pitch = Cvar_Get( "m_pitch", "0.022", CVAR_ARCHIVE_ND );
	Cvar_SetDescription( m_pitch, "Set the up and down movement distance of the player in relation to how much the mouse moves." );
	m_yaw = Cvar_Get( "m_yaw", "0.022", CVAR_ARCHIVE_ND );
	Cvar_SetDescription( m_yaw, "Set the speed at which the player's screen moves left and right while using the mouse." );
	m_forward = Cvar_Get( "m_forward", "0.25", CVAR_ARCHIVE_ND );
	Cvar_SetDescription( m_forward, "Set the back and forth movement distance of the player in relation to how much the mouse moves." );
	m_side = Cvar_Get( "m_side", "0.25", CVAR_ARCHIVE_ND );
	Cvar_SetDescription( m_side, "Set the strafe movement distance of the player in relation to how much the mouse moves." );
#ifdef MACOS_X
	// Input is jittery on OS X w/o this
	m_filter = Cvar_Get( "m_filter", "1", CVAR_ARCHIVE_ND );
#else
	m_filter = Cvar_Get( "m_filter", "0", CVAR_ARCHIVE_ND );
#endif
	Cvar_SetDescription( m_filter, "Toggle use of mouse 'smoothing'." );
}


/*
============
CL_ClearInput
============
*/
void CL_ClearInput( void ) {
	Cmd_RemoveCommand ("centerview");

	Cmd_RemoveCommand ("+moveup");
	Cmd_RemoveCommand ("-moveup");
	Cmd_RemoveCommand ("+movedown");
	Cmd_RemoveCommand ("-movedown");
	Cmd_RemoveCommand ("+left");
	Cmd_RemoveCommand ("-left");
	Cmd_RemoveCommand ("+right");
	Cmd_RemoveCommand ("-right");
	Cmd_RemoveCommand ("+forward");
	Cmd_RemoveCommand ("-forward");
	Cmd_RemoveCommand ("+back");
	Cmd_RemoveCommand ("-back");
	Cmd_RemoveCommand ("+lookup");
	Cmd_RemoveCommand ("-lookup");
	Cmd_RemoveCommand ("+lookdown");
	Cmd_RemoveCommand ("-lookdown");
	Cmd_RemoveCommand ("+strafe");
	Cmd_RemoveCommand ("-strafe");
	Cmd_RemoveCommand ("+moveleft");
	Cmd_RemoveCommand ("-moveleft");
	Cmd_RemoveCommand ("+moveright");
	Cmd_RemoveCommand ("-moveright");
	Cmd_RemoveCommand ("+speed");
	Cmd_RemoveCommand ("-speed");
	Cmd_RemoveCommand ("+attack");
	Cmd_RemoveCommand ("-attack");
	Cmd_RemoveCommand ("+button0");
	Cmd_RemoveCommand ("-button0");
	Cmd_RemoveCommand ("+button1");
	Cmd_RemoveCommand ("-button1");
	Cmd_RemoveCommand ("+button2");
	Cmd_RemoveCommand ("-button2");
	Cmd_RemoveCommand ("+button3");
	Cmd_RemoveCommand ("-button3");
	Cmd_RemoveCommand ("+button4");
	Cmd_RemoveCommand ("-button4");
	Cmd_RemoveCommand ("+button5");
	Cmd_RemoveCommand ("-button5");
	Cmd_RemoveCommand ("+button6");
	Cmd_RemoveCommand ("-button6");
	Cmd_RemoveCommand ("+button7");
	Cmd_RemoveCommand ("-button7");
	Cmd_RemoveCommand ("+button8");
	Cmd_RemoveCommand ("-button8");
	Cmd_RemoveCommand ("+button9");
	Cmd_RemoveCommand ("-button9");
	Cmd_RemoveCommand ("+button10");
	Cmd_RemoveCommand ("-button10");
	Cmd_RemoveCommand ("+button11");
	Cmd_RemoveCommand ("-button11");
	Cmd_RemoveCommand ("+button12");
	Cmd_RemoveCommand ("-button12");
	Cmd_RemoveCommand ("+button13");
	Cmd_RemoveCommand ("-button13");
	Cmd_RemoveCommand ("+button14");
	Cmd_RemoveCommand ("-button14");
	Cmd_RemoveCommand ("+button15");
	Cmd_RemoveCommand ("-button15");
	Cmd_RemoveCommand ("+mlook");
	Cmd_RemoveCommand ("-mlook");
}
