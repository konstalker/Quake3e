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
// cl_cgame.c  -- client system interaction with client game

#include "client.h"
#include "cl_interpolation.h"

#include "../botlib/botlib.h"

extern	botlib_export_t	*botlib_export;

//extern qboolean loadCamera(const char *name);
//extern void startCamera(int time);
//extern qboolean getCameraInfo(int time, vec3_t *origin, vec3_t *angles);

/*
====================
CL_GetGameState
====================
*/
static void CL_GetGameState( gameState_t *gs ) {
	*gs = cl.gameState;
}


/*
====================
CL_GetGlconfig
====================
*/
static void CL_GetGlconfig( glconfig_t *glconfig ) {
	*glconfig = cls.glconfig;
}


/*
====================
CL_GetUserCmd
====================
*/
static qboolean CL_GetUserCmd( int cmdNumber, usercmd_t *ucmd ) {
	int head = cl.draw.active ? cl.draw.cmdNumber : cl.cmdNumber;
	int age = (int)((unsigned)head - cmdNumber);

	// can't return anything that we haven't created yet
	if ( age < 0 ) {
		Com_Error( ERR_DROP, "CL_GetUserCmd: cmdNumber (%i) > cl.cmdNumber (%i)", cmdNumber, head );
	}

	// the usercmd has been overwritten in the wrapping
	// buffer because it is too far out of date
	if ( age >= CL_CMD_BACKUP ) {
		return qfalse;
	}

	*ucmd = (cl.draw.active ? cl.draw.cmds : cl.cmds)[cmdNumber & CL_CMD_MASK];

	return qtrue;
}


/*
====================
CL_GetCurrentCmdNumber
====================
*/
static int CL_GetCurrentCmdNumber( void ) {
	return cl.draw.active ? cl.draw.cmdNumber : cl.cmdNumber;
}


/*
====================
CL_GetCurrentSnapshotNumber
====================
*/
static void CL_GetCurrentSnapshotNumber( int *snapshotNumber, int *serverTime ) {
	const clSnapshot_t *snap = cl.draw.active ? &cl.draw.snap : &cl.snap;
	*snapshotNumber = snap->messageNum;
	*serverTime = snap->serverTime;
}


/*
====================
CL_GetSnapshot
====================
*/
static qboolean CL_GetSnapshot( int snapshotNumber, snapshot_t *snapshot ) {
	const clSnapshotPayload_t *payload;
	const clSnapshot_t *clSnap;
	qboolean pinned = cl.draw.active;
	int count;
	int head = pinned ? cl.draw.snap.messageNum : cl.snap.messageNum;
	if ( (int)((unsigned)head - snapshotNumber) < 0 ) {
		Com_Error( ERR_DROP, "CL_GetSnapshot: snapshotNumber (%i) > cl.snapshot.messageNum (%i)", snapshotNumber, head );
	}

	payload = CL_GetSnapshotPayload( snapshotNumber, pinned );
	if ( !payload )
		return qfalse;
	clSnap = &payload->snap;

	// Copy out to the legacy VM ABI, never exposing the engine's payload.
	snapshot->snapFlags = clSnap->snapFlags;
	snapshot->serverCommandSequence = clSnap->serverCommandNum;
	snapshot->ping = clSnap->ping;
	snapshot->serverTime = clSnap->serverTime;
	Com_Memcpy( snapshot->areamask, clSnap->areamask, sizeof( snapshot->areamask ) );
	snapshot->ps = clSnap->ps;
	count = clSnap->numEntities;
	if ( count > MAX_ENTITIES_IN_SNAPSHOT ) {
		Com_LockEngine();
		Com_DPrintf( "CL_GetSnapshot: truncated %i entities to %i\n", count, MAX_ENTITIES_IN_SNAPSHOT );
		Com_UnlockEngine();
		count = MAX_ENTITIES_IN_SNAPSHOT;
	}
	snapshot->numEntities = count;
	Com_Memcpy( snapshot->entities, payload->entities, count * sizeof( entityState_t ) );

	// FIXME: configstring changes and server commands!!!

	return qtrue;
}


/*
=====================
CL_SetUserCmdValue
=====================
*/
static void CL_SetUserCmdValue( int userCmdValue, float sensitivityScale ) {
	cl.cgameUserCmdValue = userCmdValue;
	cl.cgameSensitivity = sensitivityScale;
}


/*
=====================
CL_AddCgameCommand
=====================
*/
static void CL_AddCgameCommand( const char *cmdName ) {
	Cmd_AddCommand( cmdName, NULL );
}


/*
=====================
CL_ConfigstringModified
=====================
*/
static void CL_ConfigstringModified( void ) {
	const char	*old, *s;
	int			i, index;
	const char	*dup;
	gameState_t	oldGs;
	int			len;

	index = atoi( Cmd_Argv(1) );
	if ( (unsigned) index >= MAX_CONFIGSTRINGS ) {
		Com_Error( ERR_DROP, "%s: bad configstring index %i", __func__, index );
	}
	// get everything after "cs <num>"
	s = Cmd_ArgsFrom(2);

	old = cl.gameState.stringData + cl.gameState.stringOffsets[ index ];
	if ( !strcmp( old, s ) ) {
		return;		// unchanged
	}

	// build the new gameState_t
	oldGs = cl.gameState;

	Com_Memset( &cl.gameState, 0, sizeof( cl.gameState ) );

	// leave the first 0 for uninitialized strings
	cl.gameState.dataCount = 1;

	for ( i = 0; i < MAX_CONFIGSTRINGS; i++ ) {
		if ( i == index ) {
			dup = s;
		} else {
			dup = oldGs.stringData + oldGs.stringOffsets[ i ];
		}
		if ( !dup[0] ) {
			continue;		// leave with the default empty string
		}

		len = strlen( dup );

		if ( len + 1 + cl.gameState.dataCount > MAX_GAMESTATE_CHARS ) {
			Com_Error( ERR_DROP, "%s: MAX_GAMESTATE_CHARS exceeded", __func__ );
		}

		// append it to the gameState string buffer
		cl.gameState.stringOffsets[ i ] = cl.gameState.dataCount;
		Com_Memcpy( cl.gameState.stringData + cl.gameState.dataCount, dup, len + 1 );
		cl.gameState.dataCount += len + 1;
	}

	if ( index == CS_SYSTEMINFO ) {
		// parse serverId and other cvars
		CL_SystemInfoChanged( qfalse );
	}
}


/*
===================
CL_GetServerCommand

Set up argc/argv for the given command
===================
*/
static qboolean CL_GetServerCommand( int serverCommandNumber ) {
	const char *s;
	const char *cmd;
	static char bigConfigString[BIG_INFO_STRING];
	int argc, index;

	// if we have irretrievably lost a reliable command, drop the connection
	if ( clc.serverCommandSequence - serverCommandNumber >= CL_SERVER_COMMANDS ) {
		// when a demo record was started after the client got a whole bunch of
		// reliable commands then the client never got those first reliable commands
		if ( clc.demoplaying ) {
			Cmd_Clear();
			return qfalse;
		}
		Com_Error( ERR_DROP, "CL_GetServerCommand: a reliable command was cycled out" );
		return qfalse;
	}

	if ( clc.serverCommandSequence - serverCommandNumber < 0 ) {
		Com_Error( ERR_DROP, "CL_GetServerCommand: requested a command not received" );
		return qfalse;
	}

	index = serverCommandNumber & CL_SERVER_COMMAND_MASK;
	s = clc.serverCommands[ index ];
	clc.lastExecutedServerCommand = serverCommandNumber;

	Com_DPrintf( "serverCommand: %i : %s\n", serverCommandNumber, s );

	if ( clc.serverCommandsIgnore[ index ] ) {
		Cmd_Clear();
		return qfalse;
	}

rescan:
	Cmd_TokenizeString( s );
	cmd = Cmd_Argv(0);
	argc = Cmd_Argc();

	if ( !strcmp( cmd, "disconnect" ) ) {
		// https://zerowing.idsoftware.com/bugzilla/show_bug.cgi?id=552
		// allow server to indicate why they were disconnected
		if ( argc >= 2 )
			Com_Error( ERR_SERVERDISCONNECT, "Server disconnected - %s", Cmd_Argv( 1 ) );
		else
			Com_Error( ERR_SERVERDISCONNECT, "Server disconnected" );
	}

	if ( !strcmp( cmd, "bcs0" ) ) {
		Com_sprintf( bigConfigString, BIG_INFO_STRING, "cs %s \"%s", Cmd_Argv(1), Cmd_Argv(2) );
		return qfalse;
	}

	if ( !strcmp( cmd, "bcs1" ) ) {
		s = Cmd_Argv(2);
		if( strlen(bigConfigString) + strlen(s) >= BIG_INFO_STRING ) {
			Com_Error( ERR_DROP, "bcs exceeded BIG_INFO_STRING" );
		}
		strcat( bigConfigString, s );
		return qfalse;
	}

	if ( !strcmp( cmd, "bcs2" ) ) {
		s = Cmd_Argv(2);
		if( strlen(bigConfigString) + strlen(s) + 1 >= BIG_INFO_STRING ) {
			Com_Error( ERR_DROP, "bcs exceeded BIG_INFO_STRING" );
		}
		strcat( bigConfigString, s );
		strcat( bigConfigString, "\"" );
		s = bigConfigString;
		goto rescan;
	}

	if ( !strcmp( cmd, "cs" ) ) {
		CL_ConfigstringModified();
		// reparse the string, because CL_ConfigstringModified may have done another Cmd_TokenizeString()
		Cmd_TokenizeString( s );
		return qtrue;
	}

	if ( !strcmp( cmd, "map_restart" ) ) {
		int i;

		// clear notify lines and outgoing commands before passing
		// the restart to the cgame
		Con_ClearNotify();
		// reparse the string, because Con_ClearNotify() may have done another Cmd_TokenizeString()
		Cmd_TokenizeString( s );
		Com_Memset( cl.cmds, 0, sizeof( cl.cmds ) );
		Com_Memset( cl.draw.cmds, 0, sizeof( cl.draw.cmds ) );
		Com_Memset( &cl.cmdTiming, 0, sizeof( cl.cmdTiming ) );
		Com_Memset( &cl.draw.cmdTiming, 0, sizeof( cl.draw.cmdTiming ) );
		Com_Memset( &cl.mouse, 0, sizeof( cl.mouse ) );
		CL_ResetInterpolation();
		// Keep the cgame's sequence number, but never resend cleared slots.
		for ( i = 0; i < CL_OUTPACKET_BACKUP; i++ ) {
			cl.outPackets[i].p_cmdNumber = cl.cmdNumber;
			cl.outPackets[i].p_hasCmd = qfalse;
		}
		cls.lastVidRestart = Sys_Milliseconds(); // hack for OSP mod
		return qtrue;
	}

	// the clientLevelShot command is used during development
	// to generate 128*128 screenshots from the intermission
	// point of levels for the menu system to use
	// we pass it along to the cgame to make appropriate adjustments,
	// but we also clear the console and notify lines here
	if ( !strcmp( cmd, "clientLevelShot" ) ) {
		// don't do it if we aren't running the server locally,
		// otherwise malicious remote servers could overwrite
		// the existing thumbnails
		if ( !com_sv_running->integer ) {
			return qfalse;
		}
		// close the console
		Con_Close();
		// take a special screenshot next frame
		Cbuf_AddText( "wait ; wait ; wait ; wait ; screenshot levelshot\n" );
		return qtrue;
	}

	// we may want to put a "connect to other server" command here

	// cgame can now act on the command
	return qtrue;
}


/*
====================
CL_CM_LoadMap

Just adds default parameters that cgame doesn't need to know about
====================
*/
static void CL_CM_LoadMap( const char *mapname ) {
	int		checksum;
	void	*buf;

	// A queued draw may still be using the world's visibility data.
	CL_SyncRenderer();
	Hunk_AllocPreference( h_low );

	buf = CM_LoadMap( mapname, 1, &checksum );
	if ( buf ) {
		// we need this memory for a renderer module later
		// Hunk_FreeTempMemory( buf );
	}
}


/*
====================
CL_ShutdonwCGame

====================
*/
void CL_ShutdownCGame( void ) {

	Key_SetCatcher( Key_GetCatcher( ) & ~KEYCATCH_CGAME );
	cls.cgameStarted = qfalse;

	if ( !cgvm ) {
		return;
	}

	re.VertexLighting( qfalse );

	VM_Call( cgvm, 0, CG_SHUTDOWN );
	VM_Free( cgvm );
	cgvm = NULL;
	FS_VM_CloseFiles( H_CGAME );

	if ( !com_sv_running->integer ) {
		CM_ClearMap();
	}
}


static int FloatAsInt( float f ) {
	floatint_t fi;
	fi.f = f;
	return fi.i;
}


static void *VM_ArgPtr( intptr_t intValue ) {

	if ( !intValue || cgvm == NULL )
	  return NULL;

	if ( cgvm->entryPoint )
		return (void *)(intValue);
	else
		return (void *)(cgvm->dataBase + (intValue & cgvm->dataMask));
}


static qboolean CL_GetValue( char* value, int valueSize, const char* key ) {

	if ( !Q_stricmp( key, "trap_R_AddRefEntityToScene2" ) ) {
		Com_sprintf( value, valueSize, "%i", CG_R_ADDREFENTITYTOSCENE2 );
		return qtrue;
	}

	if ( !Q_stricmp( key, "trap_R_ForceFixedDLights" ) ) {
		Com_sprintf( value, valueSize, "%i", CG_R_FORCEFIXEDDLIGHTS );
		return qtrue;
	}

	if ( !Q_stricmp( key, "trap_R_AddLinearLightToScene_Q3E" ) && re.AddLinearLightToScene ) {
		Com_sprintf( value, valueSize, "%i", CG_R_ADDLINEARLIGHTTOSCENE );
		return qtrue;
	}

	if ( !Q_stricmp( key, "trap_IsRecordingDemo" ) ) {
		Com_sprintf( value, valueSize, "%i", CG_IS_RECORDING_DEMO );
		return qtrue;
	}

	if ( !Q_stricmp( key, "trap_Cvar_SetDescription_Q3E" ) ) {
		Com_sprintf( value, valueSize, "%i", CG_CVAR_SETDESCRIPTION );
		return qtrue;
	}

	if ( !Q_stricmp( key, "trap_Key_CapsLockOn_Q3E" ) ) {
		Com_sprintf( value, valueSize, "%i", CG_KEY_CAPSLOCK_ON );
		return qtrue;
	}

	return qfalse;
}


static void CL_ForceFixedDlights( void ) {
	cvar_t *cv;

	cv = Cvar_Get( "r_dlightMode", "1", 0 );
	if ( cv ) {
		Cvar_CheckRange( cv, "1", "2", CV_INTEGER );
	}
}


/*
====================
CL_CgameSystemCalls

The cgame module is making a system call
====================
*/
enum { CG_PMOVE_FIXED = -1, CG_PMOVE_MSEC = -2 };

static int CL_PmoveCvarHandle( const char *name ) {
	if ( !Q_stricmp( name, "pmove_fixed" ) ) return CG_PMOVE_FIXED;
	if ( !Q_stricmp( name, "pmove_msec" ) ) return CG_PMOVE_MSEC;
	return 0;
}

static int CL_PmoveCvarValue( int handle ) {
	// Only the server can require additional rounding in its game VM.
	// Otherwise prediction uses the unmodified local movement windows.
	if ( handle == CG_PMOVE_FIXED )
		return cl.pmoveFixed;
	return cl.pmoveMsec > 0 ? cl.pmoveMsec : 8;
}

static void CL_UpdatePmoveCvar( vmCvar_t *cv, int handle ) {
	int value = CL_PmoveCvarValue( handle );
	if ( cv->integer != value || !cv->string[0] ) {
		cv->modificationCount = (int)((unsigned)cv->modificationCount + 1);
		cv->value = cv->integer = value;
		Com_sprintf( cv->string, sizeof( cv->string ), "%d", value );
	}
}

static unsigned CL_CgameTraceOptions( void ) {
	// The non-concurrent VM path already holds the engine lock.
	return cl.draw.active ? cl.draw.traceOptions : CM_GetTraceOptions();
}

static qboolean CL_SkipRenderMotion( void ) {
	if ( !CL_RenderDrawSkipped() )
		return qfalse;

	// Discard this tick's submissions, not the last rendered samples.
	renderMotion.count = 0;
	renderMotion.collecting = qfalse;
	return qtrue;
}

static intptr_t CL_CgameSystemCalls( intptr_t *args ) {
	switch( args[0] ) {
	case CG_PRINT:
		Com_Printf( "%s", (const char*)VMA(1) );
		return 0;
	case CG_ERROR:
		Com_Error( ERR_DROP, "%s", (const char*)VMA(1) );
		return 0;
	case CG_MILLISECONDS:
		return Sys_Milliseconds();
	case CG_CVAR_REGISTER: {
		int handle = CL_PmoveCvarHandle( VMA(2) );
		if ( handle ) {
			if ( args[1] ) {
				vmCvar_t *cv = VMA(1);
				if ( !cgvm->entryPoint ) VM_CHECKBOUNDS( cgvm, args[1], sizeof( *cv ) );
				Com_Memset( cv, 0, sizeof( *cv ) );
				cv->handle = handle;
				CL_UpdatePmoveCvar( cv, handle );
			}
		} else {
			Cvar_Register( VMA(1), VMA(2), VMA(3), args[4], cgvm->privateFlag );
		}
		return 0;
	}
	case CG_CVAR_UPDATE: {
		vmCvar_t *cv = VMA(1);
		if ( !cgvm->entryPoint ) VM_CHECKBOUNDS( cgvm, args[1], sizeof( *cv ) );
		if ( cv && (cv->handle == CG_PMOVE_FIXED || cv->handle == CG_PMOVE_MSEC) )
			CL_UpdatePmoveCvar( cv, cv->handle );
		else
			Cvar_Update( cv, cgvm->privateFlag );
		return 0;
	}
	case CG_CVAR_SET:
		if ( !CL_PmoveCvarHandle( VMA(1) ) )
			Cvar_SetSafe( VMA(1), VMA(2) );
		return 0;
	case CG_CVAR_VARIABLESTRINGBUFFER: {
		int handle = CL_PmoveCvarHandle( VMA(1) );
		VM_CHECKBOUNDS( cgvm, args[2], args[3] );
		if ( handle ) {
			if ( args[3] > 0 ) Com_sprintf( VMA(2), args[3], "%d", CL_PmoveCvarValue( handle ) );
		} else {
			Cvar_VariableStringBufferSafe( VMA(1), VMA(2), args[3], CVAR_PRIVATE );
		}
		return 0;
	}
	case CG_ARGC:
		return Cmd_Argc();
	case CG_ARGV:
		VM_CHECKBOUNDS( cgvm, args[2], args[3] );
		Cmd_ArgvBuffer( args[1], VMA(2), args[3] );
		return 0;
	case CG_ARGS:
		VM_CHECKBOUNDS( cgvm, args[1], args[2] );
		Cmd_ArgsBuffer( VMA(1), args[2] );
		return 0;

	case CG_FS_FOPENFILE:
		return FS_VM_OpenFile( VMA(1), VMA(2), args[3], H_CGAME );
	case CG_FS_READ:
		VM_CHECKBOUNDS( cgvm, args[1], args[2] );
		FS_VM_ReadFile( VMA(1), args[2], args[3], H_CGAME );
		return 0;
	case CG_FS_WRITE:
		VM_CHECKBOUNDS( cgvm, args[1], args[2] );
		FS_VM_WriteFile( VMA(1), args[2], args[3], H_CGAME );
		return 0;
	case CG_FS_FCLOSEFILE:
		FS_VM_CloseFile( args[1], H_CGAME );
		return 0;
	case CG_FS_SEEK:
		return FS_VM_SeekFile( args[1], args[2], args[3], H_CGAME );

	case CG_SENDCONSOLECOMMAND: {
		const char *cmd = VMA(1);
		Cbuf_NestedAdd( cmd );
		return 0;
	}
	case CG_ADDCOMMAND:
		CL_AddCgameCommand( VMA(1) );
		return 0;
	case CG_REMOVECOMMAND:
		Cmd_RemoveCommandSafe( VMA(1) );
		return 0;
	case CG_SENDCLIENTCOMMAND:
		CL_AddReliableCommand( VMA(1), qfalse );
		return 0;
	case CG_UPDATESCREEN:
		// this is used during lengthy level loading, so pump message loop
		// Com_EventLoop();	// FIXME: if a server restarts here, BAD THINGS HAPPEN!
		// We can't call Com_EventLoop here, a restart will crash and this _does_ happen
		// if there is a map change while we are downloading at pk3.
		// ZOID
		SCR_UpdateScreen();
		return 0;
	case CG_CM_LOADMAP:
		CL_CM_LoadMap( VMA(1) );
		return 0;
	case CG_CM_NUMINLINEMODELS:
		return CM_NumInlineModels();
	case CG_CM_INLINEMODEL:
		return CM_InlineModel( args[1] );
	case CG_CM_TEMPBOXMODEL:
		return CM_TempBoxModel( VMA(1), VMA(2), /*int capsule*/ qfalse );
	case CG_CM_TEMPCAPSULEMODEL:
		return CM_TempBoxModel( VMA(1), VMA(2), /*int capsule*/ qtrue );
	case CG_CM_POINTCONTENTS:
		return CM_PointContents( VMA(1), args[2] );
	case CG_CM_TRANSFORMEDPOINTCONTENTS:
		return CM_TransformedPointContents( VMA(1), args[2], VMA(3), VMA(4) );
	case CG_CM_BOXTRACE:
	case CG_CM_CAPSULETRACE:
		CM_BoxTraceWithOptions( VMA(1), VMA(2), VMA(3), VMA(4), VMA(5), args[6], args[7],
			args[0] == CG_CM_CAPSULETRACE, CL_CgameTraceOptions() );
		return 0;
	case CG_CM_TRANSFORMEDBOXTRACE:
	case CG_CM_TRANSFORMEDCAPSULETRACE:
		CM_TransformedBoxTraceWithOptions( VMA(1), VMA(2), VMA(3), VMA(4), VMA(5), args[6], args[7], VMA(8), VMA(9),
			args[0] == CG_CM_TRANSFORMEDCAPSULETRACE, CL_CgameTraceOptions() );
		return 0;
	case CG_CM_MARKFRAGMENTS:
		VM_CHECKBOUNDS3( cgvm, args[2], args[1], sizeof( vec3_t ) );
		VM_CHECKBOUNDS3( cgvm, args[5], args[4], sizeof( vec3_t ) );
		VM_CHECKBOUNDS3( cgvm, args[7], args[6], sizeof( markFragment_t ) );
		return re.MarkFragments( args[1], VMA(2), VMA(3), args[4], VMA(5), args[6], VMA(7) );
	case CG_S_STARTSOUND:
		S_StartSound( VMA(1), args[2], args[3], args[4] );
		return 0;
	case CG_S_STARTLOCALSOUND:
		S_StartLocalSound( args[1], args[2] );
		return 0;
	case CG_S_CLEARLOOPINGSOUNDS:
		S_ClearLoopingSounds(args[1]);
		return 0;
	case CG_S_ADDLOOPINGSOUND:
		S_AddLoopingSound( args[1], VMA(2), VMA(3), args[4] );
		return 0;
	case CG_S_ADDREALLOOPINGSOUND:
		S_AddRealLoopingSound( args[1], VMA(2), VMA(3), args[4] );
		return 0;
	case CG_S_STOPLOOPINGSOUND:
		S_StopLoopingSound( args[1] );
		return 0;
	case CG_S_UPDATEENTITYPOSITION:
		S_UpdateEntityPosition( args[1], VMA(2) );
		return 0;
	case CG_S_RESPATIALIZE:
		S_Respatialize( args[1], VMA(2), VMA(3), args[4] );
		return 0;
	case CG_S_REGISTERSOUND:
		return S_RegisterSound( VMA(1), args[2] );
	case CG_S_STARTBACKGROUNDTRACK:
		S_StartBackgroundTrack( VMA(1), VMA(2) );
		return 0;
	case CG_R_LOADWORLDMAP:
		re.LoadWorld( VMA(1) );
		return 0;
	case CG_R_REGISTERMODEL:
		return re.RegisterModel( VMA(1) );
	case CG_R_REGISTERSKIN:
		return re.RegisterSkin( VMA(1) );
	case CG_R_REGISTERSHADER:
		return re.RegisterShader( VMA(1) );
	case CG_R_REGISTERSHADERNOMIP:
		return re.RegisterShaderNoMip( VMA(1) );
	case CG_R_REGISTERFONT:
		if ( !args[3] )
			return 0;
		VM_CHECKBOUNDS( cgvm, args[3], sizeof( fontInfo_t ) );
		re.RegisterFont( VMA(1), args[2], VMA(3) );
		return 0;
	case CG_R_CLEARSCENE:
		renderMotion.count = 0;
		re.ClearScene();
		return 0;
	case CG_R_ADDREFENTITYTOSCENE:
	case CG_R_ADDREFENTITYTOSCENE2:
		CL_SubmitEntity( VMA(1), args[0] == CG_R_ADDREFENTITYTOSCENE2 );
		return 0;
	case CG_R_ADDPOLYTOSCENE:
	case CG_R_ADDPOLYSTOSCENE: {
		int verts = args[2];
		int num = args[0] == CG_R_ADDPOLYTOSCENE ? 1 : args[4];
		if ( !args[1] || !args[3] || verts <= 0 || num <= 0 )
			return 0;
		if ( (uint64_t)verts * num > (uint64_t)INT_MAX / sizeof( polyVert_t ) )
			Com_Error( ERR_DROP, "CG_R_ADDPOLYSTOSCENE: poly vertex count overflow" );
		VM_CHECKBOUNDS3( cgvm, args[3], verts * num, sizeof( polyVert_t ) );
		re.AddPolyToScene( args[1], verts, VMA(3), num );
		return 0;
	}
	case CG_R_LIGHTFORPOINT:
		return re.LightForPoint( VMA(1), VMA(2), VMA(3), VMA(4) );
	case CG_R_ADDLIGHTTOSCENE:
		re.AddLightToScene( VMA(1), VMF(2), VMF(3), VMF(4), VMF(5) );
		return 0;
	case CG_R_ADDADDITIVELIGHTTOSCENE:
		re.AddAdditiveLightToScene( VMA(1), VMF(2), VMF(3), VMF(4), VMF(5) );
		return 0;
	case CG_R_RENDERSCENE:
		CL_SubmitScene( VMA(1) );
		return 0;
	case CG_R_SETCOLOR:
		re.SetColor( VMA(1) );
		return 0;
	case CG_R_DRAWSTRETCHPIC:
		re.DrawStretchPic( VMF(1), VMF(2), VMF(3), VMF(4), VMF(5), VMF(6), VMF(7), VMF(8), args[9] );
		return 0;
	case CG_R_MODELBOUNDS:
		re.ModelBounds( args[1], VMA(2), VMA(3) );
		return 0;
	case CG_R_LERPTAG:
		return re.LerpTag( VMA(1), args[2], args[3], args[4], VMF(5), VMA(6) );
	case CG_GETGLCONFIG:
		VM_CHECKBOUNDS( cgvm, args[1], sizeof( glconfig_t ) );
		CL_GetGlconfig( VMA(1) );
		return 0;
	case CG_GETGAMESTATE:
		VM_CHECKBOUNDS( cgvm, args[1], sizeof( gameState_t ) );
		CL_GetGameState( VMA(1) );
		return 0;
	case CG_GETCURRENTSNAPSHOTNUMBER:
		CL_GetCurrentSnapshotNumber( VMA(1), VMA(2) );
		return 0;
	case CG_GETSNAPSHOT:
		if ( !args[2] )
			return qfalse;
		VM_CHECKBOUNDS( cgvm, args[2], sizeof( snapshot_t ) );
		return CL_GetSnapshot( args[1], VMA(2) );
	case CG_GETSERVERCOMMAND:
		return CL_GetServerCommand( args[1] );
	case CG_GETCURRENTCMDNUMBER:
		return CL_GetCurrentCmdNumber();
	case CG_GETUSERCMD:
		return CL_GetUserCmd( args[1], VMA(2) );
	case CG_SETUSERCMDVALUE:
		CL_SetUserCmdValue( args[1], VMF(2) );
		return 0;
	case CG_MEMORY_REMAINING:
		return Hunk_MemoryRemaining();
	case CG_KEY_ISDOWN:
		return Key_IsDown( args[1] );
	case CG_KEY_GETCATCHER:
		return Key_GetCatcher();
	case CG_KEY_SETCATCHER:
		// Don't allow the cgame module to close the console
		Key_SetCatcher( args[1] | ( Key_GetCatcher( ) & KEYCATCH_CONSOLE ) );
		return 0;
	case CG_KEY_GETKEY:
		return Key_GetKey( VMA(1) );

	// shared syscalls
	case TRAP_MEMSET:
		VM_CHECKBOUNDS( cgvm, args[1], args[3] );
		Com_Memset( VMA(1), args[2], args[3] );
		return args[1];
	case TRAP_MEMCPY:
		VM_CHECKBOUNDS2( cgvm, args[1], args[2], args[3] );
		Com_Memcpy( VMA(1), VMA(2), args[3] );
		return args[1];
	case TRAP_STRNCPY:
		VM_CHECKBOUNDS( cgvm, args[1], args[3] );
		Q_strncpy( VMA(1), VMA(2), args[3] );
		return args[1];
	case TRAP_SIN:
		return FloatAsInt( sin( VMF(1) ) );
	case TRAP_COS:
		return FloatAsInt( cos( VMF(1) ) );
	case TRAP_ATAN2:
		return FloatAsInt( atan2( VMF(1), VMF(2) ) );
	case TRAP_SQRT:
		return FloatAsInt( sqrt( VMF(1) ) );

	case CG_FLOOR:
		return FloatAsInt( floor( VMF(1) ) );
	case CG_CEIL:
		return FloatAsInt( ceil( VMF(1) ) );
	case CG_TESTPRINTINT:
		if ( !VMA(1) ) return 0;
		return sprintf( VMA(1), "%i", (int)args[2] );
	case CG_TESTPRINTFLOAT:
		if ( !VMA(1) ) return 0;
		return sprintf( VMA(1), "%f", VMF(2) );
	case CG_ACOS:
		return FloatAsInt( Q_acos( VMF(1) ) );

	case CG_PC_ADD_GLOBAL_DEFINE:
		return botlib_export->PC_AddGlobalDefine( VMA(1) );
	case CG_PC_LOAD_SOURCE:
		return botlib_export->PC_LoadSourceHandle( VMA(1) );
	case CG_PC_FREE_SOURCE:
		return botlib_export->PC_FreeSourceHandle( args[1] );
	case CG_PC_READ_TOKEN:
		return botlib_export->PC_ReadTokenHandle( args[1], VMA(2) );
	case CG_PC_SOURCE_FILE_AND_LINE:
		return botlib_export->PC_SourceFileAndLine( args[1], VMA(2), VMA(3) );

	case CG_S_STOPBACKGROUNDTRACK:
		S_StopBackgroundTrack();
		return 0;

	case CG_REAL_TIME:
		return Com_RealTime( VMA(1) );
	case CG_SNAPVECTOR:
		Sys_SnapVector( VMA(1) );
		return 0;

	case CG_CIN_PLAYCINEMATIC:
		return CIN_PlayCinematic(VMA(1), args[2], args[3], args[4], args[5], args[6]);

	case CG_CIN_STOPCINEMATIC:
		return CIN_StopCinematic(args[1]);

	case CG_CIN_RUNCINEMATIC:
		return CIN_RunCinematic(args[1]);

	case CG_CIN_DRAWCINEMATIC:
		CIN_DrawCinematic(args[1]);
		return 0;

	case CG_CIN_SETEXTENTS:
		CIN_SetExtents(args[1], args[2], args[3], args[4], args[5]);
		return 0;

	case CG_R_REMAP_SHADER:
		re.RemapShader( VMA(1), VMA(2), VMA(3) );
		return 0;

/*
	case CG_LOADCAMERA:
		return loadCamera(VMA(1));

	case CG_STARTCAMERA:
		startCamera(args[1]);
		return 0;

	case CG_GETCAMERAINFO:
		return getCameraInfo(args[1], VMA(2), VMA(3));
*/
	case CG_GET_ENTITY_TOKEN:
		VM_CHECKBOUNDS( cgvm, args[1], args[2] );
		return re.GetEntityToken( VMA(1), args[2] );

	case CG_R_INPVS:
		return re.inPVS( VMA(1), VMA(2) );

	// engine extensions
	case CG_R_ADDLINEARLIGHTTOSCENE:
		re.AddLinearLightToScene( VMA(1), VMA(2), VMF(3), VMF(4), VMF(5), VMF(6) );
		return 0;

	case CG_R_FORCEFIXEDDLIGHTS:
		CL_ForceFixedDlights();
		return 0;

	case CG_IS_RECORDING_DEMO:
		return clc.demorecording;

	case CG_CVAR_SETDESCRIPTION:
		Cvar_SetDescription2( (const char*)VMA(1), (const char*)VMA(2) );
		return 0;

	case CG_KEY_CAPSLOCK_ON:
		return Key_CapsLockOn();

	case CG_TRAP_GETVALUE:
		VM_CHECKBOUNDS( cgvm, args[1], args[2] );
		return CL_GetValue( VMA(1), args[2], VMA(3) );

	default:
		Com_Error( ERR_DROP, "Bad cgame system trap: %ld", (long int) args[0] );
	}
	return 0;
}


// Only draw traps over pinned history, immutable world data or private state
// may run unlocked. The main thread owns cgvm and the map lifetime; the server
// VM still takes the engine lock, including for area portals and botlib.
static intptr_t CL_DispatchCgameCall( intptr_t *args ) {
	intptr_t result;
	if ( (args[0] == CG_R_ADDREFENTITYTOSCENE || args[0] == CG_R_ADDREFENTITYTOSCENE2 ||
		args[0] == CG_R_RENDERSCENE) && CL_SkipRenderMotion() )
		return 0;
	if ( !cl.draw.active )
		return CL_CgameSystemCalls( args );

	switch ( args[0] ) {
	// Immutable draw heads and payloads, and thread-local command tokens.
	case CG_GETCURRENTSNAPSHOTNUMBER:
	case CG_GETSNAPSHOT:
	case CG_GETCURRENTCMDNUMBER:
	case CG_GETUSERCMD:
	case CG_ARGC:
	case CG_ARGV:
	case CG_ARGS:
	// Collision queries share BSP/vis only; temporary hulls are per thread.
	case CG_CM_NUMINLINEMODELS:
	case CG_CM_INLINEMODEL:
	case CG_CM_TEMPBOXMODEL:
	case CG_CM_TEMPCAPSULEMODEL:
	case CG_CM_POINTCONTENTS:
	case CG_CM_TRANSFORMEDPOINTCONTENTS:
	case CG_CM_BOXTRACE:
	case CG_CM_CAPSULETRACE:
	case CG_CM_TRANSFORMEDBOXTRACE:
	case CG_CM_TRANSFORMEDCAPSULETRACE:
	case CG_CM_MARKFRAGMENTS:
	case CG_R_INPVS:
	// Pure operations on this VM's memory, or the system clock.
	case TRAP_MEMSET:
	case TRAP_MEMCPY:
	case TRAP_STRNCPY:
	case TRAP_SIN:
	case TRAP_COS:
	case TRAP_ATAN2:
	case TRAP_SQRT:
	case CG_FLOOR:
	case CG_CEIL:
	case CG_TESTPRINTINT:
	case CG_TESTPRINTFLOAT:
	case CG_ACOS:
	case CG_SNAPVECTOR:
	case CG_MILLISECONDS:
		return CL_CgameSystemCalls( args );
	case CG_R_ADDREFENTITYTOSCENE:
	case CG_R_ADDREFENTITYTOSCENE2:
		// The non-overflow path only copies into the main-thread queue.
		if ( renderMotion.collecting && renderMotion.count < ARRAY_LEN( renderMotion.queue ) )
			return CL_CgameSystemCalls( args );
		// fall through
	case CG_R_CLEARSCENE:
	case CG_R_ADDPOLYTOSCENE:
	case CG_R_ADDPOLYSTOSCENE:
	case CG_R_ADDLIGHTTOSCENE:
	case CG_R_ADDADDITIVELIGHTTOSCENE:
	case CG_R_ADDLINEARLIGHTTOSCENE:
	case CG_R_RENDERSCENE:
	case CG_R_SETCOLOR:
	case CG_R_DRAWSTRETCHPIC:
		if ( CL_RenderDrawSkipped() )
			return 0;
		// The builder is private to the game thread. A synchronous trap
		// can end recording mid-frame, so check ownership on every call.
		if ( CL_RecordingDraws() )
			return CL_CgameSystemCalls( args );
		break;
	default:
		break;
	}

	// Live engine state: cvars (including reads), FS/allocators, commands,
	// bot/parser state, input, sound and the synchronous renderer fallback.
	Com_LockEngine();
	result = CL_CgameSystemCalls( args );
	Com_UnlockEngine();
	return result;
}

/*
====================
CL_DllSyscall
====================
*/
static intptr_t QDECL CL_DllSyscall( intptr_t arg, ... ) {
#if !id386 || defined __clang__
	intptr_t	args[10]; // max.count for cgame
	va_list	ap;
	int i;

	args[0] = arg;
	va_start( ap, arg );
	for (i = 1; i < ARRAY_LEN( args ); i++ )
		args[ i ] = va_arg( ap, intptr_t );
	va_end( ap );

	return CL_DispatchCgameCall( args );
#else
	return CL_DispatchCgameCall( &arg );
#endif
}


/*
====================
CL_InitCGame

Should only be called by CL_StartHunkUsers
====================
*/
void CL_InitCGame( void ) {
	const char			*info;
	const char			*mapname;
	int					t1, t2;
	vmInterpret_t		interpret;

	Cbuf_NestedReset();

	Com_Memset( &renderMotion, 0, sizeof( renderMotion ) );
	cl_interpolation = Cvar_Get( "cl_interpolation", "1", CVAR_ARCHIVE_ND | CVAR_PROTECTED );
	Cvar_SetDescription( cl_interpolation, "Three-point smoothing of camera, weapon and tracked scene objects without changing game state." );
	cl_interpolationPredict = Cvar_Get( "cl_interpolationPredict", "0.5", CVAR_ARCHIVE_ND | CVAR_PROTECTED );
	Cvar_CheckRange( cl_interpolationPredict, "0", "1", CV_FLOAT );
	Cvar_SetDescription( cl_interpolationPredict, "Fraction of the camera interpolation delay to predict (0 to 1, at most 8 ms). Does not affect aim or remote players." );

	t1 = Sys_Milliseconds();

	// put away the console
	Con_Close();

	// find the current mapname
	info = cl.gameState.stringData + cl.gameState.stringOffsets[ CS_SERVERINFO ];
	mapname = Info_ValueForKey( info, "mapname" );
	Com_sprintf( cl.mapname, sizeof( cl.mapname ), "maps/%s.bsp", mapname );

	// allow vertex lighting for in-game elements
	re.VertexLighting( qtrue );

	// load the dll or bytecode
	interpret = Cvar_VariableIntegerValue( "vm_cgame" );
	if ( cl_connectedToPureServer )
	{
		// if sv_pure is set we only allow qvms to be loaded
		if ( interpret != VMI_COMPILED && interpret != VMI_BYTECODE )
			interpret = VMI_COMPILED;
	}

	cgvm = VM_Create( VM_CGAME, CL_DispatchCgameCall, CL_DllSyscall, interpret );
	if ( !cgvm ) {
		Com_Error( ERR_DROP, "VM_Create on cgame failed" );
	}
	cls.state = CA_LOADING;

	// init for this gamestate
	// use the lastExecutedServerCommand instead of the serverCommandSequence
	// otherwise server commands sent just before a gamestate are dropped
	VM_Call( cgvm, 3, CG_INIT, clc.serverMessageSequence, clc.lastExecutedServerCommand, clc.clientNum );

	// reset any CVAR_CHEAT cvars registered by cgame
	if ( !clc.demoplaying && !cl_connectedToCheatServer )
		Cvar_SetCheatState();

	// we will send a usercmd this frame, which
	// will cause the server to send us the first snapshot
	cls.state = CA_PRIMED;

	t2 = Sys_Milliseconds();

	Com_Printf( "CL_InitCGame: %5.2f seconds\n", (t2-t1)/1000.0 );

	// have the renderer touch all its images, so they are present
	// on the card even if the driver does deferred loading
	re.EndRegistration();

	// make sure everything is paged in
	if (!Sys_LowPhysicalMemory()) {
		Com_TouchMemory();
	}

	// clear anything that got printed
	Con_ClearNotify ();

	// do not allow vid_restart for first time
	cls.lastVidRestart = Sys_Milliseconds();
}


/*
====================
CL_GameCommand

See if the current console command is claimed by the cgame
====================
*/

qboolean CL_GameCommand( void ) {
	qboolean bRes;

	if ( !cgvm ) {
		return qfalse;
	}

	bRes = (qboolean)VM_Call( cgvm, 0, CG_CONSOLE_COMMAND );

	Cbuf_NestedReset();

	return bRes;
}


/*
=====================
CL_CGameRendering
=====================
*/
void CL_CGameRendering( stereoFrame_t stereo ) {
	qboolean concurrent = cl.draw.active, demo = clc.demoplaying;
	int serverTime = cl.serverTime;
	if ( !CL_SkipRenderMotion() )
		CL_BeginInterpolation();
	if ( concurrent )
		Com_UnlockEngine();
	VM_Call( cgvm, 3, CG_DRAW_ACTIVE_FRAME, serverTime, stereo, demo );
	if ( concurrent )
		Com_LockEngine();
	if ( !CL_SkipRenderMotion() && renderMotion.collecting ) {
		CL_FlushEntities();
		CL_ResetInterpolation();
		renderMotion.collecting = qfalse;
	}
#ifdef DEBUG
	VM_Debug( 0 );
#endif
}


/*
=================
CL_AdjustTimeDelta

Adjust the clients view of server time.

We attempt to have cl.serverTime exactly equal the server's view
of time plus the timeNudge, but with variable latencies over
the internet it will often need to drift a bit to match conditions.

Our ideal time would be to have the adjusted time approach, but not pass,
the very latest snapshot.

Adjustments are only made when a new snapshot arrives with a rational
latency, which keeps the adjustment process framerate independent and
prevents massive overadjustment during times of significant packet loss
or bursted delayed packets.
=================
*/

#define	RESET_TIME	500

static void CL_AdjustTimeDelta( void ) {
	int		newDelta;
	int		deltaDelta;

	cl.newSnapshots = qfalse;

	// the delta never drifts when replaying a demo
	if ( clc.demoplaying ) {
		return;
	}

	// A packet burst provides only one current snapshot and one observation
	// of extrapolation. Reusing them would reverse the correction after a hitch.
	newDelta = cl.snap.serverTime - cls.realtime;
	deltaDelta = abs( newDelta - cl.serverTimeDelta );
	if ( deltaDelta > RESET_TIME ) {
		cl.serverTimeDelta = newDelta;
		cl.oldServerTime = cl.serverTime = cl.snap.serverTime;
		if ( cl_showTimeDelta->integer ) {
			Com_Printf( "<RESET> " );
		}
	} else if ( deltaDelta > 100 ) {
		if ( cl_showTimeDelta->integer ) {
			Com_Printf( "<FAST> " );
		}
		cl.serverTimeDelta = ( cl.serverTimeDelta + newDelta ) >> 1;
	} else if ( com_timescale->value == 0 || com_timescale->value == 1 ) {
		// Back off after extrapolation, otherwise reduce latency slowly.
		cl.serverTimeDelta += cl.extrapolatedSnapshot ? -2 : 1;
		cl.extrapolatedSnapshot = qfalse;
	}

	if ( cl_showTimeDelta->integer ) {
		Com_Printf( "%i ", cl.serverTimeDelta );
	}
}


/*
==================
CL_FirstSnapshot
==================
*/
static void CL_FirstSnapshot( void ) {
	// ignore snapshots that don't have entities
	if ( cl.snap.snapFlags & SNAPFLAG_NOT_ACTIVE ) {
		return;
	}
	cls.state = CA_ACTIVE;

	// clear old game so we will not switch back to old mod on disconnect
	CL_ResetOldGame();

	// set the timedelta so we are exactly on this first frame
	cl.serverTimeDelta = cl.snap.serverTime - cls.realtime;
	cl.oldServerTime = cl.snap.serverTime;

	clc.timeDemoBaseTime = cl.snap.serverTime;

	// if this is the first frame of active play,
	// execute the contents of activeAction now
	// this is to allow scripting a timedemo to start right
	// after loading
	if ( cl_activeAction->string[0] ) {
		Cbuf_AddText( cl_activeAction->string );
		Cbuf_AddText( "\n" );
		Cvar_Set( "activeAction", "" );
	}

	Sys_BeginProfiling();
}


/*
==================
CL_AvgPing

Calculates Average Ping from snapshots in buffer. Used by AutoNudge.
==================
*/
static float CL_AvgPing( void ) {
	int ping[PACKET_BACKUP];
	int count = 0;
	int i, j, iTemp;
	float result;

	for ( i = 0; i < PACKET_BACKUP; i++ ) {
		if ( cl.snapshots[i].valid && cl.snapshots[i].ping > 0 && cl.snapshots[i].ping < 999 ) {
			ping[count] = cl.snapshots[i].ping;
			count++;
		}
	}

	if ( count == 0 )
		return 0;

	// sort ping array
	for ( i = count - 1; i > 0; --i ) {
		for ( j = 0; j < i; ++j ) {
			if (ping[j] > ping[j + 1]) {
				iTemp = ping[j];
				ping[j] = ping[j + 1];
				ping[j + 1] = iTemp;
			}
		}
	}

	// use median average ping
	if ( (count % 2) == 0 )
		result = (ping[count / 2] + ping[(count / 2) - 1]) / 2.0f;
	else
		result = ping[count / 2];

	return result;
}


/*
==================
CL_TimeNudge

Returns either auto-nudge or cl_timeNudge value.
==================
*/
static int CL_TimeNudge( void ) {
	float autoNudge = cl_autoNudge->value;

	if ( autoNudge != 0.0f )
		return (int)((CL_AvgPing() * autoNudge) + 0.5f) * -1;
	else
		return cl_timeNudge->integer;
}


// Like snapshot playback, steer by elapsed time, not the number of VM calls.
// A falling median must not freeze the view until the new offset catches up.
static int CL_SampleAutoNudgeUs( int localTime ) {
	int elapsed = (int)((unsigned)localTime - cl.autoNudge.receivedTime);
	int limit = MAX( 0, MIN( elapsed, 10000 ) ) * 100; // 1 ms per 10 ms
	int change = cl.autoNudge.targetUs - cl.autoNudge.startUs;
	return cl.autoNudge.startUs + MAX( -limit, MIN( change, limit ) );
}

static int CL_RemoteTimeNudgeUs( void ) {
	if ( !cl_autoNudge->value ) {
		cl.autoNudge.valid = qfalse;
		return cl_timeNudge->integer * 1000;
	}
	if ( !cl.autoNudge.valid || cl.autoNudge.messageNum != cl.snap.messageNum ) {
		int target = CL_TimeNudge() * 1000;
		int received = cl.snapshotClock.receivedTime;
		cl.autoNudge.startUs = cl.autoNudge.valid ? CL_SampleAutoNudgeUs( received ) : target;
		cl.autoNudge.targetUs = target;
		cl.autoNudge.receivedTime = received;
		cl.autoNudge.messageNum = cl.snap.messageNum;
		cl.autoNudge.valid = qtrue;
	}
	return CL_SampleAutoNudgeUs( com_frameTime );
}

/*
==================
CL_SetCGameTime
==================
*/
void CL_SetCGameTime( void ) {
	qboolean demoFreezed;

	// getting a valid frame message ends the connection process
	if ( cls.state != CA_ACTIVE ) {
		if ( cls.state != CA_PRIMED ) {
			return;
		}
		if ( clc.demoplaying ) {
			// we shouldn't get the first snapshot on the same frame
			// as the gamestate, because it causes a bad time skip
			if ( !clc.firstDemoFrameSkipped ) {
				clc.firstDemoFrameSkipped = qtrue;
				return;
			}
			CL_ReadDemoMessage();
		}
		if ( cl.newSnapshots ) {
			cl.newSnapshots = qfalse;
			CL_FirstSnapshot();
		}
		if ( cls.state != CA_ACTIVE ) {
			return;
		}
	}

	// if we have gotten to this point, cl.snap is guaranteed to be valid
	if ( !cl.snap.valid ) {
		Com_Error( ERR_DROP, "CL_SetCGameTime: !cl.snap.valid" );
	}

	// allow pause in single player
	if ( sv_paused->integer && CL_CheckPaused() && com_sv_running->integer ) {
		// paused
		return;
	}

	if ( (int)((unsigned)cl.snap.serverTime - cl.oldFrameServerTime) < 0 ) {
		Com_Error( ERR_DROP, "cl.snap.serverTime < cl.oldFrameServerTime" );
	}
	cl.oldFrameServerTime = cl.snap.serverTime;

	// Network time is disciplined on receipt, not once per rendered frame.
	// Use the same monotonic epoch as the UDP stamp, even on sub-ms frames.
	if ( cl.snapshotClock.valid && !clc.demoplaying && !com_sv_running->integer &&
		com_timescale->value == 1.0f && !Cvar_VariableIntegerValue( "fixedtime" ) && !CL_VideoRecording() ) {
		int64_t playbackUs = CL_SnapshotPlaybackUs( &cl.snapshotClock, com_frameTime );
		int time = (int)(unsigned)((playbackUs - CL_RemoteTimeNudgeUs()) / 1000);
		cl.serverTimeDelta = (int)((unsigned)(playbackUs / 1000) - cls.realtime);
		if ( (int)((unsigned)time - cl.oldServerTime) >= 0 )
			cl.oldServerTime = time;
		cl.serverTime = cl.oldServerTime;
		if ( cl.newSnapshots && cl_showTimeDelta->integer )
			Com_Printf( "%i ", cl.serverTimeDelta );
		cl.newSnapshots = cl.extrapolatedSnapshot = qfalse;
		return;
	}

	// get our current view of time
	demoFreezed = clc.demoplaying && com_timescale->value == 0.0f;
	if ( demoFreezed ) {
		// \timescale 0 is used to lock a demo in place for single frame advances
		cl.serverTimeDelta -= cls.frametime;
	} else {
		// cl_timeNudge is a user adjustable cvar that allows more
		// or less latency to be added in the interest of better
		// smoothness or better responsiveness.
		cl.serverTime = cls.realtime + cl.serverTimeDelta - CL_TimeNudge();

		// guarantee that time will never flow backwards, even if
		// serverTimeDelta made an adjustment or cl_timeNudge was changed
		if ( cl.serverTime - cl.oldServerTime < 0 ) {
			cl.serverTime = cl.oldServerTime;
		}
		cl.oldServerTime = cl.serverTime;

		// note if we are almost past the latest frame (without timeNudge),
		// so we will try and adjust back a bit when the next snapshot arrives
		//if ( cls.realtime + cl.serverTimeDelta >= cl.snap.serverTime - 5 ) {
		if ( cls.realtime + cl.serverTimeDelta - cl.snap.serverTime >= -5 ) {
			cl.extrapolatedSnapshot = qtrue;
		}
	}

	// if we have gotten new snapshots, drift serverTimeDelta
	// don't do this every frame, or a period of packet loss would
	// make a huge adjustment
	if ( cl.newSnapshots ) {
		CL_AdjustTimeDelta();
	}

	if ( !clc.demoplaying ) {
		return;
	}

	// if we are playing a demo back, we can just keep reading
	// messages from the demo file until the cgame definitely
	// has valid snapshots to interpolate between

	// a timedemo will always use a deterministic set of time samples
	// no matter what speed machine it is run on,
	// while a normal demo may have different time samples
	// each time it is played back
	if ( com_timedemo->integer ) {
		if ( !clc.timeDemoStart ) {
			clc.timeDemoStart = Sys_Milliseconds();
		}
		clc.timeDemoFrames++;
		cl.serverTime = clc.timeDemoBaseTime + clc.timeDemoFrames * 50;
	}

	//while ( cl.serverTime >= cl.snap.serverTime ) {
	while ( cl.serverTime - cl.snap.serverTime >= 0 ) {
		// feed another message, which should change
		// the contents of cl.snap
		CL_ReadDemoMessage();
		if ( cls.state != CA_ACTIVE ) {
			return; // end of demo
		}
	}
}
