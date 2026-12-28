/* Linux: cc -std=gnu99 -O2 -fno-strict-aliasing -ffunction-sections -fdata-sections \
 * tools/local_snapshot_test.c code/qcommon/msg.c code/qcommon/huffman_static.c \
 * -Wl,--gc-sections -o build/local-snapshot-test && build/local-snapshot-test
 */
#include "../code/server/sv_snapshot.c"

server_t sv;
serverStatic_t svs;
clientConnection_t clc;
static cvar_t on = { .integer = 1, .value = 1.0f }, off, padding = { .integer = 2 };
cvar_t *com_sv_running = &on, *com_cl_running = &on, *com_dedicated = &off;
cvar_t *sv_packetdelay = &off, *sv_padPackets = &padding, *com_developer = &off, *com_timescale = &on;

static client_t client;
static sharedEntity_t entities[4];
static playerState_t ps;
static entityState_t ring[16], savedRing[16];
static qboolean held, worker, liveWorker;
static int unlocks, sent;
static enum { NONE, POISON, RESTART, RECYCLE, ACK, FRAGMENT } interleave;
static struct {
	int bit, size;
	byte data[MAX_MSGLEN_BUF];
} packets[2], expected[2];

void QDECL Com_Printf( const char *fmt, ... ) { (void)fmt; }
void QDECL Com_DPrintf( const char *fmt, ... ) { (void)fmt; }
void QDECL Com_Error( errorParm_t code, const char *fmt, ... ) { (void)code; (void)fmt; abort(); }
int Sys_Milliseconds( void ) { return 1000 + svs.time; }
qboolean Com_OnPhysicsThread( void ) { return worker; }
qboolean Com_PhysicsWorkerActive( void ) { return liveWorker; }
qboolean CL_GameTicks( void ) { return !clc.demoplaying; }
qboolean SV_ShutdownRequested( void ) { return qfalse; }
int SV_RateMsec( const client_t *cl ) { (void)cl; return 0; }

void Com_UnlockEngine( void ) {
	assert( held );
	++unlocks;
	// Model the main thread acquiring the lock while the encoder is suspended.
	switch ( interleave ) {
	case POISON:
		memcpy( savedRing, ring, sizeof( ring ) );
		memset( ring, 0xff, sizeof( ring ) );
		sv.svEntities[3].baseline.modelindex = 42;
		break;
	case RESTART: ++sv.restartedServerId; break;
	case RECYCLE: SV_InvalidateLocalSnapshot(); break;
	case ACK: ++client.reliableAcknowledge; break;
	case FRAGMENT: client.netchan.unsentFragments = qtrue; break;
	default: break;
	}
	held = qfalse;
}

void Com_LockEngine( void ) {
	assert( !held );
	held = qtrue;
	if ( interleave == POISON ) {
		memcpy( ring, savedRing, sizeof( ring ) );
		sv.svEntities[3].baseline.modelindex = 17;
	}
}

sharedEntity_t *SV_GentityNum( int num ) { assert( held ); return &entities[num]; }
playerState_t *SV_GameClientNum( int num ) { assert( held && num == 0 ); return &ps; }
int CM_PointLeafnum( const vec3_t p ) { (void)p; return 0; }
int CM_LeafArea( int leaf ) { return leaf; }
int CM_LeafCluster( int leaf ) { return leaf; }
byte *CM_ClusterPVS( int cluster ) { static byte pvs = 1; (void)cluster; return &pvs; }
qboolean CM_AreasConnected( int a, int b ) { return a == b; }
int CM_WriteAreaBits( byte *buffer, int area ) { (void)area; buffer[0] |= 1; return 1; }

void SV_Netchan_Transmit( client_t *cl, msg_t *msg ) {
	assert( held && cl == &client && sent < ARRAY_LEN( packets ) && !msg->overflowed );
	MSG_WriteByte( msg, svc_EOF );
	packets[sent].bit = msg->bit;
	packets[sent].size = msg->cursize;
	// The byte after an exactly aligned bitstream is not part of its payload.
	memcpy( packets[sent].data, msg->data, (msg->bit + 7) / 8 );
	++sent;
	++cl->netchan.outgoingSequence;
}

static void Reset( qboolean threaded ) {
	int i;
	memset( &sv, 0, sizeof( sv ) );
	memset( &svs, 0, sizeof( svs ) );
	memset( &client, 0, sizeof( client ) );
	memset( &clc, 0, sizeof( clc ) );
	memset( entities, 0, sizeof( entities ) );
	memset( &ps, 0, sizeof( ps ) );
	memset( packets, 0, sizeof( packets ) );
	held = qtrue;
	worker = liveWorker = threaded;
	interleave = NONE;
	unlocks = sent = 0;
	sv.state = SS_GAME;
	sv.serverId = sv.restartedServerId = 11;
	sv.maxclients = 1;
	sv.num_entities = ARRAY_LEN( entities );
	svs.clients = &client;
	svs.snapshotEntities = ring;
	svs.numSnapshotEntities = ARRAY_LEN( ring );
	SV_InitSnapshotStorage();
	client.state = CS_ACTIVE;
	client.gamestateAck = GSA_ACKED;
	client.gentity = &entities[0];
	client.netchan.sock = NS_SERVER;
	client.netchan.remoteAddress.type = clc.netchan.remoteAddress.type = NA_LOOPBACK;
	client.netchan.outgoingSequence = 1;
	client.rateDelayed = qtrue;
	client.reliableSequence = 1;
	strcpy( client.reliableCommands[1], "print test" );
	client.lastClientCommand = 7;
	for ( i = 1; i < ARRAY_LEN( entities ); i++ ) {
		entities[i].s.number = i;
		entities[i].s.modelindex = 2 + i;
		entities[i].r.svFlags = SVF_BROADCAST;
	}
	entities[1].r.linked = entities[2].r.linked = qtrue;
	sv.svEntities[3].baseline.modelindex = 17;
}

static void StageFrame( void ) {
	sv.time = svs.time += 25;
	SV_InvalidateLocalSnapshot();
	SV_IssueNewSnapshot();
	SV_SendClientMessages();
}

static void FlushFrame( void ) {
	SV_FlushLocalSnapshot();
	assert( held );
}

static void SetDelta( void ) {
	client.deltaActive = qtrue;
	client.messageAcknowledge = 1;
	ps.stats[0] = 17;
	entities[1].s.modelindex++;
	entities[2].r.linked = qfalse;
	entities[3].r.linked = qtrue;
}

static void CheckHeader( int index, int delta ) {
	msg_t msg;
	MSG_Init( &msg, packets[index].data, MAX_MSGLEN );
	msg.cursize = packets[index].size;
	assert( MSG_ReadLong( &msg ) == 7 );
	assert( MSG_ReadByte( &msg ) == svc_serverCommand && MSG_ReadLong( &msg ) == 1 );
	assert( !strcmp( MSG_ReadString( &msg ), "print test" ) );
	assert( MSG_ReadByte( &msg ) == svc_snapshot && MSG_ReadLong( &msg ) == (index + 1) * 25 );
	assert( MSG_ReadByte( &msg ) == delta );
}

int main( void ) {
	int i;
	Reset( qfalse );
	StageFrame();
	FlushFrame();
	SetDelta();
	StageFrame();
	FlushFrame();
	assert( sent == 2 && unlocks == 0 );
	CheckHeader( 0, 0 );
	CheckHeader( 1, 1 );
	memcpy( expected, packets, sizeof( expected ) );

	Reset( qtrue );
	StageFrame();
	assert( sent == 0 && !client.frames[1].num_entities );
	FlushFrame();
	SetDelta();
	StageFrame();
	interleave = POISON; // immutable entity states and baseline, even if the original storage changes
	FlushFrame();
	assert( sent == 2 && unlocks == 2 && !memcmp( packets, expected, sizeof( expected ) ) );
	assert( client.deltaStart == 1 && client.lastSnapshotTime == svs.time );
	assert( client.frames[2].ents[1] == &ring[3] );

	for ( i = RESTART; i <= FRAGMENT; i++ ) {
		Reset( qtrue );
		StageFrame();
		FlushFrame();
		SetDelta();
		StageFrame();
		interleave = i;
		FlushFrame();
		FlushFrame(); // a rejected job cannot be retried accidentally
		assert( sent == 1 && unlocks == 2 && client.netchan.outgoingSequence == 2 );
		assert( client.lastSnapshotTime == 25 && client.deltaStart == 0 );
		assert( !client.frames[2].num_entities && !client.frames[2].messageSent );
	}

	Reset( qtrue );
	liveWorker = qfalse; // journal/fallback
	StageFrame();
	assert( sent == 1 && unlocks == 0 );
	liveWorker = qtrue;
	clc.demorecording = qtrue;
	StageFrame();
	FlushFrame();
	assert( sent == 2 && unlocks == 0 );
	puts( "local snapshot: full/delta parity, immutable inputs, stale jobs and synchronous fallback OK" );
	return 0;
}
