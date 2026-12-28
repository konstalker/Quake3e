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

#include "../qcommon/q_shared.h"
#include "../qcommon/qcommon.h"
#include "win_local.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <direct.h>
#include <io.h>
#include <conio.h>
#include <intrin.h>

/*
================
Sys_Milliseconds
================
*/
int Sys_MillisecondsFraction( int *fractionUs )
{
	int64_t us = Sys_Microseconds();
	if ( fractionUs )
		*fractionUs = us % 1000;
	return (int)( us / 1000 );
}

int Sys_Milliseconds( void )
{
	return Sys_MillisecondsFraction( NULL );
}


#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

// A second SetWaitableTimer on a shared handle would replace the first wait.
#ifdef _MSC_VER
static __declspec(thread) HANDLE sleepTimer;
#else
static __thread HANDLE sleepTimer;
#endif

static HANDLE Sys_CreateSleepTimer( void )
{
	typedef HANDLE (WINAPI *createTimerEx_t)( LPSECURITY_ATTRIBUTES, LPCWSTR, DWORD, DWORD );
	HMODULE kernel = GetModuleHandle( T( "kernel32.dll" ) );
	createTimerEx_t createTimerEx = kernel ? (createTimerEx_t)GetProcAddress( kernel, "CreateWaitableTimerExW" ) : NULL;

	// The entry point predates support for the high-resolution flag.
	if ( createTimerEx ) {
		HANDLE timer = createTimerEx( NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_MODIFY_STATE | SYNCHRONIZE );
		if ( timer )
			return timer;
	}
	return CreateWaitableTimer( NULL, FALSE, NULL );
}

void Sys_CloseSleepTimer( void )
{
	if ( sleepTimer ) {
		CloseHandle( sleepTimer );
		sleepTimer = NULL;
	}
}

void Sys_SleepUs( int usec )
{
	LARGE_INTEGER due;
	DWORD msec;

	if ( usec <= 0 )
		return;

	msec = ( (DWORD)usec + 999 ) / 1000;
	if ( !sleepTimer )
		sleepTimer = Sys_CreateSleepTimer();

	due.QuadPart = -(LONGLONG)usec * 10; // relative, in 100 ns units
	if ( sleepTimer && SetWaitableTimer( sleepTimer, &due, 0, NULL, NULL, FALSE ) &&
		WaitForSingleObject( sleepTimer, msec + 1 ) != WAIT_FAILED )
		return;

	Sleep( msec );
}


/*
================
Sys_CreateMutex / Sys_CreateWake / Sys_CreateThread (Win32)
================
*/
struct sysMutex_s {
	CRITICAL_SECTION	cs;
};

struct sysWake_s {
	HANDLE	handle;
	HANDLE	timer;
};

struct sysThread_s {
	HANDLE	handle;
	sysThreadFunc_t	func;
	void	*data;
};

sysMutex_t *Sys_CreateMutex( void ) {
	sysMutex_t	*m;

	m = malloc( sizeof( *m ) );
	if ( !m ) {
		return NULL;
	}
	InitializeCriticalSection( &m->cs );
	return m;
}

void Sys_DestroyMutex( sysMutex_t *m ) {
	if ( m ) {
		DeleteCriticalSection( &m->cs );
		free( m );
	}
}

void Sys_LockMutex( sysMutex_t *m ) {
	EnterCriticalSection( &m->cs );
}

void Sys_UnlockMutex( sysMutex_t *m ) {
	LeaveCriticalSection( &m->cs );
}

sysWake_t *Sys_CreateWake( void ) {
	sysWake_t	*w;

	w = malloc( sizeof( *w ) );
	if ( !w ) {
		return NULL;
	}
	w->handle = CreateEvent( NULL, FALSE, FALSE, NULL );
	if ( !w->handle ) {
		free( w );
		return NULL;
	}
	// A single consumer can reuse this optional timer for the life of the wake.
	w->timer = Sys_CreateSleepTimer();
	return w;
}

void Sys_SignalWake( sysWake_t *w ) {
	SetEvent( w->handle );
}

static void Sys_WaitWithSentMessages( HANDLE handle ) {
	// Vulkan WSI (and some GL drivers) sends messages to the HWND owner.
	// Dispatch sent messages without running the normal input/command pump
	// inside a renderer startup or shutdown barrier.
	while ( MsgWaitForMultipleObjectsEx( 1, &handle, INFINITE, QS_SENDMESSAGE, MWMO_INPUTAVAILABLE ) == WAIT_OBJECT_0 + 1 ) {
		MSG msg;
		PeekMessage( &msg, NULL, 0, 0, PM_NOREMOVE | PM_QS_SENDMESSAGE );
	}
}

void Sys_WaitWake( sysWake_t *w ) {
	Sys_WaitWithSentMessages( w->handle );
}

static void Sys_CloseWakeTimer( sysWake_t *w ) {
	if ( w->timer ) {
		CloseHandle( w->timer );
		w->timer = NULL;
	}
}

qboolean Sys_WaitWakeUntil( sysWake_t *w, int64_t deadlineUs ) {
	for ( ;; ) {
		int64_t now = Sys_Microseconds();
		int64_t left;
		DWORD result;

		if ( deadlineUs <= now )
			return WaitForSingleObject( w->handle, 0 ) == WAIT_OBJECT_0 ? qtrue : qfalse;

		// Bound both the relative timer and the millisecond fallback without
		// turning a large finite deadline into an INFINITE timeout.
		left = MIN( deadlineUs - now, ((int64_t)INFINITE - 1) * 1000 );
		if ( w->timer ) {
			LARGE_INTEGER due;

			due.QuadPart = -left * 10; // relative, in 100 ns units
			if ( SetWaitableTimer( w->timer, &due, 0, NULL, NULL, FALSE ) ) {
				// If both are signaled, prefer the auto-reset wake event.
				HANDLE handles[2] = { w->handle, w->timer };
				result = WaitForMultipleObjects( 2, handles, FALSE, INFINITE );
				if ( result == WAIT_OBJECT_0 ) {
					if ( !CancelWaitableTimer( w->timer ) )
						Sys_CloseWakeTimer( w );
					return qtrue;
				}
				if ( result == WAIT_OBJECT_0 + 1 )
					continue; // Check the absolute deadline after the timer fires.
			}

			// If the timer fails, keep waiting on the event without recreating it.
			Sys_CloseWakeTimer( w );
			continue;
		}

		result = WaitForSingleObject( w->handle, (DWORD)((left + 999) / 1000) );
		if ( result != WAIT_TIMEOUT )
			return result == WAIT_OBJECT_0 ? qtrue : qfalse;
	}
}

void Sys_WaitWakeTimeout( sysWake_t *w, int usec ) {
	if ( usec > 0 )
		Sys_WaitWakeUntil( w, Sys_Microseconds() + usec );
}

void Sys_DestroyWake( sysWake_t *w ) {
	if ( w ) {
		Sys_CloseWakeTimer( w );
		CloseHandle( w->handle );
		free( w );
	}
}

static DWORD WINAPI Sys_ThreadMain( void *arg ) {
	sysThread_t *t = arg;
	int result = t->func( t->data );

	Sys_CloseSleepTimer();
	return (DWORD)result;
}

sysThread_t *Sys_CreateThread( const char *name, sysThreadFunc_t func, void *data ) {
	sysThread_t	*t;

	(void)name;
	t = malloc( sizeof( *t ) );
	if ( !t ) {
		return NULL;
	}
	t->func = func;
	t->data = data;
	t->handle = CreateThread( NULL, 0, Sys_ThreadMain, t, 0, NULL );
	if ( !t->handle ) {
		free( t );
		return NULL;
	}
	return t;
}

void Sys_WaitThread( sysThread_t *t ) {
	if ( t ) {
		Sys_WaitWithSentMessages( t->handle );
		CloseHandle( t->handle );
		free( t );
	}
}

void Sys_YieldCPU( void ) {
	SwitchToThread();
}

void Sys_SetThreadPriority( sysThread_t *t, int priority ) {
	if ( !t || !t->handle ) {
		return;
	}
	if ( priority >= 2 ) {
		SetThreadPriority( t->handle, THREAD_PRIORITY_HIGHEST );
	} else if ( priority == 1 ) {
		SetThreadPriority( t->handle, THREAD_PRIORITY_ABOVE_NORMAL );
	} else if ( priority < 0 ) {
		SetThreadPriority( t->handle, THREAD_PRIORITY_BELOW_NORMAL );
	} else {
		SetThreadPriority( t->handle, THREAD_PRIORITY_NORMAL );
	}
}


/*
================
Sys_RandomBytes
================
*/
qboolean Sys_RandomBytes( byte *string, int len )
{
	HCRYPTPROV  prov;

	if( !CryptAcquireContext( &prov, NULL, NULL,
		PROV_RSA_FULL, CRYPT_VERIFYCONTEXT ) )  {

		return qfalse;
	}

	if( !CryptGenRandom( prov, len, (BYTE *)string ) )  {
		CryptReleaseContext( prov, 0 );
		return qfalse;
	}
	CryptReleaseContext( prov, 0 );
	return qtrue;
}


#ifdef UNICODE
LPWSTR AtoW( const char *s ) 
{
	static WCHAR buffer[MAXPRINTMSG*2];
	MultiByteToWideChar( CP_ACP, 0, s, strlen( s ) + 1, (LPWSTR) buffer, ARRAYSIZE( buffer ) );
	return buffer;
}

const char *WtoA( const LPWSTR s ) 
{
	static char buffer[MAXPRINTMSG*2];
	WideCharToMultiByte( CP_ACP, 0, s, -1, buffer, ARRAYSIZE( buffer ), NULL, NULL );
	return buffer;
}
#endif


/*
================
Sys_DefaultHomePath
================
*/
const char *Sys_DefaultHomePath( void ) 
{
#ifdef USE_PROFILES
	TCHAR szPath[MAX_PATH];
	static char path[MAX_OSPATH];
	FARPROC qSHGetFolderPath;
	HMODULE shfolder = LoadLibrary("shfolder.dll");
	
	if(shfolder == NULL) {
		Com_Printf("Unable to load SHFolder.dll\n");
		return NULL;
	}

	qSHGetFolderPath = GetProcAddress(shfolder, "SHGetFolderPathA");
	if(qSHGetFolderPath == NULL)
	{
		Com_Printf("Unable to find SHGetFolderPath in SHFolder.dll\n");
		FreeLibrary(shfolder);
		return NULL;
	}

	if( !SUCCEEDED( qSHGetFolderPath( NULL, CSIDL_APPDATA,
		NULL, 0, szPath ) ) )
	{
		Com_Printf("Unable to detect CSIDL_APPDATA\n");
		FreeLibrary(shfolder);
		return NULL;
	}
	Q_strncpyz( path, szPath, sizeof(path) );
	Q_strcat( path, sizeof(path), "\\Quake3" );
	FreeLibrary(shfolder);
	if( !CreateDirectory( path, NULL ) )
	{
		if( GetLastError() != ERROR_ALREADY_EXISTS )
		{
			Com_Printf("Unable to create directory \"%s\"\n", path);
			return NULL;
		}
	}
	return path;
#else
    return NULL;
#endif
}


/*
================
Sys_SteamPath
================
*/
const char *Sys_SteamPath( void )
{
	static char steamPath[ MAX_OSPATH ];
	static qboolean checked = qfalse;

	if ( checked )
		return steamPath;

	checked = qtrue;

#if defined(STEAMPATH_NAME) || defined(STEAMPATH_APPID)
	{
		TCHAR regPath[ MAX_OSPATH ];
		HKEY steamRegKey;
		DWORD pathLen = 0, regType;
		qboolean finishPath = qfalse;

		regPath[0] = 0;

#ifdef STEAMPATH_APPID
		// Assuming Steam is a 32-bit app
		if ( !regPath[0] && RegOpenKeyEx( HKEY_LOCAL_MACHINE, AtoW( "SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\Steam App " STEAMPATH_APPID ), 0, KEY_QUERY_VALUE | KEY_WOW64_32KEY, &steamRegKey ) == ERROR_SUCCESS )
		{
			pathLen = sizeof( regPath );
			if ( RegQueryValueEx( steamRegKey, AtoW( "InstallLocation" ), NULL, &regType, (LPBYTE)regPath, &pathLen ) != ERROR_SUCCESS ||
				( regType != REG_SZ && regType != REG_EXPAND_SZ ) )
				regPath[0] = 0;

			RegCloseKey( steamRegKey );
		}

#ifdef STEAMPATH_NAME
		if ( !regPath[0] && RegOpenKeyEx( HKEY_CURRENT_USER, AtoW( "Software\\Valve\\Steam" ), 0, KEY_QUERY_VALUE, &steamRegKey ) == ERROR_SUCCESS )
		{
			pathLen = sizeof( regPath );
			if ( RegQueryValueEx( steamRegKey, AtoW( "SteamPath" ), NULL, &regType, (LPBYTE)regPath, &pathLen ) != ERROR_SUCCESS ||
				( regType != REG_SZ && regType != REG_EXPAND_SZ ) ) {
				pathLen = sizeof( regPath );
				if ( RegQueryValueEx( steamRegKey, AtoW( "InstallPath" ), NULL, &regType, (LPBYTE)regPath, &pathLen ) != ERROR_SUCCESS ||
					( regType != REG_SZ && regType != REG_EXPAND_SZ ) )
					regPath[0] = 0;
			}

			if ( regPath[0] )
				finishPath = qtrue;

			RegCloseKey( steamRegKey );
		}
#endif

		if ( regPath[0] )
		{
			DWORD charLen = pathLen / sizeof( TCHAR );
			if ( charLen >= ARRAY_LEN( regPath ) )
				charLen = ARRAY_LEN( regPath ) - 1;
			regPath[ charLen ] = 0;

#ifdef UNICODE
			Q_strncpyz( steamPath, WtoA( regPath ), sizeof( steamPath ) );
#else
			Q_strncpyz( steamPath, regPath, sizeof( steamPath ) );
#endif
			if ( finishPath )
				Q_strcat( steamPath, sizeof( steamPath ), "\\SteamApps\\common\\" STEAMPATH_NAME );
		}
#endif
	}
#endif

	return steamPath;
}


/*
================
Sys_GogPath
================
*/
const char *Sys_GogPath( void )
{
	static char gogPath[ MAX_OSPATH ];
	static qboolean checked = qfalse;
	static const char *const gogSubKeys[] = {
		"SOFTWARE\\GOG.com\\Games\\1441704920", // Quake III Arena
		"SOFTWARE\\GOG.com\\Games\\1441705056"  // Quake III: Team Arena
	};
	TCHAR regPath[ MAX_OSPATH ];
	HKEY gogRegKey;
	DWORD pathLen = 0, regType;
	int i;

	if ( checked )
		return gogPath;

	checked = qtrue;

	for ( i = 0; i < ARRAY_LEN( gogSubKeys ); i++ )
	{
		regPath[0] = 0;
		if ( RegOpenKeyEx( HKEY_LOCAL_MACHINE, AtoW( gogSubKeys[i] ), 0, KEY_QUERY_VALUE | KEY_WOW64_32KEY, &gogRegKey ) == ERROR_SUCCESS )
		{
			pathLen = sizeof( regPath );
			if ( RegQueryValueEx( gogRegKey, AtoW( "path" ), NULL, &regType, (LPBYTE)regPath, &pathLen ) != ERROR_SUCCESS ||
				( regType != REG_SZ && regType != REG_EXPAND_SZ ) )
			{
				pathLen = sizeof( regPath );
				if ( RegQueryValueEx( gogRegKey, AtoW( "PATH" ), NULL, &regType, (LPBYTE)regPath, &pathLen ) != ERROR_SUCCESS ||
					( regType != REG_SZ && regType != REG_EXPAND_SZ ) )
					regPath[0] = 0;
			}

			RegCloseKey( gogRegKey );

			if ( regPath[0] )
			{
				DWORD charLen = pathLen / sizeof( TCHAR );
				if ( charLen >= ARRAY_LEN( regPath ) )
					charLen = ARRAY_LEN( regPath ) - 1;
				regPath[ charLen ] = 0;

#ifdef UNICODE
				Q_strncpyz( gogPath, WtoA( regPath ), sizeof( gogPath ) );
#else
				Q_strncpyz( gogPath, regPath, sizeof( gogPath ) );
#endif
				break;
			}
		}
	}

	return gogPath;
}


/*
================
Sys_SetAffinityMask
================
*/
#ifdef USE_AFFINITY_MASK
static HANDLE hCurrentProcess = 0;

uint64_t Sys_GetAffinityMask( void )
{
	DWORD_PTR dwProcessAffinityMask;
	DWORD_PTR dwSystemAffinityMask;

	if ( hCurrentProcess == 0 )	{
		hCurrentProcess = GetCurrentProcess();
	}

	if ( GetProcessAffinityMask( hCurrentProcess, &dwProcessAffinityMask, &dwSystemAffinityMask ) )	{
		return (uint64_t)dwProcessAffinityMask;
	}

	return 0;
}


qboolean Sys_SetAffinityMask( const uint64_t mask )
{
	DWORD_PTR dwProcessAffinityMask = (DWORD_PTR)mask;

	if ( hCurrentProcess == 0 ) {
		hCurrentProcess = GetCurrentProcess();
	}

	if ( SetProcessAffinityMask( hCurrentProcess, dwProcessAffinityMask ) )	{
		//Sleep( 0 );
		return qtrue;
	}

	return qfalse;
}
#endif // USE_AFFINITY_MASK
