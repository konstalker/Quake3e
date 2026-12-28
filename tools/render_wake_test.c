// Linux: cc -std=gnu11 -O2 -DDEDICATED -ffunction-sections -fdata-sections -pthread tools/render_wake_test.c code/unix/unix_shared.c code/qcommon/common.c -Wl,--gc-sections -o /tmp/render-wake-test
// MinGW: x86_64-w64-mingw32-gcc -std=gnu11 -O2 -DDEDICATED -flto -ffunction-sections -fdata-sections tools/render_wake_test.c code/win32/win_shared.c code/qcommon/common.c -Wl,--gc-sections -o /tmp/render-wake-test.exe
#undef NDEBUG
#include "../code/qcommon/q_shared.h"
#include "../code/qcommon/qcommon.h"
#ifdef _WIN32
#include "../code/win32/win_local.h"
#endif

// Allow the standalone test to build before the new declaration is integrated.
qboolean Sys_WaitWakeUntil( sysWake_t *w, int64_t deadlineUs );

typedef struct {
	sysWake_t *wake, *ready;
} signalArgs_t;

static int SignalAfterReady( void *opaque ) {
	signalArgs_t *args = opaque;

	Sys_WaitWake( args->ready );
	Sys_SleepUs( 30000 );
	Sys_SignalWake( args->wake );
	return 0;
}

static void TestInterrupt( sysWake_t *wake ) {
	signalArgs_t args = { wake, Sys_CreateWake() };
	sysThread_t *thread;
	int64_t start;

	assert( args.ready );
	thread = Sys_CreateThread( "wake test", SignalAfterReady, &args );
	assert( thread );
	start = Sys_Microseconds();
	Sys_SignalWake( args.ready );
	assert( Sys_WaitWakeUntil( wake, LLONG_MAX ) );
	assert( Sys_Microseconds() - start < 3000000 );
	Sys_WaitThread( thread );
	assert( !Sys_WaitWakeUntil( wake, LLONG_MIN ) );
	Sys_DestroyWake( args.ready );
}

static void TestTimeout( sysWake_t *wake, int delayUs ) {
	int64_t deadlineUs = Sys_Microseconds() + delayUs;

	assert( !Sys_WaitWakeUntil( wake, deadlineUs ) );
	assert( Sys_Microseconds() >= deadlineUs );
}

#ifdef _WIN32
typedef struct {
	HWND window;
	sysWake_t *wake;
} messageArgs_t;

static LRESULT CALLBACK TestWindowProc( HWND window, UINT msg, WPARAM wParam, LPARAM lParam ) {
	if ( msg == WM_APP )
		return 7;
	return DefWindowProc( window, msg, wParam, lParam );
}

static int SendAndSignal( void *opaque ) {
	messageArgs_t *args = opaque;

	assert( SendMessage( args->window, WM_APP, 0, 0 ) == 7 );
	Sys_SignalWake( args->wake );
	return 0;
}

static void TestSentMessages( sysWake_t *wake ) {
	WNDCLASS windowClass = { 0 };
	messageArgs_t args;
	sysThread_t *thread;

	windowClass.lpfnWndProc = TestWindowProc;
	windowClass.hInstance = GetModuleHandle( NULL );
	windowClass.lpszClassName = TEXT( "Quake3eWakeTest" );
	assert( RegisterClass( &windowClass ) );
	args.window = CreateWindow( windowClass.lpszClassName, TEXT( "" ), 0, 0, 0, 0, 0,
		HWND_MESSAGE, NULL, windowClass.hInstance, NULL );
	assert( args.window );
	args.wake = wake;
	thread = Sys_CreateThread( "sent message test", SendAndSignal, &args );
	assert( thread );
	Sys_WaitWake( wake ); // The worker cannot signal until SendMessage returns.
	Sys_WaitThread( thread );
	DestroyWindow( args.window );
	UnregisterClass( windowClass.lpszClassName, windowClass.hInstance );
}
#endif

int main( void ) {
	sysWake_t *wake = Sys_CreateWake();

	assert( wake );
	Sys_Microseconds(); // Initialize the Windows clock before starting threads.
	assert( !Sys_WaitWakeUntil( wake, LLONG_MIN ) );
	Sys_SignalWake( wake );
	Sys_SignalWake( wake );
	assert( Sys_WaitWakeUntil( wake, LLONG_MIN ) );
	assert( !Sys_WaitWakeUntil( wake, LLONG_MIN ) );
	Sys_SignalWake( wake );
	Sys_WaitWake( wake );
	assert( !Sys_WaitWakeUntil( wake, LLONG_MIN ) );
	TestTimeout( wake, 700 );
	TestInterrupt( wake );
	TestTimeout( wake, 10000 );
#ifdef _WIN32
	TestSentMessages( wake );
	Sys_CloseSleepTimer();
#endif
	Sys_DestroyWake( wake );
	puts( "render wake: OK" );
	return 0;
}
