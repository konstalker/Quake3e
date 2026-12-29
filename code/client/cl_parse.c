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
// cl_parse.c  -- parse a message received from the server

#include "client.h"

static const char *svc_strings[] = {
	"svc_bad",
	"svc_nop",
	"svc_gamestate",
	"svc_configstring",
	"svc_baseline",
	"svc_serverCommand",
	"svc_download",
	"svc_snapshot",
	"svc_EOF",
	"svc_voipSpeex", // ioq3 extension
	"svc_voipOpus",  // ioq3 extension
};

static void SHOWNET( msg_t *msg, const char *s ) {
	if ( cl_shownet->integer >= 2) {
		Com_Printf ("%3i:%s\n", msg->readcount-1, s);
	}
}


/*
=========================================================================

MESSAGE PARSING

=========================================================================
*/

// Live history + one draw's history + a worker result and its base across a
// reset + a main-thread result. The main-thread base is already in history.
// This storage outlives cl: reset drops live refs, not a decoder's or draw's.
static clSnapshotPayload_t snapshotPool[2 * PACKET_BACKUP + 3];
static unsigned snapshotRefs[ARRAY_LEN( snapshotPool )];
static const clSnapshotPayload_t *drawSnapshotHistory[PACKET_BACKUP];
static uint64_t snapshotGeneration;

// Refcounts and the live index are changed only under the engine lock.
static clSnapshotPayload_t *CL_ReserveSnapshotBlock( void ) {
	int i;
	for ( i = 0; i < ARRAY_LEN( snapshotRefs ); i++ ) {
		if ( !snapshotRefs[i] ) {
			snapshotRefs[i] = 1;
			return &snapshotPool[i];
		}
	}
	Com_Error( ERR_FATAL, "CL_ReserveSnapshotBlock: snapshot pool exhausted" );
}

static void CL_ClearSnapshotSlot( const clSnapshotPayload_t **slot ) {
	if ( *slot ) {
		--snapshotRefs[*slot - snapshotPool];
		*slot = NULL;
	}
}

void CL_ResetSnapshotHistory( void ) {
	int i;
	++snapshotGeneration;
	for ( i = 0; i < PACKET_BACKUP; i++ )
		CL_ClearSnapshotSlot( &cl.snapshotHistory[i] );
}

void CL_PinSnapshotHistory( void ) {
	int i;
	for ( i = 0; i < PACKET_BACKUP; i++ ) {
		const clSnapshotPayload_t *payload = cl.snapshotHistory[i];
		if ( payload && CL_SnapshotInWindow( &payload->snap ) ) {
			++snapshotRefs[payload - snapshotPool];
			drawSnapshotHistory[i] = payload;
		}
	}
	cl.draw.snapshotHistory = drawSnapshotHistory;
}

void CL_UnpinSnapshotHistory( void ) {
	int i;
	cl.draw.snapshotHistory = NULL;
	for ( i = 0; i < PACKET_BACKUP; i++ )
		CL_ClearSnapshotSlot( &drawSnapshotHistory[i] );
}

// The result is private and the base (if any) pinned. Do not touch live
// client state here: even a decode error may belong to a retired gamestate.
static const char *CL_ReadSnapshotDelta( msg_t *msg, clSnapshotPayload_t *result, const clSnapshotPayload_t *base,
	const entityState_t *baselines, int showNet ) {
	clSnapshot_t *frame = &result->snap;
	int index = 0, previousCount = base ? base->snap.numEntities : 0;
	if ( showNet >= 2 )
		Com_Printf( "%3i:playerstate\n", msg->readcount - 1 );
	if ( !MSG_ReadDeltaPlayerstate( msg, base ? &base->snap.ps : NULL, &frame->ps, showNet ) )
		return "invalid playerState field count";
	if ( showNet >= 2 )
		Com_Printf( "%3i:packet entities\n", msg->readcount - 1 );

	for ( ;; ) {
		const entityState_t *from;
		entityState_t *to;
		int number = MSG_ReadEntitynum( msg );
		if ( number < 0 )
			return "end of message";

		// Merge the sorted delta stream with the previous snapshot. The
		// end marker also copies all remaining unchanged entities.
		while ( index < previousCount && base->entities[index].number < number ) {
			if ( frame->numEntities >= MAX_GENTITIES )
				return "too many entities";
			if ( showNet == 3 )
				Com_Printf( "%3i:  unchanged: %i\n", msg->readcount, base->entities[index].number );
			result->entities[frame->numEntities++] = base->entities[index++];
		}
		if ( number == MAX_GENTITIES - 1 )
			return NULL;
		if ( frame->numEntities >= MAX_GENTITIES )
			return "too many entities";
		if ( index < previousCount && base->entities[index].number == number ) {
			from = &base->entities[index++];
			if ( showNet == 3 )
				Com_Printf( "%3i:  delta: %i\n", msg->readcount, number );
		} else {
			from = &baselines[number];
			if ( showNet == 3 )
				Com_Printf( "%3i:  baseline: %i\n", msg->readcount, number );
		}
		to = &result->entities[frame->numEntities];
		if ( !MSG_ReadDeltaEntity( msg, from, to, number, showNet ) )
			return "invalid entityState field count";
		if ( to->number != MAX_GENTITIES - 1 )
			frame->numEntities++;
	}
}


/*
================
CL_ParseSnapshot

Publish the decoded payload and update the compatibility metadata only if
its delta is valid and still belongs to the current gamestate.
================
*/
static qboolean CL_ParseSnapshot( msg_t *msg, qboolean backend ) {
	static entityState_t workerBaselines[MAX_GENTITIES];
	clSnapshotPayload_t *result;
	const clSnapshotPayload_t *base = NULL;
	clSnapshot_t header = {0}, *frame;
	const char *error;
	qboolean stale = qfalse;
	int showNet = cl_shownet->integer;
	int delta, i, advance, slot;

	// Any server commands preceding svc_snapshot have been read already.
	header.serverCommandNum = clc.serverCommandSequence;
	header.serverTime = MSG_ReadLong( msg );
	header.receivedTime = msg->receivedTime ? msg->receivedTime : Sys_Milliseconds();
	header.messageNum = clc.serverMessageSequence;
	delta = MSG_ReadByte( msg );
	header.deltaNum = delta ? header.messageNum - delta : -1;
	header.snapFlags = MSG_ReadByte( msg );

	header.areabytes = MSG_ReadByte( msg );
	if ( (unsigned)header.areabytes > sizeof( header.areamask ) )
		Com_Error( ERR_DROP, "CL_ParseSnapshot: Invalid size %d for areamask", header.areabytes );
	MSG_ReadData( msg, header.areamask, header.areabytes );

	// Without a valid base, consume the delta but don't publish it. The
	// outgoing packet will request a full snapshot as before.
	if ( header.deltaNum <= 0 ) {
		header.valid = qtrue;
	} else {
		const clSnapshotPayload_t *old = cl.snapshotHistory[header.deltaNum & PACKET_MASK];
		if ( !old ) {
			Com_Printf( "Delta from invalid frame (not supposed to happen!).\n" );
		} else if ( old->snap.messageNum != header.deltaNum ) {
			Com_Printf( "Delta frame too old.\n" );
		} else if ( (unsigned)cl.parseEntitiesNum - old->snap.parseEntitiesNum > MAX_PARSE_ENTITIES - MAX_SNAPSHOT_ENTITIES ) {
			Com_Printf( "Delta parseEntitiesNum too old.\n" );
		} else {
			base = old;
			++snapshotRefs[base - snapshotPool];
			header.valid = qtrue;
		}
	}

	result = CL_ReserveSnapshotBlock();
	frame = &result->snap;
	*frame = header;
	if ( backend ) {
		uint64_t generation = snapshotGeneration;
		// Worker-only copy; the main thread may clear/replace the baselines
		// in cl while this decoder is outside the lock.
		if ( !cl.workerBaselinesValid ) {
			Com_Memcpy( workerBaselines, cl.entityBaselines, sizeof( workerBaselines ) );
			cl.workerBaselinesValid = qtrue;
		}
		Com_UnlockEngine();
		error = CL_ReadSnapshotDelta( msg, result, base, workerBaselines, showNet );
		Com_LockEngine();
		stale = generation != snapshotGeneration || !cl.workerBaselinesValid || clc.serverMessageSequence != frame->messageNum;
	} else {
		error = CL_ReadSnapshotDelta( msg, result, base, cl.entityBaselines, showNet );
	}
	if ( base )
		--snapshotRefs[base - snapshotPool];
	if ( stale || error || !frame->valid ) {
		--snapshotRefs[result - snapshotPool];
		if ( stale )
			return qfalse;
		if ( error )
			Com_Error( ERR_DROP, "CL_ParseSnapshot: %s", error );
		return qtrue;
	}

	frame->parseEntitiesNum = cl.parseEntitiesNum;
	frame->ping = 999;
	for ( i = 0; i < CL_OUTPACKET_BACKUP; i++ ) {
		unsigned slotNum = ((unsigned)clc.netchan.outgoingSequence - 1 - i) & CL_OUTPACKET_MASK;
		const outPacket_t *packet = &cl.outPackets[slotNum];
		int age;
		if ( !packet->p_hasCmd )
			continue;
		// A queued snapshot can predate packets sent while waiting for present.
		age = (int)((unsigned)frame->receivedTime - packet->p_realtime);
		if ( age >= 999 )
			break;
		if ( age >= 0 && (int)((unsigned)frame->ps.commandTime - packet->p_serverTime) >= 0 ) {
			frame->ping = age;
			break;
		}
	}

	// Invalidate skipped message slots, then transfer the reservation to
	// the live history. The payload is immutable from this point on.
	advance = (int)((unsigned)frame->messageNum - cl.snap.messageNum);
	for ( i = 1; i < advance && i < PACKET_BACKUP; i++ ) {
		slot = ((unsigned)frame->messageNum - i) & PACKET_MASK;
		CL_ClearSnapshotSlot( &cl.snapshotHistory[slot] );
		cl.snapshots[slot].valid = qfalse;
	}
	slot = frame->messageNum & PACKET_MASK;
	CL_ClearSnapshotSlot( &cl.snapshotHistory[slot] );
	cl.snapshotHistory[slot] = result;
	cl.snapshots[slot] = cl.snap = *frame;

	// Only CL_WriteSnapshot (re-recording playback) needs the old ring.
	// Live recording stores the original packets and never reads it.
	if ( clc.demoplaying ) {
		for ( i = 0; i < frame->numEntities; i++ )
			cl.parseEntities[((unsigned)frame->parseEntitiesNum + i) & (MAX_PARSE_ENTITIES - 1)] = result->entities[i];
	}
	cl.parseEntitiesNum = (int)((unsigned)cl.parseEntitiesNum + frame->numEntities);
	cl_paused->modified = qfalse;
	if ( frame->deltaNum <= 0 )
		clc.demowaiting = qfalse;
	if ( !clc.demoplaying && !com_sv_running->integer && !(frame->snapFlags & SNAPFLAG_NOT_ACTIVE) )
		CL_ObserveSnapshotTime( &cl.snapshotClock, frame->receivedTime, frame->serverTime, frame->snapFlags );

	if ( showNet == 3 )
		Com_Printf( "   snapshot:%i  delta:%i  ping:%i\n", frame->messageNum, frame->deltaNum, frame->ping );

	cl.newSnapshots = qtrue;
	clc.eventMask |= EM_SNAPSHOT;
	return qtrue;
}


//=====================================================================

int cl_connectedToPureServer;
int cl_connectedToCheatServer;

/*
==================
CL_SystemInfoChanged

The systeminfo configstring has been changed, so parse
new information out of it.  This will happen at every
gamestate, and possibly during gameplay.
==================
*/
void CL_SystemInfoChanged( qboolean onlyGame ) {
	const char		*systemInfo;
	const char		*s, *t;
	char			key[BIG_INFO_KEY];
	char			value[BIG_INFO_VALUE];

	systemInfo = cl.gameState.stringData + cl.gameState.stringOffsets[ CS_SYSTEMINFO ];
	// NOTE TTimo:
	// when the serverId changes, any further messages we send to the server will use this new serverId
	// https://zerowing.idsoftware.com/bugzilla/show_bug.cgi?id=475
	// in some cases, outdated cp commands might get sent with this news serverId
	cl.serverId = atoi( Info_ValueForKey( systemInfo, "sv_serverid" ) );

	// Mirror server movement rules for cgame prediction only. A server
	// cannot change the local command rate or leave cvars for the next map.
	cl.pmoveFixed = atoi( Info_ValueForKey( systemInfo, "pmove_fixed" ) ) != 0;
	cl.pmoveMsec = atoi( Info_ValueForKey( systemInfo, "pmove_msec" ) );
	if ( cl.pmoveMsec < 1 || cl.pmoveMsec > 1000 )
		cl.pmoveMsec = 8;

	// don't set any vars when playing a demo
	if ( clc.demoplaying ) {
		return;
	}

	s = Info_ValueForKey( systemInfo, "sv_pure" );
	cl_connectedToPureServer = atoi( s );

	// parse/update fs_game in first place
	s = Info_ValueForKey( systemInfo, "fs_game" );

	if ( FS_InvalidGameDir( s ) ) {
		Com_Printf( S_COLOR_YELLOW "WARNING: Server sent invalid fs_game value %s\n", s );
	} else {
		Cvar_Set( "fs_game", s );
	}

	// if game folder should not be set and it is set at the client side
	if ( *s == '\0' && *Cvar_VariableString( "fs_game" ) != '\0' ) {
		Cvar_Set( "fs_game", "" );
	}

	if ( onlyGame && Cvar_Flags( "fs_game" ) & CVAR_MODIFIED ) {
		// game directory change is needed
		// return early to avoid systeminfo-cvar pollution in current fs_game
		return;
	}

	if ( CL_GameSwitch() ) {
		// we just restored fs_game from saved systeminfo
		// reset modified flag to avoid unwanted side-effecfs
		Cvar_SetModified( "fs_game", qfalse );
	}

	s = Info_ValueForKey( systemInfo, "sv_cheats" );
	cl_connectedToCheatServer = atoi( s );
	if ( !cl_connectedToCheatServer ) {
		Cvar_SetCheatState();
	}

	if ( com_sv_running->integer ) {
		// no filesystem restrictions for localhost
		FS_PureServerSetLoadedPaks( "", "" );
		FS_PureServerSetReferencedPaks( "", "" );
	} else {
		// check pure server string
		s = Info_ValueForKey( systemInfo, "sv_paks" );
		t = Info_ValueForKey( systemInfo, "sv_pakNames" );
		FS_PureServerSetLoadedPaks( s, t );

		s = Info_ValueForKey( systemInfo, "sv_referencedPaks" );
		t = Info_ValueForKey( systemInfo, "sv_referencedPakNames" );
		FS_PureServerSetReferencedPaks( s, t );
	}

	// scan through all the variables in the systeminfo and locally set cvars to match
	s = systemInfo;
	do {
		int cvar_flags;

		s = Info_NextPair( s, key, value );
		if ( key[0] == '\0' ) {
			break;
		}

		// we don't really need any of these server cvars to be set on client-side
		if ( !Q_stricmp( key, "sv_pure" ) || !Q_stricmp( key, "sv_serverid" ) || !Q_stricmp( key, "sv_fps" ) ) {
			continue;
		}
		if ( !Q_stricmp( key, "sv_paks" ) || !Q_stricmp( key, "sv_pakNames" ) ) {
			continue;
		}
		if ( !Q_stricmp( key, "sv_referencedPaks" ) || !Q_stricmp( key, "sv_referencedPakNames" ) ) {
			continue;
		}

		if ( !Q_stricmp( key, "fs_game" ) ) {
			continue; // already processed
		}

		// Movement scheduling is local; cgame gets its settings through the VM bridge.
		if ( !Q_stricmp( key, "pmove_fixed" ) || !Q_stricmp( key, "pmove_msec" ) || !Q_stricmp( key, "pmove_FPS" ) ||
			!Q_stricmp( key, "cl_cmdFPS" ) || !Q_stricmp( key, "cl_interpolation" ) || !Q_stricmp( key, "cl_interpolationPredict" ) ) {
			continue;
		}

		if ( ( cvar_flags = Cvar_Flags( key ) ) == CVAR_NONEXISTENT )
			Cvar_Get( key, value, CVAR_SERVER_CREATED | CVAR_ROM );
		else
		{
			// If this cvar may not be modified by a server discard the value.
			if ( !(cvar_flags & ( CVAR_SYSTEMINFO | CVAR_SERVER_CREATED | CVAR_USER_CREATED ) ) )
			{
#ifndef STANDALONE
				if ( Q_stricmp( key, "g_synchronousClients" ) )
#endif
				{
					Com_Printf( S_COLOR_YELLOW "WARNING: server is not allowed to set %s=%s\n", key, value );
					continue;
				}
			}

			Cvar_SetSafe( key, value );
		}
	}
	while ( *s != '\0' );
}


/*
==================
CL_GameSwitch
==================
*/
qboolean CL_GameSwitch( void )
{
	return (cls.gameSwitch && !com_errorEntered);
}


/*
==================
CL_ParseServerInfo
==================
*/
static void CL_ParseServerInfo( void )
{
	const char *serverInfo;
	size_t	len;

	serverInfo = cl.gameState.stringData
		+ cl.gameState.stringOffsets[ CS_SERVERINFO ];

	clc.sv_allowDownload = atoi(Info_ValueForKey(serverInfo,
		"sv_allowDownload"));
	Q_strncpyz(clc.sv_dlURL,
		Info_ValueForKey(serverInfo, "sv_dlURL"),
		sizeof(clc.sv_dlURL));

	/* remove ending slash in URLs */
	len = strlen( clc.sv_dlURL );
	if ( len > 0 &&  clc.sv_dlURL[len-1] == '/' )
		clc.sv_dlURL[len-1] = '\0';
}


/*
==================
CL_ParseGamestate
==================
*/
static void CL_ParseGamestate( msg_t *msg ) {
	int				i;
	entityState_t	*es;
	int				newnum;
	entityState_t	nullstate;
	int				cmd;
	const char		*s;
	char			oldGame[ MAX_QPATH ];
	char			reconnectArgs[ MAX_CVAR_VALUE_STRING ];
	qboolean		gamedirModified;

	Con_Close();

	clc.connectPacketCount = 0;

	Com_Memset( &nullstate, 0, sizeof( nullstate ) );

	// clear old error message
	Cvar_Set( "com_errorMessage", "" );

	// wipe local client state
	CL_ClearState();

	// all configstring updates received before new gamestate must be discarded
	for ( i = 0; i < CL_SERVER_COMMANDS; i++ ) {
		s = clc.serverCommands[ i ];
		if ( !strncmp( s, "cs ", 3 ) || !strncmp( s, "bcs0 ", 5 ) || !strncmp( s, "bcs1 ", 5 ) || !strncmp( s, "bcs2 ", 5 ) ) {
			clc.serverCommandsIgnore[ i ] = qtrue;
		}
	}

	// a gamestate always marks a server command sequence
	clc.serverCommandSequence = MSG_ReadLong( msg );

	// parse all the configstrings and baselines
	cl.gameState.dataCount = 1;	// leave a 0 at the beginning for uninitialized configstrings
	while ( 1 ) {
		cmd = MSG_ReadByte( msg );

		if ( cmd == svc_EOF ) {
			break;
		}

		if ( cmd == svc_configstring ) {
			int		len;

			i = MSG_ReadShort( msg );
			if ( i < 0 || i >= MAX_CONFIGSTRINGS ) {
				Com_Error( ERR_DROP, "%s: configstring > MAX_CONFIGSTRINGS", __func__ );
			}

			s = MSG_ReadBigString( msg );
			len = strlen( s );

			if ( len + 1 + cl.gameState.dataCount > MAX_GAMESTATE_CHARS ) {
				Com_Error( ERR_DROP, "%s: MAX_GAMESTATE_CHARS exceeded: %i", __func__,
					len + 1 + cl.gameState.dataCount );
			}

			// append it to the gameState string buffer
			cl.gameState.stringOffsets[ i ] = cl.gameState.dataCount;
			Com_Memcpy( cl.gameState.stringData + cl.gameState.dataCount, s, len + 1 );
			cl.gameState.dataCount += len + 1;
		} else if ( cmd == svc_baseline ) {
			newnum = MSG_ReadEntitynum( msg );

			if ( newnum < 0 ) {
				Com_Error( ERR_DROP, "%s: end of message", __func__ );
			}

			if ( newnum >= MAX_GENTITIES ) {
				Com_Error( ERR_DROP, "%s: baseline number out of range: %i", __func__, newnum );
			}

			es = &cl.entityBaselines[ newnum ];
			if ( !MSG_ReadDeltaEntity( msg, &nullstate, es, newnum, cl_shownet->integer ) )
				Com_Error( ERR_DROP, "%s: invalid entityState field count", __func__ );
			cl.baselineUsed[ newnum ] = 1;
		} else {
			Com_Error( ERR_DROP, "%s: bad command byte", __func__ );
		}
	}

	clc.eventMask |= EM_GAMESTATE;

	clc.clientNum = MSG_ReadLong(msg);
	// read the checksum feed
	clc.checksumFeed = MSG_ReadLong( msg );

	// save old gamedir
	Cvar_VariableStringBuffer( "fs_game", oldGame, sizeof( oldGame ) );

	// parse useful values out of CS_SERVERINFO
	CL_ParseServerInfo();

	// parse serverId and other cvars
	CL_SystemInfoChanged( qtrue );

	// stop recording now so the demo won't have an unnecessary level load at the end.
	if ( cl_autoRecordDemo->integer && clc.demorecording ) {
		if ( !clc.demoplaying ) {
			CL_StopRecord_f();
		}
	}

	gamedirModified = ( Cvar_Flags( "fs_game" ) & CVAR_MODIFIED ) ? qtrue : qfalse;

	if ( !cl_oldGameSet && gamedirModified ) {
		cl_oldGameSet = qtrue;
		Q_strncpyz( cl_oldGame, oldGame, sizeof( cl_oldGame ) );
	}

	// try to keep gamestate and connection state during game switch
	cls.gameSwitch = gamedirModified;

	// preserve \cl_reconnectAgrs between online game directory changes
	// so after mod switch \reconnect will not restore old value from config but use new one
	if ( gamedirModified ) {
		Cvar_VariableStringBuffer( "cl_reconnectArgs", reconnectArgs, sizeof( reconnectArgs ) );
	}

	// reinitialize the filesystem if the game directory has changed
	FS_ConditionalRestart( clc.checksumFeed, gamedirModified );

	// restore \cl_reconnectAgrs
	if ( gamedirModified ) {
		Cvar_Set( "cl_reconnectArgs", reconnectArgs );
	}

	cls.gameSwitch = qfalse;

	// This used to call CL_StartHunkUsers, but now we enter the download state before loading the cgame
	CL_InitDownloads();

	// make sure the game starts
	Cvar_Set( "cl_paused", "0" );
}


/*
=====================
CL_ValidPakSignature

checks for valid ZIP signature
returns qtrue for normal and empty archives
=====================
*/
qboolean CL_ValidPakSignature( const byte *data, int len )
{
	// maybe it is not 100% correct to check for file size here
	// because we may receive more data in future packets
	// but situation when server sends fragmented/shortened
	// zip header in first packet - looks pretty suspicious
	if ( len < 22 )
		return qfalse; // minimal ZIP file length is 22 bytes

	if ( data[0] != 'P' || data[1] != 'K' )
		return qfalse;

	if ( data[2] == 0x3 && data[3] == 0x4 )
		return qtrue; // local file header

	if ( data[2] == 0x5 && data[3] == 0x6 )
		return qtrue; // EOCD

	return qfalse;
}

//=====================================================================

/*
=====================
CL_ParseDownload

A download message has been received from the server
=====================
*/
static void CL_ParseDownload( msg_t *msg ) {
	int		size;
	unsigned char data[ MAX_MSGLEN ];
	uint16_t block;

	if (!*clc.downloadTempName) {
		Com_Printf("Server sending download, but no download was requested\n");
		CL_AddReliableCommand( "stopdl", qfalse );
		return;
	}

	if ( clc.recordfile != FS_INVALID_HANDLE ) {
		CL_StopRecord_f();
	}

	// read the data
	block = MSG_ReadShort ( msg );

	if(!block && !clc.downloadBlock)
	{
		// block zero is special, contains file size
		clc.downloadSize = MSG_ReadLong ( msg );

		Cvar_SetIntegerValue( "cl_downloadSize", clc.downloadSize );

		if (clc.downloadSize < 0)
		{
			Com_Error( ERR_DROP, "%s", MSG_ReadString( msg ) );
			return;
		}
	}

	size = MSG_ReadShort ( msg );
	if (size < 0 || size > sizeof(data))
	{
		Com_Error(ERR_DROP, "CL_ParseDownload: Invalid size %d for download chunk", size);
		return;
	}

	MSG_ReadData(msg, data, size);

	if((clc.downloadBlock & 0xFFFF) != block)
	{
		Com_DPrintf( "CL_ParseDownload: Expected block %d, got %d\n", (clc.downloadBlock & 0xFFFF), block);
		return;
	}

	// open the file if not opened yet
	if ( clc.download == FS_INVALID_HANDLE )
	{
		if ( !CL_ValidPakSignature( data, size ) )
		{
			Com_Printf( S_COLOR_YELLOW "Invalid pak signature for %s\n", clc.downloadName );
			CL_AddReliableCommand( "stopdl", qfalse );
			CL_NextDownload();
			return;
		}

		clc.download = FS_SV_FOpenFileWrite( clc.downloadTempName );

		if ( clc.download == FS_INVALID_HANDLE )
		{
			Com_Printf( "Could not create %s\n", clc.downloadTempName );
			CL_AddReliableCommand( "stopdl", qfalse );
			CL_NextDownload();
			return;
		}
	}

	if (size)
		FS_Write( data, size, clc.download );

	CL_AddReliableCommand( va("nextdl %d", clc.downloadBlock), qfalse );
	clc.downloadBlock++;

	clc.downloadCount += size;

	// So UI gets access to it
	Cvar_SetIntegerValue( "cl_downloadCount", clc.downloadCount );

	if ( size == 0 ) { // A zero length block means EOF
		if ( clc.download != FS_INVALID_HANDLE ) {
			FS_FCloseFile( clc.download );
			clc.download = FS_INVALID_HANDLE;

			// rename the file
			FS_SV_Rename( clc.downloadTempName, clc.downloadName );
		}

		// send intentions now
		// We need this because without it, we would hold the last nextdl and then start
		// loading right away.  If we take a while to load, the server is happily trying
		// to send us that last block over and over.
		// Write it twice to help make sure we acknowledge the download
		CL_WritePacket( 1 );

		// get another file if needed
		CL_NextDownload();
	}
}


/*
=====================
CL_ParseCommandString

Command strings are just saved off until cgame asks for them
when it transitions a snapshot
=====================
*/
static void CL_ParseCommandString( msg_t *msg ) {
	const char *s;
	int		seq;
	int		index;

	seq = MSG_ReadLong( msg );
	s = MSG_ReadString( msg );

	if ( cl_shownet->integer >= 3 )
		Com_Printf( " %3i(%3i) %s\n", seq, clc.serverCommandSequence, s );

	// see if we have already executed stored it off
	if ( clc.serverCommandSequence - seq >= 0 ) {
		return;
	}
	clc.serverCommandSequence = seq;

	index = seq & CL_SERVER_COMMAND_MASK;
	Q_strncpyz( clc.serverCommands[ index ], s, sizeof( clc.serverCommands[ index ] ) );
	clc.serverCommandsIgnore[ index ] = qfalse;

#ifdef USE_CURL
	if ( !clc.cURLUsed )
#endif
	// -EC- : we may stuck on downloading because of non-working cgvm
	// or in "awaiting snapshot..." state so handle "disconnect" here
	if ( ( cls.state == CA_CONNECTED && !cgvm && clc.download != FS_INVALID_HANDLE ) || ( cls.state == CA_PRIMED && cgvm ) ) {
		const char *text;
		Cmd_TokenizeString( s );
		if ( !Q_stricmp( Cmd_Argv(0), "disconnect" ) ) {
			text = ( Cmd_Argc() > 1 ) ? va( "Server disconnected: %s", Cmd_Argv( 1 ) ) : "Server disconnected.";
			Cvar_Set( "com_errorMessage", text );
			Com_Printf( "%s\n", text );
			if ( !CL_Disconnect( qtrue ) ) { // restart client if not done already
				CL_FlushMemory();
			}
			return;
		}
	}

	clc.eventMask |= EM_COMMAND;
}


/*
=====================
CL_ParseServerMessage
=====================
*/
clParseResult_t CL_ParseServerMessage( msg_t *msg, qboolean backend ) {

	if ( cl_shownet->integer == 1 ) {
		Com_Printf( "%i ",msg->cursize );
	} else if ( cl_shownet->integer >= 2 ) {
		Com_Printf( "------------------\n" );
	}

	clc.eventMask = 0;
	MSG_Bitstream( msg );

	// get the reliable sequence acknowledge number
	clc.reliableAcknowledge = MSG_ReadLong( msg );

	if ( clc.reliableSequence - clc.reliableAcknowledge > MAX_RELIABLE_COMMANDS ) {
		if ( !clc.demoplaying ) {
			Com_Printf( S_COLOR_YELLOW "WARNING: dropping %i commands from server\n", clc.reliableSequence - clc.reliableAcknowledge );
		}
		clc.reliableAcknowledge = clc.reliableSequence;
	} else if ( clc.reliableSequence - clc.reliableAcknowledge < 0 ) {
		if ( clc.demoplaying ) {
			clc.reliableSequence = clc.reliableAcknowledge;
		} else {
			Com_Error( ERR_DROP, "%s: incorrect reliable sequence acknowledge number", __func__ );
		}
	}

	return CL_ParseServerCommands( msg, backend );
}

// A message can mix reliable commands, snapshots and main-thread work.
// Resume at the original bit position; never process the netchan or ACK twice.
clParseResult_t CL_ParseServerCommands( msg_t *msg, qboolean backend ) {
	while ( 1 ) {
		int cmd, bit = msg->bit, readcount = msg->readcount;
		if ( msg->readcount > msg->cursize ) {
			Com_Error( ERR_DROP,"%s: read past end of server message", __func__ );
			break;
		}

		cmd = MSG_ReadByte( msg );

		if ( cmd == svc_EOF ) {
			SHOWNET( msg, "END OF MESSAGE" );
			break;
		}

		if ( backend && cmd != svc_nop && cmd != svc_serverCommand && cmd != svc_snapshot ) {
			msg->bit = bit;
			msg->readcount = readcount;
			return CL_PARSE_MAIN;
		}

		if ( cl_shownet->integer >= 2 ) {
			if ( (unsigned) cmd >= ARRAY_LEN( svc_strings ) ) {
				Com_Printf( "%3i:BAD CMD %i\n", msg->readcount-1, cmd );
			} else {
				SHOWNET( msg, svc_strings[cmd] );
			}
		}

		// other commands
		switch ( cmd ) {
		default:
			Com_Error( ERR_DROP,"%s: Illegible server message", __func__ );
			break;
		case svc_nop:
			break;
		case svc_serverCommand:
			CL_ParseCommandString( msg );
			break;
		case svc_gamestate:
			CL_ParseGamestate( msg );
			break;
		case svc_snapshot:
			if ( !CL_ParseSnapshot( msg, backend ) )
				return CL_PARSE_STALE;
			break;
		case svc_download:
			if ( clc.demofile != FS_INVALID_HANDLE )
				return CL_PARSE_DONE;
			CL_ParseDownload( msg );
			break;
		case svc_voipSpeex: // ioq3 extension
			clc.dm68compat = qfalse;
#ifdef USE_VOIP
			CL_ParseVoip( msg, qtrue );
			break;
#else
			return CL_PARSE_DONE;
#endif
		case svc_voipOpus: // ioq3 extension
			clc.dm68compat = qfalse;
#ifdef USE_VOIP
			CL_ParseVoip( msg, !clc.voipEnabled );
			break;
#else
			return CL_PARSE_DONE;
#endif
		}
	}
	return CL_PARSE_DONE;
}
