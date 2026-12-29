/* Run from an empty scratch directory on Windows or under Wine:
 * x86_64-w64-mingw32-gcc -O2 tools/win_startup_test.c -o build/startup.exe
 * wine ../startup.exe ../release-mingw64-x86_64/quake3e-vulkan.x64.exe
 * Test the actual linked client: MinGW LTO can change how TLS arrays are
 * addressed. Dedicated mode reaches the command loop without game assets.
 */
#include <windows.h>
#include <stdio.h>
#include <string.h>

static BOOL CALLBACK CheckConsole( HWND window, LPARAM param ) {
	char text[8192];
	DWORD pid;
	GetWindowThreadProcessId( window, &pid );
	if ( pid != (DWORD)param )
		return TRUE;
	if ( GetParent( window ) ) {
		DWORD_PTR length;
		if ( SendMessageTimeoutA( window, WM_GETTEXT, sizeof( text ), (LPARAM)text,
			SMTO_ABORTIFHUNG, 100, &length ) && length && strstr( text, "ERROR:" ) ) {
			fprintf( stderr, "%s\n", text );
			return FALSE;
		}
	} else {
		EnumChildWindows( window, CheckConsole, param );
	}
	return TRUE;
}

int main( int argc, char **argv ) {
	STARTUPINFOA startup = { sizeof( startup ) };
	PROCESS_INFORMATION child;
	DWORD exitCode, length;
	char line[1024], path[MAX_PATH];
	FILE *file;
	if ( argc != 2 )
		return 2;
	length = GetFullPathNameA( argv[1], sizeof( path ), path, NULL );
	if ( !length || length >= sizeof( path ) )
		return 2;
	CreateDirectoryA( "startup_check", NULL );
	file = fopen( "startup_check/default.cfg", "w" );
	if ( !file )
		return 2;
	fputs( "// Startup test\n", file );
	fclose( file );
	remove( "startup_check/qconsole.log" );
	snprintf( line, sizeof( line ), "\"%s\" +set dedicated 1 +set net_enabled 0 +set logfile 2 "
		"+set fs_basepath . +set fs_homepath . +set fs_basegame startup_check "
		"+set test_command echo startup tokens intact +vstr test_command +quit", path );
	if ( !CreateProcessA( path, line, NULL, NULL, FALSE, 0, NULL, NULL, &startup, &child ) )
		return 2;
	CloseHandle( child.hThread );
	if ( WaitForSingleObject( child.hProcess, 10000 ) != WAIT_OBJECT_0 ||
		!GetExitCodeProcess( child.hProcess, &exitCode ) ) {
		EnumWindows( CheckConsole, child.dwProcessId );
		TerminateProcess( child.hProcess, 1 );
		CloseHandle( child.hProcess );
		return 1;
	}
	CloseHandle( child.hProcess );
	if ( exitCode || !(file = fopen( "startup_check/qconsole.log", "r" )) )
		return 1;
	while ( fgets( line, sizeof( line ), file ) ) {
		if ( !strcmp( line, "startup tokens intact\n" ) ) {
			fclose( file );
			puts( "PASS: MinGW executable initialized and executed +set, +vstr, echo and quit" );
			return 0;
		}
	}
	fclose( file );
	return 1;
}
