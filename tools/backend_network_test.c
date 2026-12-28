/* Linux, after the default `make` (SDL2, dynamic renderer), with CL_ClearState calling CL_ResetSnapshotHistory:
 * find build/release-linux-x86_64/client -name '*.o' ! -name common.o ! -name cl_cgame.o ! -name net_ip.o > build/test-objects.txt
 * cc -O2 -fno-strict-aliasing -DUSE_CURL -DUSE_CURL_DLOPEN -DUSE_RENDERER_DLOPEN -DUSE_VULKAN_API -DUSE_OPENGL_API tools/backend_network_test.c tools/backend_worker_test.c @build/test-objects.txt -Wl,--wrap=main,--wrap=VM_Call,--wrap=Con_DrawConsole,--wrap=MSG_ReadEntitynum -lSDL2 -ldl -lm -pthread -o build/backend-network && build/backend-network
 */
#include "../code/qcommon/net_ip.c"
#include "../code/client/cl_cgame.c"
#include <assert.h>
#include <poll.h>
#include <stdatomic.h>

#define DRAW_PACKET PACKET_BACKUP
#define LAST_DRAW_PACKET (DRAW_PACKET + PACKET_BACKUP + 4)
#define RECONNECT_PACKET (LAST_DRAW_PACKET + 3)

enum { DECODE_ARMED = 1, DECODE_BLOCKED, DECODE_RESUME, ENGINE_HELD, ENGINE_RESUME };
static atomic_int gate;
static void WaitForGate( int state ) {
	int64_t deadline = Sys_Microseconds() + 1000000;
	while ( atomic_load( &gate ) != state ) {
		assert( Sys_Microseconds() < deadline );
		Sys_SleepUs( 100 );
	}
}

// Stop inside a delta. A draw waiting on the decoder's lock cannot reach
// the code that releases the gate.
int __real_MSG_ReadEntitynum( msg_t *msg );
int __wrap_MSG_ReadEntitynum( msg_t *msg ) {
	if ( atomic_load( &gate ) == DECODE_ARMED ) {
		atomic_store( &gate, DECODE_BLOCKED );
		WaitForGate( DECODE_RESUME );
	}
	return __real_MSG_ReadEntitynum( msg );
}

static int HoldEngine( void *unused ) {
	Com_LockEngine();
	atomic_store( &gate, ENGINE_HELD );
	WaitForGate( ENGINE_RESUME );
	Com_UnlockEngine();
	return 0;
}

void Test_InitCommon( void );
void Test_GamePacing( int displayFPS, int expectedTickFPS, qboolean backendNetwork );
void Test_StartWorker( void );
void Test_StopOnBadDelta( void );
static struct sockaddr_in client;
static int server;
static cvar_t off;

static int LocalSocket( struct sockaddr_in *address ) {
	int fd = socket( AF_INET, SOCK_DGRAM, 0 );
	socklen_t len = sizeof( *address );
	assert( fd >= 0 );
	address->sin_family = AF_INET;
	address->sin_addr.s_addr = htonl( INADDR_LOOPBACK );
	assert( !bind( fd, (struct sockaddr *)address, len ) );
	assert( !getsockname( fd, (struct sockaddr *)address, &len ) );
	return fd;
}

// Drive the real scheduler input with a deterministic clock. No wall-clock
// sleeps: the first six movement windows are overdue, then only RX is late.
static void TestCommandCadence( void ) {
	byte data[MAX_MSGLEN_BUF];
	usercmd_t prev = {0}, cmd;
	msg_t msg;
	int t, i, lastSend = 48, longestGap = 0, lastFrame = 0;
	cl.snap.valid = qtrue;
	cl.snap.serverTime = 5000;
	cl.snap.receivedTime = 1000;
	CL_ObserveSnapshotTime( &cl.snapshotClock, 1000, 5000, 0 );
	CL_SendCmdAt( 1000 );
	CL_SendCmdAt( 1048 );
	assert( cl.cmdNumber == 6 && clc.netchan.outgoingSequence == 2 );
	MSG_Init( &msg, data, MAX_MSGLEN );
	msg.cursize = recv( server, data, MAX_MSGLEN, MSG_DONTWAIT );
	assert( msg.cursize > 10 );
	msg.readcount = 10;
	msg.bit = 80;
	for ( i = 0; i < 3; i++ )
		assert( MSG_ReadLong( &msg ) == 0 );
	assert( MSG_ReadByte( &msg ) == clc_move && MSG_ReadByte( &msg ) == 6 );
	for ( i = 1; i <= 6; i++ ) {
		MSG_ReadDeltaUsercmdKey( &msg, 0, &prev, &cmd );
		assert( cmd.serverTime == 5000 + 8 * i );
		prev = cmd;
	}
	assert( MSG_ReadByte( &msg ) == clc_EOF );
	for ( t = 50; t <= 2400; t += 2 ) {
		if ( t % 40 == 0 && (t <= 400 || t > 1200) ) {
			cl.snap.messageNum++;
			cl.snap.receivedTime = 1000 + t;
			cl.snap.serverTime = 5000 + t - (t > 1200 ? 800 : 0);
			CL_ObserveSnapshotTime( &cl.snapshotClock, cl.snap.receivedTime, cl.snap.serverTime, 0 );
			cl.newSnapshots = qtrue;
		}
		CL_SendCmdAt( 1000 + t );
		if ( recv( server, data, MAX_MSGLEN, MSG_DONTWAIT ) > 0 ) {
			longestGap = MAX( longestGap, t - lastSend );
			lastSend = t;
		}
		if ( t % 8 == 0 ) {
			com_frameTime = 1000 + t;
			CL_SetCGameTime();
			assert( !lastFrame || abs( cl.serverTime - lastFrame - 8 ) <= 1 );
			lastFrame = cl.serverTime;
		}
	}
	printf( "800 ms latency step: %d commands, longest TX gap %d ms\n", cl.cmdNumber, longestGap );
	assert( longestGap == 8 && cl.cmdNumber == 300 && cl.cmdTiming.lastStamp == 7400 );
	assert( clc.netchan.outgoingSequence == 296 );
	CL_ClearState();
}

static void WriteSnapshot( msg_t *msg, int sequence, int delta, int firstModel, int count, qboolean badDelta ) {
	playerState_t ps = {0};
	entityState_t baseline = {0}, ent = {0};
	MSG_WriteLong( msg, 5000 + 25 * sequence );
	MSG_WriteByte( msg, delta );
	MSG_WriteByte( msg, 0 );
	MSG_WriteByte( msg, 1 ); // areamask length
	MSG_WriteByte( msg, sequence & 255 );
	ps.stats[0] = sequence;
	if ( badDelta )
		MSG_WriteByte( msg, 255 ); // invalid playerState field count
	else
		MSG_WriteDeltaPlayerstate( msg, NULL, &ps );
	for ( ent.number = delta ? 2 : 1; ent.number <= count; ent.number++ ) {
		ent.modelindex = ent.number == 1 ? firstModel : sequence;
		MSG_WriteDeltaEntity( msg, &baseline, &ent, qtrue );
	}
	MSG_WriteBits( msg, MAX_GENTITIES - 1, GENTITYNUM_BITS );
}

static void ParseOnMain( int sequence, int delta, int firstModel, int count ) {
	byte data[MAX_MSGLEN_BUF] = {0};
	msg_t msg;
	MSG_Init( &msg, data, MAX_MSGLEN );
	MSG_WriteLong( &msg, 0 ); // reliable ACK
	MSG_WriteByte( &msg, svc_snapshot );
	WriteSnapshot( &msg, sequence, delta, firstModel, count, qfalse );
	MSG_WriteByte( &msg, svc_EOF );
	assert( !msg.overflowed );
	MSG_BeginReading( &msg );
	clc.serverMessageSequence = sequence;
	assert( CL_ParseServerMessage( &msg, qfalse ) == CL_PARSE_DONE );
}

static void TestDemoHistory( void ) {
	int count = MAX_ENTITIES_IN_SNAPSHOT + 1;
	const clSnapshotPayload_t *payload;
	snapshot_t snap;
	Com_LockEngine();
	clc.demoplaying = qtrue;
	ParseOnMain( 1, 0, 42, count );
	ParseOnMain( 2, 1, 0, 2 ); // unchanged tail above the cgame ABI limit
	payload = CL_GetSnapshotPayload( 2, qfalse );
	assert( payload && payload->snap.numEntities == count );
	assert( payload->entities[count - 1].number == count && payload->entities[count - 1].modelindex == 1 );
	assert( CL_GetSnapshot( 2, &snap ) && snap.numEntities == MAX_ENTITIES_IN_SNAPSHOT );
	assert( cl.parseEntities[cl.snap.parseEntitiesNum & (MAX_PARSE_ENTITIES - 1)].modelindex == 42 );
	CL_PinSnapshotHistory();
	assert( CL_GetSnapshotPayload( 1, qtrue ) );
	SCR_AbortScreen();
	assert( !CL_GetSnapshotPayload( 1, qtrue ) );
	CL_ClearState();
	clc.demoplaying = qfalse;
	clc.serverMessageSequence = 0;
	Com_UnlockEngine();
}

static void SendMessage( int sequence, int opcode, qboolean badDelta ) {
	byte data[MAX_MSGLEN_BUF] = {0};
	msg_t msg;
	MSG_InitOOB( &msg, data, MAX_MSGLEN );
	MSG_WriteLong( &msg, sequence );
	MSG_WriteLong( &msg, 0 ); // zero challenge
	MSG_Bitstream( &msg );
	MSG_WriteLong( &msg, 0 );
	MSG_WriteByte( &msg, svc_serverCommand );
	MSG_WriteLong( &msg, sequence );
	MSG_WriteString( &msg, "print test" );
	MSG_WriteByte( &msg, opcode );
	if ( opcode == svc_snapshot ) {
		int delta = (sequence > 1 && sequence <= LAST_DRAW_PACKET) ||
			sequence == RECONNECT_PACKET || sequence == RECONNECT_PACKET + 1;
		if ( sequence == DRAW_PACKET + 1 )
			delta = PACKET_BACKUP; // use the oldest base, whose slot this will replace
		WriteSnapshot( &msg, sequence, delta, 42, 2, badDelta );
	}
	MSG_WriteByte( &msg, svc_EOF );
	assert( !msg.overflowed );
	assert( sendto( server, data, msg.cursize, 0, (struct sockaddr *)&client, sizeof( client ) ) == msg.cursize );
}

static void Send( int sequence, int opcode ) {
	SendMessage( sequence, opcode, qfalse );
}

static void AwaitAck( int sequence ) {
	int64_t deadline = Sys_Microseconds() + 500000;
	for ( ;; ) {
		byte data[MAX_MSGLEN_BUF];
		struct pollfd fd = { server, POLLIN, 0 };
		msg_t msg;
		int ack;
		assert( Sys_Microseconds() < deadline && poll( &fd, 1, 500 ) == 1 );
		MSG_Init( &msg, data, MAX_MSGLEN );
		msg.cursize = recv( server, data, MAX_MSGLEN, 0 );
		assert( msg.cursize > 10 );
		msg.readcount = 10; // sequence, qport, checksum
		msg.bit = 80;
		MSG_ReadLong( &msg );
		ack = MSG_ReadLong( &msg );
		assert( ack <= sequence );
		if ( ack == sequence ) {
			assert( MSG_ReadLong( &msg ) == sequence );
			return;
		}
	}
}

static int drawEyes;

// A non-null native entry point makes VMA use the actual pointer in the trap.
static intptr_t QDECL NativeCgame( int call, int arg0, int arg1, int arg2 ) { abort(); }

static qboolean SnapshotTrap( int number, snapshot_t *snap ) {
	intptr_t args[] = { CG_GETSNAPSHOT, number, (intptr_t)snap };
	return CL_DispatchCgameCall( args );
}

// Stand in for a slow mod. The draw cannot return until the server sees the
// new ACKs and replaces the entire live history. Both eyes still see the
// same window (including older snapshots), without acquiring the engine lock.
intptr_t QDECL __wrap_VM_Call( vm_t *vm, int nargs, int call, ... ) {
	static int head;
	int i, number, time;
	sysThread_t *lockOwner = NULL;
	snapshot_t snap;
	usercmd_t cmd;
	if ( vm == uivm )
		return 0;
	assert( call == CG_DRAW_ACTIVE_FRAME && cl.draw.active );
	if ( ++drawEyes == 1 ) {
		head = CL_GetCurrentCmdNumber();
		CL_GetCurrentSnapshotNumber( &number, &time );
		assert( number == DRAW_PACKET && atomic_load( &gate ) == DECODE_BLOCKED );
		SCR_UpdateScreen(); // nested update may not unpin the outer view
		assert( CL_GetUserCmd( head, &cmd ) );
		atomic_store( &gate, DECODE_RESUME );
		AwaitAck( DRAW_PACKET + 1 );
		for ( i = DRAW_PACKET + 2; i <= LAST_DRAW_PACKET; i++ ) {
			Send( i, svc_snapshot );
			AwaitAck( i );
		}
	} else {
		// No CG_GETSNAPSHOT(n) on the second eye may need the engine lock.
		lockOwner = Sys_CreateThread( "snapshot lock test", HoldEngine, NULL );
		assert( lockOwner );
		WaitForGate( ENGINE_HELD );
	}
	CL_GetCurrentSnapshotNumber( &number, &time );
	assert( number == DRAW_PACKET && time == 5000 + 25 * DRAW_PACKET && CL_GetCurrentCmdNumber() == head );
	assert( !SnapshotTrap( number - PACKET_BACKUP, &snap ) );
	for ( i = number - PACKET_BACKUP + 1; i <= number; i++ ) {
		assert( SnapshotTrap( i, &snap ) && snap.ps.stats[0] == i );
		assert( snap.serverCommandSequence == i && snap.serverTime == 5000 + 25 * i && snap.areamask[0] == i );
		assert( snap.numEntities == 2 && snap.entities[0].modelindex == 42 && snap.entities[1].modelindex == i );
	}
	if ( lockOwner ) {
		atomic_store( &gate, ENGINE_RESUME );
		Sys_WaitThread( lockOwner );
	}
	return 0;
}

void __wrap_Con_DrawConsole( void ) {}
static void Begin( stereoFrame_t eye ) {}
static void End( int *front, int *back ) {}

int __wrap_main( void ) {
	struct sockaddr_in source = {0};
	netadr_t remote = {0};
	static vm_t ui, game;
	static cvar_t delay;
	snapshot_t snap;
	int i, nonblocking = 1;
	Test_InitCommon();
	CL_InitInput();
	SCR_Init();
	ip_socket = LocalSocket( &client );
	assert( !ioctl( ip_socket, FIONBIO, &nonblocking ) );
	server = LocalSocket( &source );
	networkingEnabled = 1;
	net_dropsim = cl_shownet = cl_lanForcePackets = cl_interpolation = &off;
	cl_timeNudge = cl_autoNudge = cl_showTimeDelta = &off;
	remote.type = NA_IP;
	remote.port = source.sin_port;
	memcpy( remote.ipv._4, &source.sin_addr, 4 );
	Netchan_Setup( NS_CLIENT, &clc.netchan, &remote, 1234, 0, qfalse );
	cls.state = CA_ACTIVE;
	cls.framecount = 1;
	cls.glconfig.stereoEnabled = qtrue;
	uivm = &ui;
	cgvm = &game;
	game.entryPoint = NativeCgame;
	re.BeginFrame = Begin;
	re.EndFrame = End;
	assert( !CL_RunNetworkEvents( qfalse ) && !CL_ReceivePacket() );
	assert( CL_RunNetworkEvents( qtrue ) );
	Test_GamePacing( 60, CL_CmdFPS(), qtrue );
	Test_GamePacing( 125, CL_CmdFPS(), qfalse );
	clc.demoplaying = qtrue;
	Test_GamePacing( 125, 125, qtrue );
	clc.demoplaying = qfalse;
	puts( "PASS: live game pacing is independent of 60/125 FPS display caps; demo pacing preserved" );
	TestCommandCadence();
	TestDemoHistory();
	Netchan_Setup( NS_CLIENT, &clc.netchan, &remote, 1234, 0, qfalse );
	Test_StartWorker();
	for ( i = 1; i <= DRAW_PACKET; i++ ) {
		Send( i, svc_snapshot );
		AwaitAck( i );
	}
	atomic_store( &gate, DECODE_ARMED );
	Send( DRAW_PACKET + 1, svc_snapshot );
	WaitForGate( DECODE_BLOCKED );
	SCR_UpdateScreen();
	Com_LockEngine();
	assert( drawEyes == 2 && !cl.draw.active && !CL_GetSnapshotPayload( DRAW_PACKET, qtrue ) );
	assert( cl.snap.messageNum == LAST_DRAW_PACKET && cl.snapshotClock.valid );
	assert( !CL_GetSnapshot( DRAW_PACKET, &snap ) && CL_GetSnapshot( LAST_DRAW_PACKET, &snap ) );
	assert( snap.numEntities == 2 && snap.ps.stats[0] == LAST_DRAW_PACKET );
	assert( snap.entities[0].modelindex == 42 && snap.entities[1].modelindex == LAST_DRAW_PACKET );
	assert( cl.cmdNumber > cl.draw.cmdNumber );
	// The worker must stop before an opcode with main-thread side effects.
	// A later snapshot may only be acknowledged after resuming this message.
	clc.dm68compat = qtrue;
	Send( LAST_DRAW_PACKET + 1, svc_voipOpus );
	Send( LAST_DRAW_PACKET + 2, svc_snapshot );
	assert( CL_ReceivePacket() && !CL_ReceivePacket() );
	assert( clc.dm68compat && clc.pendingPackets == 1 && clc.serverMessageSequence == LAST_DRAW_PACKET );
	assert( CL_RunNetworkEvents( qtrue ) );
	assert( !clc.dm68compat && !clc.pendingPackets && clc.serverMessageSequence == LAST_DRAW_PACKET + 1 );
	Com_UnlockEngine();
	AwaitAck( LAST_DRAW_PACKET + 2 );

	// Replace the connection midway through a delta. Reuse its sequence
	// and make the worker's other freshness checks pass after the reset;
	// only the history generation can distinguish the old reservation.
	atomic_store( &gate, DECODE_ARMED );
	Send( RECONNECT_PACKET, svc_snapshot );
	WaitForGate( DECODE_BLOCKED );
	Com_LockEngine();
	assert( !CL_GetSnapshot( LAST_DRAW_PACKET + 1, &snap ) ); // control packet, no snapshot
	CL_ClearState();
	memset( &clc, 0, sizeof( clc ) );
	Netchan_Setup( NS_CLIENT, &clc.netchan, &remote, 1234, 0, qfalse );
	for ( i = RECONNECT_PACKET - PACKET_BACKUP + 1; i <= RECONNECT_PACKET; i++ )
		ParseOnMain( i, 0, 77, 2 );
	assert( CL_RunNetworkEvents( qtrue ) );
	cl.workerBaselinesValid = qtrue;
	delay.integer = 1;
	cl_packetdelay = &delay;
	Com_UnlockEngine();
	atomic_store( &gate, DECODE_RESUME );
	Send( RECONNECT_PACKET + 1, svc_snapshot );
	AwaitAck( RECONNECT_PACKET + 1 );
	SendMessage( RECONNECT_PACKET + 2, svc_snapshot, qtrue );
	Test_StopOnBadDelta();
	assert( cls.state == CA_ACTIVE && cgvm == &game );
	assert( cl.snap.messageNum == RECONNECT_PACKET + 1 && cl.parseEntitiesNum == 2 * (PACKET_BACKUP + 1) );
	for ( i = RECONNECT_PACKET - PACKET_BACKUP + 2; i <= RECONNECT_PACKET + 1; i++ ) {
		assert( CL_GetSnapshot( i, &snap ) && snap.ps.stats[0] == i );
		assert( snap.entities[0].modelindex == 77 && snap.entities[1].modelindex == i );
	}
	close( ip_socket );
	close( server );
	puts( "PASS: stereo snapshot pins across wrap, demo history, UDP and reliable ACKs, control barrier, reconnect, worker error and fallback" );
	return 0;
}
