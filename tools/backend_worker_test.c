// Worker side of backend_network_test.c. Use the actual scheduler and engine
// mutex without loading a renderer, game files, or a server VM.
#include "../code/qcommon/common.c"
#include <assert.h>

void Test_InitCommon( void ) {
	static cvar_t off, on;
	on.integer = on.value = 1;
	com_engineMutex = Sys_CreateMutex();
	assert( com_engineMutex );
	com_cl_running = com_timescale = &on;
	com_sv_running = com_dedicated = com_developer = com_frameStats = com_speeds = &off;
	cl_packetdelay = sv_packetdelay = sv_paused = cl_paused = &off;
	Sys_Milliseconds();
	Com_InitSmallZoneMemory();
	Cvar_Init();
	Cbuf_Init();
	Com_InitZoneMemory();
	Cmd_Init();
	Netchan_Init( 1234 );
}

void Test_GamePacing( int displayFPS, int expectedTickFPS, qboolean backendNetwork ) {
	// Keep waits within one 500 Hz tick; this fixture has no SDL event pump.
	static cvar_t cap, off, yield = { .integer = 2 };
	cap.integer = displayFPS;
	com_maxfps = &cap;
	com_fpsSync = com_maxfpsUnfocused = &off;
	com_yieldCPU = &yield;
	gw_active = qtrue;
	com_pacer.rate = 0;
	Com_PaceFrame( qfalse, backendNetwork );
	assert( Com_FrameRateMilliHz() == displayFPS * 1000 );
	assert( com_pacer.rate == expectedTickFPS * 1000 );
}

void Test_PaceRemote( void ) {
	com_frameTime = Com_PaceFrame( qfalse, qtrue );
}

void Test_StartWorker( void ) {
	static cvar_t stats = { .integer = 1 };
	com_frameStats = &stats;
	com_physicsThread = Sys_CreateThread( "physics", Com_PhysicsThread, NULL );
	assert( com_physicsThread );
}

// An invalid delta must leave the live VM intact until main handles the drop.
void Test_StopOnBadDelta( void ) {
	int64_t deadline = Sys_Microseconds() + 1000000;
	for ( ;; ) {
		Com_LockEngine();
		if ( workerError.pending )
			break;
		Com_UnlockEngine();
		assert( Sys_Microseconds() < deadline );
		Sys_SleepUs( 100 );
	}
	assert( workerError.code == ERR_DROP && strstr( workerError.message, "invalid playerState field count" ) );
	assert( simStats.sends > 1 && !simStats.sendErrors && simStats.txGap.peak > 0 );
	assert( simStats.rxGap.count > 1 && simStats.rxGap.peak > 0 && simStats.missing == 1 );
	com_shuttingDown = qtrue;
	Com_UnlockEngine();
	Sys_WaitThread( com_physicsThread );
	Sys_DestroyMutex( com_engineMutex );
}
