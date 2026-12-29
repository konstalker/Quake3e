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

#include "server.h"
#ifndef DEDICATED
#include "../client/client.h"

static uint64_t sv_localSnapshotEpoch;

void SV_InvalidateLocalSnapshot( void ) {
	++sv_localSnapshotEpoch;
}
#endif


/*
=============================================================================

Delta encode a client frame onto the network channel

A normal server packet will look like:

4	sequence number (high bit set if an oversize fragment)
<optional reliable commands>
1	svc_snapshot
4	last client reliable command
4	serverTime
1	lastframe for delta compression
1	snapFlags
1	areaBytes
<areabytes>
<playerstate>
<packetentities>

=============================================================================
*/

/*
=============
SV_EmitPacketEntities

Writes a delta update of an entityState_t list to the message.
=============
*/
static void SV_EmitPacketEntities( const clientSnapshot_t *from, const clientSnapshot_t *to,
		const entityState_t *baselines, msg_t *msg ) {
	const entityState_t	*oldent, *newent;
	int		oldindex, newindex;
	int		oldnum, newnum;
	int		from_num_entities;

	// generate the delta update
	if ( !from ) {
		from_num_entities = 0;
	} else {
		from_num_entities = from->num_entities;
	}

	newent = NULL;
	oldent = NULL;
	newindex = 0;
	oldindex = 0;
	while ( newindex < to->num_entities || oldindex < from_num_entities ) {
		if ( newindex >= to->num_entities ) {
			newnum = MAX_GENTITIES+1;
		} else {
			newent = to->ents[ newindex ];
			newnum = newent->number;
		}

		if ( oldindex >= from_num_entities ) {
			oldnum = MAX_GENTITIES+1;
		} else {
			oldent = from->ents[ oldindex ];
			oldnum = oldent->number;
		}

		if ( newnum == oldnum ) {
			// delta update from old position
			// because the force parm is qfalse, this will not result
			// in any bytes being emitted if the entity has not changed at all
			MSG_WriteDeltaEntity (msg, oldent, newent, qfalse );
			oldindex++;
			newindex++;
			continue;
		}

		if ( newnum < oldnum ) {
			// this is a new entity, send it from the baseline
			const entityState_t *baseline = baselines ? &baselines[newindex] : &sv.svEntities[newnum].baseline;
			MSG_WriteDeltaEntity( msg, baseline, newent, qtrue );
			newindex++;
			continue;
		}

		if ( newnum > oldnum ) {
			// the old entity isn't present in the new message
			MSG_WriteDeltaEntity (msg, oldent, NULL, qtrue );
			oldindex++;
			continue;
		}
	}

	MSG_WriteBits( msg, (MAX_GENTITIES-1), GENTITYNUM_BITS );	// end of packetentities
}


/*
==================
SV_SelectSnapshotDelta
==================
*/
static const clientSnapshot_t *SV_SelectSnapshotDelta( const client_t *client, int *lastframe ) {
	const clientSnapshot_t *oldframe;

	*lastframe = 0;
	if ( client->state != CS_ACTIVE || !client->deltaActive || client->deltaStart - client->messageAcknowledge > 0 ) {
		return NULL;
	}
	if ( client->netchan.outgoingSequence - client->messageAcknowledge >= (PACKET_BACKUP - 3) ) {
		if ( com_developer->integer ) {
			Com_Printf( S_COLOR_DEVEL "%s: Delta request from out of date packet.\n", client->name );
		}
		return NULL;
	}

	oldframe = &client->frames[ client->messageAcknowledge & PACKET_MASK ];
	if ( oldframe->frameNum - svs.lastValidFrame < 0 ) {
		Com_DPrintf( "%s: Delta request from out of date frame.\n", client->name );
		return NULL;
	}
	*lastframe = client->netchan.outgoingSequence - client->messageAcknowledge;
	return oldframe;
}


static void SV_WriteSnapshotHeader( const client_t *client, const clientSnapshot_t *frame, int lastframe, msg_t *msg ) {
	int snapFlags;

	MSG_WriteByte( msg, svc_snapshot );

	// NOTE, MRE: now sent at the start of every message from server to client
	// let the client know which reliable clientCommands we have received
	//MSG_WriteLong( msg, client->lastClientCommand );

	// send over the current server time so the client can drift
	// its view of time to try to match
	if ( client->oldServerTime ) {
		// The server has not yet got an acknowledgement of the
		// new gamestate from this client, so continue to send it
		// a time as if the server has not restarted. Note from
		// the client's perspective this time is strictly speaking
		// incorrect, but since it'll be busy loading a map at
		// the time it doesn't really matter.
		MSG_WriteLong( msg, sv.time + client->oldServerTime );
	} else {
		MSG_WriteLong( msg, sv.time );
	}

	// what we are delta'ing from
	MSG_WriteByte( msg, lastframe );

	snapFlags = svs.snapFlagServerBit;
	if ( client->rateDelayed ) {
		snapFlags |= SNAPFLAG_RATE_DELAYED;
	}
	if ( client->state != CS_ACTIVE ) {
		snapFlags |= SNAPFLAG_NOT_ACTIVE;
	}

	MSG_WriteByte (msg, snapFlags);

	// send over the areabits
	MSG_WriteByte (msg, frame->areabytes);
	MSG_WriteData (msg, frame->areabits, frame->areabytes);
}


static void SV_WriteSnapshotDelta( const clientSnapshot_t *oldframe, const clientSnapshot_t *frame,
		const entityState_t *baselines, int padPackets, msg_t *msg ) {
	int i;

	MSG_WriteDeltaPlayerstate( msg, oldframe ? &oldframe->ps : NULL, &frame->ps );
	SV_EmitPacketEntities( oldframe, frame, baselines, msg );

	for ( i = 0; i < padPackets; i++ ) {
		MSG_WriteByte( msg, svc_nop );
	}
}


static void SV_WriteSnapshotToClient( client_t *client, const clientSnapshot_t *frame, msg_t *msg ) {
	int lastframe;
	const clientSnapshot_t *oldframe = SV_SelectSnapshotDelta( client, &lastframe );

	if ( oldframe ) {
		client->deltaStart = client->messageAcknowledge;
	}
	SV_WriteSnapshotHeader( client, frame, lastframe, msg );

	// don't send any changes to zombies
	if ( client->state <= CS_ZOMBIE ) {
		// playerstate
		MSG_WriteByte( msg, 0 ); // # of changes
		MSG_WriteBits( msg, 0, 1 ); // no array changes
		// packet entities
		MSG_WriteBits( msg, (MAX_GENTITIES-1), GENTITYNUM_BITS );
		return;
	}

	SV_WriteSnapshotDelta( oldframe, frame, NULL, sv_padPackets->integer, msg );
}


/*
==================
SV_UpdateServerCommandsToClient

(re)send all server commands the client hasn't acknowledged yet
==================
*/
void SV_UpdateServerCommandsToClient( client_t *client, msg_t *msg ) {
	int i, n;

	// write any unacknowledged serverCommands
	n = client->reliableSequence - client->reliableAcknowledge;

	for ( i = 0; i < n; i++ ) {
		const int index = client->reliableAcknowledge + 1 + i;
		MSG_WriteByte( msg, svc_serverCommand );
		MSG_WriteLong( msg, index );
		MSG_WriteString( msg, client->reliableCommands[ index & (MAX_RELIABLE_COMMANDS-1) ] );
	}
}

/*
=============================================================================

Build a client snapshot structure

=============================================================================
*/


typedef int entityNum_t;
typedef struct {
	int		numSnapshotEntities;
	entityNum_t	snapshotEntities[ MAX_SNAPSHOT_ENTITIES ];
	qboolean unordered;
} snapshotEntityNumbers_t;


/*
=============
SV_SortEntityNumbers

Insertion sort is about 10 times faster than quicksort for our task
=============
*/
static void SV_SortEntityNumbers( entityNum_t *num, const int size ) {
	entityNum_t tmp;
	int i, d;
	for ( i = 1 ; i < size; i++ ) {
		d = i;
		while ( d > 0 && num[d] < num[d-1] ) {
			tmp = num[d];
			num[d] = num[d-1];
			num[d-1] = tmp;
			d--;
		}
	}
#ifdef _DEBUG
	// consistency check for delta encoding
	for ( i = 1 ; i < size; i++ ) {
		if ( num[i-1] >= num[i] ) {
			Com_Error( ERR_DROP, "%s: invalid entity number %i", __func__, num[ i ] );
		}
	}
#endif
}


/*
===============
SV_AddIndexToSnapshot
===============
*/
static void SV_AddIndexToSnapshot( svEntity_t *svEnt, int index, snapshotEntityNumbers_t *eNums ) {

	svEnt->snapshotCounter = sv.snapshotCounter;

	// if we are full, silently discard entities
	if ( eNums->numSnapshotEntities >= MAX_SNAPSHOT_ENTITIES ) {
		return;
	}

	eNums->snapshotEntities[ eNums->numSnapshotEntities ] = index;
	eNums->numSnapshotEntities++;
}


/*
===============
SV_AddEntitiesVisibleFromPoint
===============
*/
static void SV_AddEntitiesVisibleFromPoint( const vec3_t origin, clientSnapshot_t *frame,
									snapshotEntityNumbers_t *eNums, qboolean portal ) {
	int		e, i;
	sharedEntity_t *ent;
	svEntity_t	*svEnt;
	entityState_t  *es;
	int		l;
	int		clientarea, clientcluster;
	int		leafnum;
	byte	*clientpvs;
	byte	*bitvector;

	// during an error shutdown message we may need to transmit
	// the shutdown message after the server has shutdown, so
	// specifically check for it
	if ( sv.state == SS_DEAD ) {
		return;
	}

	leafnum = CM_PointLeafnum (origin);
	clientarea = CM_LeafArea (leafnum);
	clientcluster = CM_LeafCluster (leafnum);

	// calculate the visible areas
	frame->areabytes = CM_WriteAreaBits( frame->areabits, clientarea );

	clientpvs = CM_ClusterPVS (clientcluster);

	for ( e = 0 ; e < svs.currFrame->count; e++ ) {
		es = svs.currFrame->ents[ e ];
		ent = SV_GentityNum( es->number );

		// entities can be flagged to be sent to only one client
		if ( ent->r.svFlags & SVF_SINGLECLIENT ) {
			if ( ent->r.singleClient != frame->ps.clientNum ) {
				continue;
			}
		}
		// entities can be flagged to be sent to everyone but one client
		if ( ent->r.svFlags & SVF_NOTSINGLECLIENT ) {
			if ( ent->r.singleClient == frame->ps.clientNum ) {
				continue;
			}
		}
		// entities can be flagged to be sent to a given mask of clients
		if ( ent->r.svFlags & SVF_CLIENTMASK ) {
			if (frame->ps.clientNum >= 32)
				Com_Error( ERR_DROP, "SVF_CLIENTMASK: clientNum >= 32" );
			if (~ent->r.singleClient & (1 << frame->ps.clientNum))
				continue;
		}

		svEnt = &sv.svEntities[ es->number ];

		// don't double add an entity through portals
		if ( svEnt->snapshotCounter == sv.snapshotCounter ) {
			continue;
		}

		// broadcast entities are always sent
		if ( ent->r.svFlags & SVF_BROADCAST ) {
			SV_AddIndexToSnapshot( svEnt, e, eNums );
			continue;
		}

		// ignore if not touching a PV leaf
		// check area
		if ( !CM_AreasConnected( clientarea, svEnt->areanum ) ) {
			// doors can legally straddle two areas, so
			// we may need to check another one
			if ( !CM_AreasConnected( clientarea, svEnt->areanum2 ) ) {
				continue;		// blocked by a door
			}
		}

		bitvector = clientpvs;

		// check individual leafs
		if ( !svEnt->numClusters ) {
			continue;
		}
		l = 0;
		for ( i=0 ; i < svEnt->numClusters ; i++ ) {
			l = svEnt->clusternums[i];
			if ( bitvector[l >> 3] & (1 << (l&7) ) ) {
				break;
			}
		}

		// if we haven't found it to be visible,
		// check overflow clusters that couldn't be stored
		if ( i == svEnt->numClusters ) {
			if ( svEnt->lastCluster ) {
				for ( ; l <= svEnt->lastCluster ; l++ ) {
					if ( bitvector[l >> 3] & (1 << (l&7) ) ) {
						break;
					}
				}
				// Suggested solution "if ( l > svEnt->lastCluster )" brings PVS regression on middle double doors on q3tourney4, see issue #496:
				// Entities that overflow MAX_ENT_CLUSTERS were usually sent even when no cluster was visible, because l ends at lastCluster + 1.
				// Large doors relied on that to be heard from outside the PVS
				if ( l == svEnt->lastCluster ) {
					continue;	// not visible
				}
			} else {
				continue;
			}
		}

		// add it
		SV_AddIndexToSnapshot( svEnt, e, eNums );

		// if it's a portal entity, add everything visible from its camera position
		if ( ent->r.svFlags & SVF_PORTAL && !portal ) {
			if ( ent->s.generic1 ) {
				vec3_t dir;
				VectorSubtract(ent->s.origin, origin, dir);
				if ( VectorLengthSquared(dir) > (float) ent->s.generic1 * ent->s.generic1 ) {
					continue;
				}
			}
			eNums->unordered = qtrue;
			SV_AddEntitiesVisibleFromPoint( ent->s.origin2, frame, eNums, portal );
		}
	}

	ent = SV_GentityNum( frame->ps.clientNum );
	// extension: merge second PVS at ent->r.s.origin2
	if ( ent->r.svFlags & SVF_SELF_PORTAL2 && !portal ) {
		SV_AddEntitiesVisibleFromPoint( ent->r.s.origin2, frame, eNums, qtrue );
		eNums->unordered = qtrue;
	}
}


/*
===============
SV_InitSnapshotStorage
===============
*/
void SV_InitSnapshotStorage( void ) 
{
	// initialize snapshot storage
	Com_Memset( svs.snapFrames, 0, sizeof( svs.snapFrames ) );
	svs.freeStorageEntities = svs.numSnapshotEntities;
	svs.currentStoragePosition = 0;

	svs.snapshotFrame = 0;
	svs.currentSnapshotFrame = 0;
	svs.lastValidFrame = 0;

	svs.currFrame = NULL;
}


/*
===============
SV_IssueNewSnapshot

This should be called before any new client snaphot built
===============
*/
void SV_IssueNewSnapshot( void ) 
{
	svs.currFrame = NULL;
	
	// value that clients can use even for their empty frames
	// as it will not increment on new snapshot built
	svs.currentSnapshotFrame = svs.snapshotFrame;
}


/*
===============
SV_BuildCommonSnapshot

This always allocates new common snapshot frame
===============
*/
static void SV_BuildCommonSnapshot( void ) 
{
	sharedEntity_t	*list[ MAX_GENTITIES ];
	sharedEntity_t	*ent;
	
	snapshotFrame_t	*tmp;
	snapshotFrame_t	*sf;

	int count;
	int index;
	int	num;
	int i;

	count = 0;

	// gather all linked entities
	if ( sv.state != SS_DEAD ) {
		for ( num = 0 ; num < sv.num_entities ; num++ ) {
			ent = SV_GentityNum( num );

			// never send entities that aren't linked in
			if ( !ent->r.linked ) {
				continue;
			}
	
			if ( ent->s.number != num ) {
				Com_DPrintf( "FIXING ENT->S.NUMBER %i => %i\n", ent->s.number, num );
				ent->s.number = num;
			}

			// entities can be flagged to explicitly not be sent to the client
			if ( ent->r.svFlags & SVF_NOCLIENT ) {
				continue;
			}

			list[ count++ ] = ent;
			sv.svEntities[ num ].snapshotCounter = -1;
		}
	}

	sv.snapshotCounter = -1;

	sf = &svs.snapFrames[ svs.snapshotFrame % NUM_SNAPSHOT_FRAMES ];
	
	// track last valid frame
	if ( svs.snapshotFrame - svs.lastValidFrame > (NUM_SNAPSHOT_FRAMES-1) ) {
		svs.lastValidFrame = svs.snapshotFrame - (NUM_SNAPSHOT_FRAMES-1);
		// release storage
		svs.freeStorageEntities += sf->count;
		sf->count = 0;
	}

	// release more frames if needed
	while ( svs.freeStorageEntities < count && svs.lastValidFrame != svs.snapshotFrame ) {
		tmp = &svs.snapFrames[ svs.lastValidFrame % NUM_SNAPSHOT_FRAMES ];
		svs.lastValidFrame++;
		// release storage
		svs.freeStorageEntities += tmp->count;
		tmp->count = 0;
	}

	// should never happen but anyway
	if ( svs.freeStorageEntities < count ) {
		Com_Error( ERR_DROP, "Not enough snapshot storage: %i < %i", svs.freeStorageEntities, count );
	}

	// allocate storage
	sf->count = count;
	svs.freeStorageEntities -= count;

	sf->start = svs.currentStoragePosition; 
	svs.currentStoragePosition = ( svs.currentStoragePosition + count ) % svs.numSnapshotEntities;

	sf->frameNum = svs.snapshotFrame;
	svs.snapshotFrame++;

	svs.currFrame = sf; // clients can refer to this

	// setup start index
	index = sf->start;
	for ( i = 0 ; i < count ; i++, index = (index+1) % svs.numSnapshotEntities ) {
		//index %= svs.numSnapshotEntities;
		svs.snapshotEntities[ index ] = list[ i ]->s;
		sf->ents[ i ] = &svs.snapshotEntities[ index ];
	}
}


/*
=============
SV_BuildClientSnapshot

Decides which entities are going to be visible to the client, and
copies off the playerstate and areabits.

This properly handles multiple recursive portals, but the render
currently doesn't.

For viewing through other player's eyes, clent can be something other than client->gentity
=============
*/
static void SV_BuildClientSnapshot( const client_t *client, clientSnapshot_t *frame ) {
	vec3_t						org;
	snapshotEntityNumbers_t		entityNumbers;
	int							i, cl;
	svEntity_t					*svEnt;
	int							clientNum;
	playerState_t				*ps;

	cl = client - svs.clients;

	// clear everything in this snapshot
	Com_Memset( frame->areabits, 0, sizeof( frame->areabits ) );
	frame->areabytes = 0;

	// https://zerowing.idsoftware.com/bugzilla/show_bug.cgi?id=62
	frame->num_entities = 0;
	frame->frameNum = svs.currentSnapshotFrame;
	
	if ( client->state == CS_ZOMBIE )
		return;

	// grab the current playerState_t
	ps = SV_GameClientNum( cl );
	frame->ps = *ps;

	clientNum = frame->ps.clientNum;
	if ( clientNum < 0 || clientNum >= MAX_GENTITIES ) {
		Com_Error( ERR_DROP, "SV_SvEntityForGentity: bad gEnt" );
	}

	// we set client->gentity only after sending gamestate
	// so don't send any packetentities changes until CS_PRIMED
	// because new gamestate will invalidate them anyway
	if ( !client->gentity ) {
		return;
	}

	if ( svs.currFrame == NULL ) {
		// this will always success and setup current frame
		SV_BuildCommonSnapshot();
	}

	// bump the counter used to prevent double adding
	sv.snapshotCounter++;

	// empty entities before visibility check
	entityNumbers.numSnapshotEntities = 0;

	frame->frameNum = svs.currFrame->frameNum;

	// never send client's own entity, because it can
	// be regenerated from the playerstate
	svEnt = &sv.svEntities[ clientNum ];
	svEnt->snapshotCounter = sv.snapshotCounter;

	// find the client's viewpoint
	VectorCopy( ps->origin, org );
	org[2] += ps->viewheight;

	// add all the entities directly visible to the eye, which
	// may include portal entities that merge other viewpoints
	entityNumbers.unordered = qfalse;
	SV_AddEntitiesVisibleFromPoint( org, frame, &entityNumbers, qfalse );

	// if there were portals visible, there may be out of order entities
	// in the list which will need to be resorted for the delta compression
	// to work correctly.  This also catches the error condition
	// of an entity being included twice.
	if ( entityNumbers.unordered ) {
		SV_SortEntityNumbers( &entityNumbers.snapshotEntities[0], 
			entityNumbers.numSnapshotEntities );
	}

	// now that all viewpoint's areabits have been OR'd together, invert
	// all of them to make it a mask vector, which is what the renderer wants
	for ( i = 0; i < MAX_MAP_AREA_BYTES/sizeof(int); i++ ) {
		((int *)frame->areabits)[i] = ((int *)frame->areabits)[i] ^ -1;
	}

	frame->num_entities = entityNumbers.numSnapshotEntities;
	// get pointers from common snapshot
	for ( i = 0 ; i < entityNumbers.numSnapshotEntities ; i++ )	{
		frame->ents[ i ] = svs.currFrame->ents[ entityNumbers.snapshotEntities[ i ] ];
	}
}


/*
=======================
SV_SendMessageToClient

Called by SV_SendClientSnapshot and SV_SendClientGameState
=======================
*/
void SV_SendMessageToClient( msg_t *msg, client_t *client )
{
	// record information about the message
	client->frames[client->netchan.outgoingSequence & PACKET_MASK].messageSize = msg->cursize;
	client->frames[client->netchan.outgoingSequence & PACKET_MASK].messageSent = svs.msgTime;
	client->frames[client->netchan.outgoingSequence & PACKET_MASK].messageAcked = 0;

	// send the datagram
	SV_Netchan_Transmit( client, msg );
}


static void SV_BeginSnapshotMessage( client_t *client, msg_t *msg, byte *buffer ) {
	MSG_Init( msg, buffer, MAX_MSGLEN );
	msg->allowoverflow = qtrue;
	MSG_WriteLong( msg, client->lastClientCommand );
	SV_UpdateServerCommandsToClient( client, msg );
}


static void SV_TransmitSnapshotMessage( client_t *client, msg_t *msg ) {
	if ( msg->overflowed ) {
		Com_Printf( "WARNING: msg overflowed for %s\n", client->name );
		MSG_Clear( msg );
	}
	SV_SendMessageToClient( msg, client );
}


/*
=======================
SV_SendClientSnapshot

Also called by SV_FinalMessage
=======================
*/
void SV_SendClientSnapshot( client_t *client ) {
	byte msg_buf[ MAX_MSGLEN_BUF ];
	msg_t msg;
	clientSnapshot_t *frame = &client->frames[ client->netchan.outgoingSequence & PACKET_MASK ];

	SV_BuildClientSnapshot( client, frame );
	if ( client->netchan.remoteAddress.type == NA_BOT ) {
		return; // bots query the frame directly
	}

	SV_BeginSnapshotMessage( client, &msg, msg_buf );
	SV_WriteSnapshotToClient( client, frame, &msg );
	SV_TransmitSnapshotMessage( client, &msg );
}


#ifndef DEDICATED
typedef struct {
	qboolean pending, hasBase;
	uint64_t epoch;
	int slot, serverId, restartedServerId, serverTime, frameTime;
	int sequence, incomingSequence, lastConnectTime;
	int messageAck, reliableAck, reliableSequence, lastClientCommand;
	int deltaStart, lastSnapshotTime, padPackets;
	qboolean deltaActive, rateDelayed;
	clientSnapshot_t frame, base;
	int entityIndices[MAX_SNAPSHOT_ENTITIES];
	entityState_t entities[MAX_SNAPSHOT_ENTITIES];
	entityState_t baseEntities[MAX_SNAPSHOT_ENTITIES];
	entityState_t baselines[MAX_SNAPSHOT_ENTITIES]; // indexed by entity's position in frame
	msg_t msg;
	byte buffer[MAX_MSGLEN_BUF];
} localSnapshot_t;

// Only the physics worker touches the job. Other threads can retire it by
// changing the epoch, without touching storage the encoder is using.
static localSnapshot_t sv_localSnapshot;

static qboolean SV_LocalSnapshotEnabled( void ) {
	return Com_OnPhysicsThread() && Com_PhysicsWorkerActive() && com_sv_running->integer &&
		com_cl_running->integer && !com_dedicated->integer && !SV_ShutdownRequested() &&
		sv.state == SS_GAME && !sv.restarting && svs.snapshotEntities && svs.numSnapshotEntities > 0 &&
		sv_packetdelay->integer <= 0 && CL_GameTicks() && !clc.demorecording &&
		clc.netchan.remoteAddress.type == NA_LOOPBACK;
}

static qboolean SV_LocalSnapshotClientReady( const client_t *client ) {
	return client->state == CS_ACTIVE && client->gamestateAck == GSA_ACKED && client->gentity &&
		!client->oldServerTime && !client->downloading && !client->downloadName[0] &&
		client->netchan.remoteAddress.type == NA_LOOPBACK && client->netchan.sock == NS_SERVER &&
		client->netchan.qport == (clc.netchan.qport & 0xffff) &&
		!client->netchan.unsentFragments && !client->netchan_start_queue &&
		client->messageAcknowledge >= 0 && client->messageAcknowledge < client->netchan.outgoingSequence;
}

static qboolean SV_FreezeSnapshotEntities( const clientSnapshot_t *from, clientSnapshot_t *to,
		entityState_t *entities, int *indices ) {
	int i, last = -1;

	if ( from->num_entities < 0 || from->num_entities > MAX_SNAPSHOT_ENTITIES ) {
		return qfalse;
	}
	to->num_entities = from->num_entities;
	for ( i = 0; i < from->num_entities; i++ ) {
		const entityState_t *ent = from->ents[i];
		// Validate the merge inputs before they can reach MSG outside the lock.
		if ( !ent || ent->number <= last || ent->number >= MAX_GENTITIES ) {
			return qfalse;
		}
		last = ent->number;
		if ( indices ) {
			indices[i] = ent - svs.snapshotEntities; // from the common frame just built
		}
		entities[i] = *ent;
		to->ents[i] = &entities[i];
	}
	return qtrue;
}

static qboolean SV_StageLocalSnapshot( client_t *client ) {
	localSnapshot_t *job = &sv_localSnapshot;
	const clientSnapshot_t *base;
	int i, oldindex, lastframe;

	if ( client->netchan.remoteAddress.type != NA_LOOPBACK || !SV_LocalSnapshotEnabled() ||
		!SV_LocalSnapshotClientReady( client ) || (job->pending && job->epoch == sv_localSnapshotEpoch) ) {
		return qfalse;
	}
	// Do not defer across another producer into the same NS_CLIENT loopback ring.
	for ( i = 0; i < sv.maxclients; i++ ) {
		const client_t *other = &svs.clients[i];
		if ( other != client && other->state != CS_FREE && other->netchan.remoteAddress.type == NA_LOOPBACK ) {
			return qfalse;
		}
	}

	job->pending = qfalse;
	SV_BuildClientSnapshot( client, &job->frame );
	base = SV_SelectSnapshotDelta( client, &lastframe );
	job->hasBase = base != NULL;
	job->base.num_entities = 0;
	if ( base ) {
		job->base.frameNum = base->frameNum;
		job->base.ps = base->ps;
		if ( !SV_FreezeSnapshotEntities( base, &job->base, job->baseEntities, NULL ) ) {
			return qfalse;
		}
	}
	if ( !SV_FreezeSnapshotEntities( &job->frame, &job->frame, job->entities, job->entityIndices ) ) {
		return qfalse;
	}

	// Only entities missing from the delta base will consult a baseline.
	for ( i = 0, oldindex = 0; i < job->frame.num_entities; i++ ) {
		int number = job->entities[i].number;
		while ( oldindex < job->base.num_entities && job->baseEntities[oldindex].number < number ) {
			oldindex++;
		}
		if ( oldindex == job->base.num_entities || job->baseEntities[oldindex].number != number ) {
			job->baselines[i] = sv.svEntities[number].baseline;
		}
	}

	// Freeze the header and reliable command strings directly into the private bitstream.
	SV_BeginSnapshotMessage( client, &job->msg, job->buffer );
	SV_WriteSnapshotHeader( client, &job->frame, lastframe, &job->msg );
	job->epoch = sv_localSnapshotEpoch;
	job->slot = client - svs.clients;
	job->serverId = sv.serverId;
	job->restartedServerId = sv.restartedServerId;
	job->serverTime = sv.time;
	job->frameTime = svs.time;
	job->sequence = client->netchan.outgoingSequence;
	job->incomingSequence = client->netchan.incomingSequence;
	job->lastConnectTime = client->lastConnectTime;
	job->messageAck = client->messageAcknowledge;
	job->reliableAck = client->reliableAcknowledge;
	job->reliableSequence = client->reliableSequence;
	job->lastClientCommand = client->lastClientCommand;
	job->deltaStart = client->deltaStart;
	job->deltaActive = client->deltaActive;
	job->lastSnapshotTime = client->lastSnapshotTime;
	job->rateDelayed = client->rateDelayed;
	job->padPackets = sv_padPackets->integer;
	job->pending = qtrue;
	return qtrue;
}

static client_t *SV_RevalidateLocalSnapshot( const localSnapshot_t *job ) {
	client_t *client;

	if ( job->epoch != sv_localSnapshotEpoch || !SV_LocalSnapshotEnabled() ||
		job->serverId != sv.serverId || job->restartedServerId != sv.restartedServerId ||
		job->serverTime != sv.time || job->frameTime != svs.time ||
		!svs.clients || job->slot < 0 || job->slot >= sv.maxclients || !svs.currFrame ||
		svs.currFrame->frameNum != job->frame.frameNum ) {
		return NULL;
	}
	client = &svs.clients[job->slot];
	if ( !SV_LocalSnapshotClientReady( client ) || client->lastConnectTime != job->lastConnectTime ||
		client->netchan.outgoingSequence != job->sequence || client->netchan.incomingSequence != job->incomingSequence ||
		client->messageAcknowledge != job->messageAck || client->reliableAcknowledge != job->reliableAck ||
		client->reliableSequence != job->reliableSequence || client->lastClientCommand != job->lastClientCommand ||
		client->deltaStart != job->deltaStart || client->deltaActive != job->deltaActive ||
		client->lastSnapshotTime != job->lastSnapshotTime || client->rateDelayed != job->rateDelayed ) {
		return NULL;
	}
	if ( job->hasBase && (job->base.frameNum < svs.lastValidFrame ||
		client->frames[job->messageAck & PACKET_MASK].frameNum != job->base.frameNum) ) {
		return NULL;
	}
	return client;
}

void SV_FlushLocalSnapshot( void ) {
	localSnapshot_t *job = &sv_localSnapshot;
	client_t *client;
	clientSnapshot_t *frame;
	int i;

	if ( !Com_OnPhysicsThread() || !job->pending ) {
		return;
	}
	job->pending = qfalse;
	if ( !SV_RevalidateLocalSnapshot( job ) ) {
		return;
	}

	// The caller owns the outermost acquisition. No live frame, client,
	// baseline or cvar is read while the lock is released.
	Com_UnlockEngine();
	SV_WriteSnapshotDelta( job->hasBase ? &job->base : NULL, &job->frame, job->baselines, job->padPackets, &job->msg );
	Com_LockEngine();

	client = SV_RevalidateLocalSnapshot( job );
	if ( !client ) {
		return;
	}

	frame = &client->frames[job->sequence & PACKET_MASK];
	frame->frameNum = job->frame.frameNum;
	frame->ps = job->frame.ps;
	frame->areabytes = job->frame.areabytes;
	Com_Memcpy( frame->areabits, job->frame.areabits, sizeof( frame->areabits ) );
	frame->num_entities = job->frame.num_entities;
	for ( i = 0; i < frame->num_entities; i++ ) {
		frame->ents[i] = &svs.snapshotEntities[job->entityIndices[i]];
	}
	if ( job->hasBase ) {
		client->deltaStart = job->messageAck;
	}
	SV_TransmitSnapshotMessage( client, &job->msg );
	client->lastSnapshotTime = svs.time;
	client->rateDelayed = qfalse;
}
#endif // !DEDICATED


/*
=======================
SV_SendClientMessages
=======================
*/
void SV_SendClientMessages( void )
{
	int		i;
	client_t	*c;

	svs.msgTime = Sys_Milliseconds();

	// send a message to each connected client
	for ( i = 0; i < sv.maxclients; i++ )
	{
		c = &svs.clients[ i ];

		if ( c->state == CS_FREE )
			continue;		// not connected

		//if ( *c->downloadName )
		//	continue;		// Client is downloading, don't send snapshots

		if ( c->state == CS_CONNECTED )
			continue;		// Client is downloading, don't send snapshots

		//if ( !c->gamestateAcked )
		//	continue;		// waiting usercmd/downloading

		// 1. Local clients get snapshots every server frame
		// 2. Remote clients get snapshots depending from rate and requested number of updates

		if ( svs.time - c->lastSnapshotTime < c->snapshotMsec * com_timescale->value )
			continue;		// It's not time yet

		if ( c->netchan.unsentFragments || c->netchan_start_queue )
		{
			c->rateDelayed = qtrue;
			continue;		// Drop this snapshot if the packet queue is still full or delta compression will break
		}

		if ( SV_RateMsec( c ) > 0 )
		{
			// Not enough time since last packet passed through the line
			c->rateDelayed = qtrue;
			continue;
		}

#ifndef DEDICATED
		if ( SV_StageLocalSnapshot( c ) ) {
			continue; // send and account for this one after SV_Frame returns
		}
#endif
		// generate and send a new message
		SV_SendClientSnapshot( c );
		c->lastSnapshotTime = svs.time;
		c->rateDelayed = qfalse;
	}
}
