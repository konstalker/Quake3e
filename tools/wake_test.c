// Linux: cc -std=gnu11 -O2 -DDEDICATED -ffunction-sections -fdata-sections -pthread tools/wake_test.c code/unix/unix_shared.c code/qcommon/common.c -Wl,--gc-sections -o /tmp/wake-test
// Linux realtime fallback: add -DWAKE_TEST_REALTIME -Wl,--wrap=pthread_condattr_setclock
// MinGW: x86_64-w64-mingw32-gcc -std=gnu11 -O2 -DDEDICATED -flto -ffunction-sections -fdata-sections tools/wake_test.c code/win32/win_shared.c code/qcommon/common.c -Wl,--gc-sections -o /tmp/wake-test.exe
#undef NDEBUG
#include "../code/qcommon/q_shared.h"
#include "../code/qcommon/qcommon.h"

void Sys_WaitWakeTimeout( sysWake_t *w, int usec );

#ifdef WAKE_TEST_REALTIME
#include <errno.h>
#include <pthread.h>

int __wrap_pthread_condattr_setclock( pthread_condattr_t *attr, clockid_t clock ) {
	(void)attr;
	(void)clock;
	return ENOTSUP;
}
#endif

enum { LONG_WAIT_US = 5000000 };

typedef struct {
	sysWake_t *wake, *ready;
	int64_t elapsed;
} waitArgs_t;

static void ExpectTimeout( sysWake_t *wake, int usec ) {
	int64_t start = Sys_Microseconds();
	Sys_WaitWakeTimeout( wake, usec );
	assert( Sys_Microseconds() - start >= usec );
}

static int WaitForSignal( void *opaque ) {
	waitArgs_t *args = opaque;
	int64_t start = Sys_Microseconds();

	Sys_SignalWake( args->ready );
	Sys_WaitWakeTimeout( args->wake, LONG_WAIT_US );
	args->elapsed = Sys_Microseconds() - start;
	return 0;
}

static void TestInterrupt( sysWake_t *wake ) {
	waitArgs_t args = { wake, Sys_CreateWake(), 0 };
	sysThread_t *thread;

	assert( args.ready );
	thread = Sys_CreateThread( "wake test", WaitForSignal, &args );
	assert( thread );
	Sys_WaitWake( args.ready );
	ExpectTimeout( args.ready, 30000 ); // Give the worker time to enter its wait.
	Sys_SignalWake( wake );
	Sys_WaitThread( thread );
	assert( args.elapsed < LONG_WAIT_US / 2 );
	ExpectTimeout( wake, 10000 ); // The interrupt was consumed, not left pending.
	Sys_DestroyWake( args.ready );
}

int main( void ) {
	sysWake_t *wake = Sys_CreateWake();
	int64_t start;

	assert( wake );
	ExpectTimeout( wake, 700 ); // Also initializes the engine clock before threading.
	Sys_SignalWake( wake );
	Sys_SignalWake( wake );
	start = Sys_Microseconds();
	Sys_WaitWakeTimeout( wake, LONG_WAIT_US );
	assert( Sys_Microseconds() - start < LONG_WAIT_US / 2 );
	ExpectTimeout( wake, 10000 ); // Two signals before waiting coalesced into one.
	Sys_SignalWake( wake );
	Sys_WaitWake( wake );
	ExpectTimeout( wake, 10000 ); // Timed and untimed waits share the same signal.
	TestInterrupt( wake );
	Sys_DestroyWake( wake );
	puts( "wake timeout: OK" );
	return 0;
}
