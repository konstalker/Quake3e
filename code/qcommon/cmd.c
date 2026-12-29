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
// cmd.c -- Quake script command processing module

#include "q_shared.h"
#include "qcommon.h"

#define MAX_CMD_BUFFER  65536

typedef struct {
	byte *data;
	int maxsize;
	int cursize;
} cmd_t;

static int   cmd_wait;
static cmd_t cmd_text;
static byte  cmd_text_buf[MAX_CMD_BUFFER];


//=============================================================================

/*
============
Cmd_Wait_f

Causes execution of the remainder of the command buffer to be delayed until
next frame.  This allows commands like:
bind g "cmd use rocket ; +attack ; wait ; -attack ; cmd use blaster"
============
*/
static void Cmd_Wait_f( void ) {
	if ( Cmd_Argc() == 2 ) {
		cmd_wait = atoi( Cmd_Argv( 1 ) );
		if ( cmd_wait < 0 )
			cmd_wait = 1; // ignore the argument
	} else {
		cmd_wait = 1;
	}
}


/*
=============================================================================

						COMMAND BUFFER

=============================================================================
*/

/*
============
Cbuf_Init
============
*/
void Cbuf_Init( void )
{
	cmd_text.data = cmd_text_buf;
	cmd_text.maxsize = MAX_CMD_BUFFER;
	cmd_text.cursize = 0;
}


/*
============
Cbuf_AddText

Adds command text at the end of the buffer, does NOT add a final \n
============
*/
void Cbuf_AddText( const char *text ) {

	const int l = (int)strlen( text );

	if (cmd_text.cursize + l >= cmd_text.maxsize)
	{
		Com_Printf ("Cbuf_AddText: overflow\n");
		return;
	}

	Com_Memcpy(&cmd_text.data[cmd_text.cursize], text, l);
	cmd_text.cursize += l;
}


static int nestedCmdOffset;

void Cbuf_NestedReset( void ) {
	nestedCmdOffset = 0;
}

/*
============
Cbuf_NestedAdd

// Adds command text at the specified position of the buffer, adds \n when needed
============
*/
void Cbuf_NestedAdd( const char *text ) {

	int len = (int)strlen( text );
	int pos = nestedCmdOffset;
	qboolean separate = qfalse;
	int i;

	if ( len <= 0 ) {
		nestedCmdOffset = cmd_text.cursize;
		return;
	}

#if 0
	if ( cmd_text.cursize > 0 ) {
		const int c = cmd_text.data[cmd_text.cursize - 1];
		// insert separator for already existing command(s)
		if ( c != '\n' && c != ';' && text[0] != '\n' && text[0] != ';' ) {
			if ( cmd_text.cursize < cmd_text.maxsize ) {
				cmd_text.data[cmd_text.cursize++] = ';';
			} else {
				Com_Printf( S_COLOR_YELLOW "%s(%i) overflowed\n", __func__, pos );
				nestedCmdOffset = cmd_text.cursize;
				return;
			}
		}
	}
#endif

	if ( pos > cmd_text.cursize || pos < 0 ) {
		// insert at the text end
		pos = cmd_text.cursize;
	}

	if ( text[len - 1] == '\n' || text[len - 1] == ';' ) {
		// command already has separator
	} else {
		separate = qtrue;
		len += 1;
	}

	if ( len + cmd_text.cursize > cmd_text.maxsize ) {
		Com_Printf( S_COLOR_YELLOW "%s(%i) overflowed\n", __func__, pos );
		nestedCmdOffset = cmd_text.cursize;
		return;
	}

	// move the existing command text
	for ( i = cmd_text.cursize - 1; i >= pos; i-- ) {
		cmd_text.data[i + len] = cmd_text.data[i];
	}

	if ( separate ) {
		// copy the new text in + add a \n
		Com_Memcpy( cmd_text.data + pos, text, len - 1 );
		cmd_text.data[pos + len - 1] = '\n';
	} else {
		// copy the new text in
		Com_Memcpy( cmd_text.data + pos, text, len );
	}

	cmd_text.cursize += len;

	nestedCmdOffset = cmd_text.cursize;
}


/*
============
Cbuf_InsertText

Adds command text immediately after the current command
Adds a \n to the text
============
*/
void Cbuf_InsertText( const char *text ) {
	int		len;
	int		i;

	len = strlen( text ) + 1;

	if ( len + cmd_text.cursize > cmd_text.maxsize ) {
		Com_Printf( "Cbuf_InsertText overflowed\n" );
		return;
	}

	// move the existing command text
	for ( i = cmd_text.cursize - 1 ; i >= 0 ; i-- ) {
		cmd_text.data[ i + len ] = cmd_text.data[ i ];
	}

	// copy the new text in
	Com_Memcpy( cmd_text.data, text, len - 1 );

	// add a \n
	cmd_text.data[ len - 1 ] = '\n';

	cmd_text.cursize += len;
}


/*
============
Cbuf_ExecuteText
============
*/
void Cbuf_ExecuteText( cbufExec_t exec_when, const char *text )
{
#ifndef DEDICATED
	// A listen-server VM may request EXEC_NOW from SV_Frame. Run those
	// commands on the main thread, which owns graphics and VM lifecycle.
	if ( exec_when == EXEC_NOW && Com_OnPhysicsThread() ) {
		cmd_wait = 0;
		if ( text && *text )
			Cbuf_InsertText( text );
		return;
	}
#endif
	switch (exec_when)
	{
	case EXEC_NOW:
		cmd_wait = 0; // discard any pending waiting
		if ( text && text[0] != '\0' ) {
			Com_DPrintf(S_COLOR_YELLOW "EXEC_NOW %s\n", text);
			Cmd_ExecuteString( text );
		} else {
			Cbuf_Execute();
			Com_DPrintf( S_COLOR_YELLOW "EXEC_NOW %s\n", cmd_text.data );
		}
		break;
	case EXEC_INSERT:
		Cbuf_InsertText( text );
		break;
	case EXEC_APPEND:
		Cbuf_AddText( text );
		break;
	default:
		Com_Error (ERR_FATAL, "Cbuf_ExecuteText: bad exec_when");
	}
}


/*
============
Cbuf_Execute
============
*/
void Cbuf_Execute( void )
{
	char line[MAX_CMD_LINE], *text;
	int i, n, quotes;
	qboolean in_star_comment;
	qboolean in_slash_comment;

	// console commands can touch any engine subsystem; serialize
	// against the physics thread (recursive, callers may hold it)
	Com_LockEngine();
#ifndef DEDICATED
	Com_CheckWorkerError();
#endif

	if ( cmd_wait > 0 ) {
		// delay command buffer execution
		Com_UnlockEngine();
		return;
	}

	// This will keep // style comments all on one line by not breaking on
	// a semicolon.  It will keep /* ... */ style comments all on one line by not
	// breaking it for semicolon or newline.
	in_star_comment = qfalse;
	in_slash_comment = qfalse;

	while ( cmd_text.cursize > 0 )
	{
		// find a \n or ; line break or comment: // or /* */
		text = (char *)cmd_text.data;

		quotes = 0;
		for ( i = 0 ; i< cmd_text.cursize ; i++ )
		{
			if (text[i] == '"')
				quotes++;

			if ( !(quotes&1)) {
				if ( i < cmd_text.cursize - 1 ) {
					if ( !in_star_comment && text[i] == '/' && text[i+1] == '/' )
						in_slash_comment = qtrue;
					else if ( !in_slash_comment && text[i] == '/' && text[i+1] == '*' )
						in_star_comment = qtrue;
					else if ( in_star_comment && text[i] == '*' && text[i+1] == '/' ) {
						in_star_comment = qfalse;
						// If we are in a star comment, then the part after it is valid
						// Note: This will cause it to NUL out the terminating '/'
						// but ExecuteString doesn't require it anyway.
						i++;
						break;
					}
				}
				if ( !in_slash_comment && !in_star_comment && text[i] == ';')
					break;
			}
			if ( !in_star_comment && (text[i] == '\n' || text[i] == '\r') ) {
				in_slash_comment = qfalse;
				break;
			}
		}

		// copy up to (MAX_CMD_LINE - 1) chars but keep buffer position intact to prevent parsing truncated leftover
		if ( i > (MAX_CMD_LINE - 1) )
			n = MAX_CMD_LINE - 1;
		else
			n = i;

		Com_Memcpy( line, text, n );
		line[n] = '\0';

		// delete the text from the command buffer and move remaining commands down
		// this is necessary because commands (exec) can insert data at the
		// beginning of the text buffer

		if ( i == cmd_text.cursize ) {
			//cmd_text.cursize = 0;
		} else {
			++i;
			// skip all repeating newlines/semicolons/whitespaces
			while ( i < cmd_text.cursize && (text[i] == '\n' || text[i] == '\r' || text[i] == ';' || ( text[i] != '\0' && text[i] <= ' ' ) ) ) {
				++i;
			}
		}

		cmd_text.cursize -= i;

		if ( cmd_text.cursize ) {
			memmove( text, text + i, cmd_text.cursize );
		}

		if ( nestedCmdOffset > 0 ) {
			nestedCmdOffset -= i;
			if ( nestedCmdOffset < 0 ) {
				nestedCmdOffset = 0;
			}
		}

		// execute the command line
		Cmd_ExecuteString( line );

		// break on wait command
		if ( cmd_wait > 0 ) {
			break;
		}
	}

	Com_UnlockEngine();
}


/*
============
Cbuf_Wait
============
*/
void Cbuf_Wait( void )
{
	if ( cmd_wait > 0 ) {
		--cmd_wait;
	}
}


/*
==============================================================================

						SCRIPT COMMANDS

==============================================================================
*/


/*
===============
Cmd_Exec_f
===============
*/
static void Cmd_Exec_f( void ) {
	qboolean quiet;
	union {
		char *c;
		void *v;
	} f;
	char filename[MAX_QPATH];

	quiet = !Q_stricmp(Cmd_Argv(0), "execq");

	if (Cmd_Argc () != 2) {
		Com_Printf ("exec%s <filename> : execute a script file%s\n",
			quiet ? "q" : "", quiet ? " without notification" : "");
		return;
	}

	Q_strncpyz( filename, Cmd_Argv(1), sizeof( filename ) );
	COM_DefaultExtension( filename, sizeof( filename ), ".cfg" );
	FS_BypassPure();
	FS_ReadFile( filename, &f.v );
	FS_RestorePure();
	if ( f.v == NULL ) {
		Com_Printf( "couldn't exec %s\n", filename );
		return;
	}
	if (!quiet)
		Com_Printf ("execing %s\n", filename);

	Cbuf_InsertText( f.c );

#ifdef DELAY_WRITECONFIG
	if ( !Q_stricmp( filename, Q3CONFIG_CFG ) ) {
		Com_WriteConfiguration(); // to avoid loading outdated values
	}
#endif

	FS_FreeFile( f.v );
}


/*
===============
Cmd_Vstr_f

Inserts the current value of a variable as command text
===============
*/
static void Cmd_Vstr_f( void ) {
	const char *v;

	if ( Cmd_Argc () != 2 ) {
		Com_Printf( "vstr <variablename> : execute a variable command\n" );
		return;
	}

	v = Cvar_VariableString( Cmd_Argv( 1 ) );
	Cbuf_InsertText( v );
}


/*
===============
Cmd_Echo_f

Just prints the rest of the line to the console
===============
*/
static void Cmd_Echo_f( void )
{
	Com_Printf( "%s\n", Cmd_ArgsFrom( 1 ) );
}


/*
=============================================================================

					COMMAND EXECUTION

=============================================================================
*/

typedef struct cmd_function_s
{
	struct cmd_function_s	*next;
	char					*name;
	xcommand_t				function;
	completionFunc_t	complete;
#ifndef DEDICATED
	qboolean		renderer;
#endif
} cmd_function_t;


#if defined(_MSC_VER)
#define CMD_TLS __declspec(thread)
#else
#define CMD_TLS __thread
#endif

// A server packet can tokenize another command between cgame's GETSERVERCOMMAND
// and its ARGC/ARGV/ARGS traps. Keep token state, not the command buffer, private.
typedef struct {
	int argc;
	char *argv[MAX_STRING_TOKENS]; // points into tokenized
	char tokenized[BIG_INFO_STRING+MAX_STRING_TOKENS];
	char cmd[BIG_INFO_STRING]; // original unparsed command
	char args[BIG_INFO_STRING];
} cmdTokens_t;

// MinGW GCC can turn an indexed TLS array access into a .refptr to the
// initial PE TLS template under LTO. Resolve the thread's base separately
// so all indexing, including in inlined callers, uses the actual instance.
#if defined(__MINGW32__) && !defined(__clang__)
__attribute__((noinline))
#endif
static cmdTokens_t *Cmd_Tokens( void ) {
	static CMD_TLS cmdTokens_t tokens;
	return &tokens;
}

static	cmd_function_t	*cmd_functions;		// possible commands to execute

/*
============
Cmd_Argc
============
*/
int Cmd_Argc( void ) {
	return Cmd_Tokens()->argc;
}


/*
============
Cmd_Clear
============
*/
void Cmd_Clear( void ) {
	cmdTokens_t *tokens = Cmd_Tokens();
	tokens->cmd[0] = '\0';
	tokens->argc = 0;
}


/*
============
Cmd_Argv
============
*/
const char *Cmd_Argv( int arg ) {
	const cmdTokens_t *tokens = Cmd_Tokens();
	if ( (unsigned)arg >= tokens->argc ) {
		return "";
	}
	return tokens->argv[arg];
}


/*
============
Cmd_ArgvBuffer

The interpreted versions use this because
they can't have pointers returned to them
============
*/
void Cmd_ArgvBuffer( int arg, char *buffer, int bufferLength ) {
	Q_strncpyz( buffer, Cmd_Argv( arg ), bufferLength );
}


/*
============
Cmd_Args

Returns a single string containing argv(arg) to argv(argc()-1)
============
*/
char *Cmd_ArgsFrom( int arg ) {
	cmdTokens_t *tokens = Cmd_Tokens();
	char *s = tokens->args;
	int i;

	*s = '\0';
	if (arg < 0)
		arg = 0;
	for ( i = arg ; i < tokens->argc ; i++ ) {
		s = Q_stradd( s, tokens->argv[i] );
		if ( i != tokens->argc-1 ) {
			s = Q_stradd( s, " " );
		}
	}

	return tokens->args;
}


/*
============
Cmd_ArgsBuffer

The interpreted versions use this because
they can't have pointers returned to them
============
*/
void Cmd_ArgsBuffer( char *buffer, int bufferLength ) {
	Q_strncpyz( buffer, Cmd_ArgsFrom( 1 ), bufferLength );
}


/*
============
Cmd_Cmd

Retrieve the unmodified command string
For rcon use when you want to transmit without altering quoting
https://zerowing.idsoftware.com/bugzilla/show_bug.cgi?id=543
============
*/
char *Cmd_Cmd( void )
{
	return Cmd_Tokens()->cmd;
}


/*
   Replace command separators with space to prevent interpretation
   This is a hack to protect buggy qvms
   https://bugzilla.icculus.org/show_bug.cgi?id=3593
   https://bugzilla.icculus.org/show_bug.cgi?id=4769
*/
void Cmd_Args_Sanitize( const char *separators )
{
	cmdTokens_t *tokens = Cmd_Tokens();
	int i;

	for( i = 1; i < tokens->argc; i++ )
	{
		char *c = tokens->argv[i];

		while ( ( c = strpbrk( c, separators ) ) != NULL ) {
			*c = ' ';
			++c;
		}
	}
}


/*
============
Cmd_TokenizeString

Parses the given string into command line tokens.
The text is copied to a separate buffer and 0 characters
are inserted in the appropriate place, The argv array
will point into this temporary buffer.
============
*/
// NOTE TTimo define that to track tokenization issues
//#define TKN_DBG
static void Cmd_TokenizeString2( const char *text_in, qboolean ignoreQuotes ) {
	cmdTokens_t *tokens = Cmd_Tokens();
	const char *text;
	char *textOut;

#ifdef TKN_DBG
	// FIXME TTimo blunt hook to try to find the tokenization of userinfo
	Com_DPrintf("Cmd_TokenizeString: %s\n", text_in);
#endif

	// clear previous args
	tokens->argc = 0;
	tokens->cmd[0] = '\0';

	if ( !text_in ) {
		return;
	}

	Q_strncpyz( tokens->cmd, text_in, sizeof( tokens->cmd ) );

	text = tokens->cmd; // read from safe-length buffer
	textOut = tokens->tokenized;

	while ( 1 ) {
		if ( tokens->argc >= ARRAY_LEN( tokens->argv ) ) {
			return;			// this is usually something malicious
		}

		while ( 1 ) {
			// skip whitespace
			while ( *text && *text <= ' ' ) {
				text++;
			}
			if ( !*text ) {
				return;			// all tokens parsed
			}

			// skip // comments
			if ( text[0] == '/' && text[1] == '/' ) {
				// accept protocol headers (e.g. http://) in command lines that matching "*?[a-z]://" pattern
				if ( text < tokens->cmd + 3 || text[-1] != ':' || text[-2] < 'a' || text[-2] > 'z' ) {
					return; // all tokens parsed
				}
			}

			// skip /* */ comments
			if ( text[0] == '/' && text[1] =='*' ) {
				while ( *text && ( text[0] != '*' || text[1] != '/' ) ) {
					text++;
				}
				if ( !*text ) {
					return;		// all tokens parsed
				}
				text += 2;
			} else {
				break;			// we are ready to parse a token
			}
		}

		// handle quoted strings
		// NOTE TTimo this doesn't handle \" escaping
		if ( !ignoreQuotes && *text == '"' ) {
			tokens->argv[tokens->argc++] = textOut;
			text++;
			while ( *text && *text != '"' ) {
				*textOut++ = *text++;
			}
			*textOut++ = '\0';
			if ( !*text ) {
				return;		// all tokens parsed
			}
			text++;
			continue;
		}

		// regular token
		tokens->argv[tokens->argc++] = textOut;

		// skip until whitespace, quote, or command
		while ( *text > ' ' ) {
			if ( !ignoreQuotes && text[0] == '"' ) {
				break;
			}

			if ( text[0] == '/' && text[1] == '/' ) {
				// accept protocol headers (e.g. http://) in command lines that matching "*?[a-z]://" pattern
				if ( text < tokens->cmd + 3 || text[-1] != ':' || text[-2] < 'a' || text[-2] > 'z' ) {
					break;
				}
			}

			// skip /* */ comments
			if ( text[0] == '/' && text[1] =='*' ) {
				break;
			}

			*textOut++ = *text++;
		}

		*textOut++ = '\0';

		if ( !*text ) {
			return;		// all tokens parsed
		}
	}
}


/*
============
Cmd_TokenizeString
============
*/
void Cmd_TokenizeString( const char *text_in ) {
	Cmd_TokenizeString2( text_in, qfalse );
}


/*
============
Cmd_TokenizeStringIgnoreQuotes
============
*/
void Cmd_TokenizeStringIgnoreQuotes( const char *text_in ) {
	Cmd_TokenizeString2( text_in, qtrue );
}


/*
============
Cmd_FindCommand
============
*/
static cmd_function_t *Cmd_FindCommand( const char *cmd_name )
{
	cmd_function_t *cmd;
	for( cmd = cmd_functions; cmd; cmd = cmd->next )
		if( !Q_stricmp( cmd_name, cmd->name ) )
			return cmd;
	return NULL;
}


/*
============
Cmd_AddCommand
============
*/
void Cmd_AddCommand( const char *cmd_name, xcommand_t function ) {
	cmd_function_t *cmd;

	// fail if the command already exists
	if ( Cmd_FindCommand( cmd_name ) )
	{
		// allow completion-only commands to be silently doubled
		if ( function != NULL )
			Com_Printf( "Cmd_AddCommand: %s already defined\n", cmd_name );
		return;
	}

	// use a small malloc to avoid zone fragmentation
	cmd = S_Malloc( sizeof( *cmd ) );
	cmd->name = CopyString( cmd_name );
	cmd->function = function;
	cmd->complete = NULL;
#ifndef DEDICATED
	cmd->renderer = qfalse;
#endif
	cmd->next = cmd_functions;
	cmd_functions = cmd;
}

#ifndef DEDICATED
void Cmd_AddRendererCommand( const char *name, xcommand_t function ) {
	cmd_function_t *previous = cmd_functions;
	Cmd_AddCommand( name, function );
	if ( cmd_functions != previous )
		cmd_functions->renderer = qtrue;
}
#endif

/*
============
Cmd_SetCommandCompletionFunc
============
*/
void Cmd_SetCommandCompletionFunc( const char *command, completionFunc_t complete ) {
	cmd_function_t *cmd;

	for( cmd = cmd_functions; cmd; cmd = cmd->next ) {
		if( !Q_stricmp( command, cmd->name ) ) {
			cmd->complete = complete;
			return;
		}
	}
}


/*
============
Cmd_RemoveCommand
============
*/
void Cmd_RemoveCommand( const char *cmd_name ) {
	cmd_function_t *cmd, **back;

	back = &cmd_functions;
	while( 1 ) {
		cmd = *back;
		if ( !cmd ) {
			// command wasn't active
			return;
		}
		if ( !Q_stricmp( cmd_name, cmd->name ) ) {
			*back = cmd->next;
			if (cmd->name) {
				Z_Free(cmd->name);
			}
			Z_Free (cmd);
			return;
		}
		back = &cmd->next;
	}
}


/*
============
Cmd_RemoveCommandSafe

Only remove commands with no associated function
============
*/
void Cmd_RemoveCommandSafe( const char *cmd_name )
{
	const cmd_function_t *cmd = Cmd_FindCommand( cmd_name );

	if( !cmd )
		return;
	if( cmd->function )
	{
		Com_Error( ERR_DROP, "Restricted source tried to remove "
			"system command \"%s\"", cmd_name );
		return;
	}

	Cmd_RemoveCommand( cmd_name );
}


/*
============
Cmd_RemoveCgameCommands

Remove cgame-created commands
============
*/
void Cmd_RemoveCgameCommands( void )
{
	const cmd_function_t *cmd;
	qboolean removed;

	do {
		removed = qfalse;
		for ( cmd = cmd_functions ; cmd ; cmd = cmd->next ) {
			if ( cmd->function == NULL ) {
				Cmd_RemoveCommand( cmd->name );
				removed = qtrue;
				break;
			}
		}
	} while ( removed );
}


/*
============
Cmd_CommandCompletion
============
*/
void Cmd_CommandCompletion( void(*callback)(const char *s) ) {
	const cmd_function_t *cmd;

	for ( cmd = cmd_functions ; cmd ; cmd=cmd->next ) {
		callback( cmd->name );
	}
}


/*
============
Cmd_CompleteArgument
============
*/
qboolean Cmd_CompleteArgument( const char *command, const char *args, int argNum ) {
	const cmd_function_t *cmd;

	for( cmd = cmd_functions; cmd; cmd = cmd->next ) {
		if ( !Q_stricmp( command, cmd->name ) ) {
			if ( cmd->complete ) {
				cmd->complete( args, argNum );
			}
			return qtrue;
		}
	}

	return qfalse;
}


/*
============
Cmd_ExecuteString

A complete command line has been parsed, so try to execute it
============
*/
void Cmd_ExecuteString( const char *text ) {
	cmd_function_t *cmd, **prev;
	const char *name;

#ifndef DEDICATED
	// Loopback rcon can reach here directly, bypassing the worker's deferred
	// EXEC_NOW path. Do not let it dispatch into cgame or replace the world.
	if ( Com_OnPhysicsThread() ) {
		Com_Printf( "Cannot execute an immediate console command on the physics thread; use the local console.\n" );
		return;
	}
#endif

	// execute the command line
	Cmd_TokenizeString( text );
	if ( !Cmd_Argc() ) {
		return;		// no tokens
	}

	// check registered command functions
	name = Cmd_Argv( 0 );
	for ( prev = &cmd_functions ; *prev ; prev = &cmd->next ) {
		cmd = *prev;
		if ( !Q_stricmp( name, cmd->name ) ) {
			// rearrange the links so that the command will be
			// near the head of the list next time it is used
			*prev = cmd->next;
			cmd->next = cmd_functions;
			cmd_functions = cmd;

			// perform the action
			if ( !cmd->function ) {
				// let the cgame or game handle it
				break;
			} else {
#ifndef DEDICATED
				// Screenshots, shader reloads, etc. need the context on main.
				if ( cmd->renderer )
					CL_ForceSyncFrame();
#endif
				cmd->function();
			}
			return;
		}
	}

	// check cvars
	if ( Cvar_Command() ) {
		return;
	}

#ifndef DEDICATED
	// check client game commands
	if ( com_cl_running && com_cl_running->integer && CL_GameCommand() ) {
		return;
	}
#endif

	// check server game commands
	if ( com_sv_running && com_sv_running->integer && SV_GameCommand() ) {
		return;
	}

#ifndef DEDICATED
	// check ui commands
	if ( com_cl_running && com_cl_running->integer && UI_GameCommand() ) {
		return;
	}

	// send it as a server command if we are connected
	// this will usually result in a chat message
	CL_ForwardCommandToServer( text );
#endif
}


/*
============
Cmd_List_f
============
*/
static void Cmd_List_f( void )
{
	const cmd_function_t *cmd;
	const char *match;
	int i;

	if ( Cmd_Argc() > 1 ) {
		match = Cmd_Argv( 1 );
	} else {
		match = NULL;
	}

	i = 0;
	for ( cmd = cmd_functions ; cmd ; cmd=cmd->next ) {
		if ( match && !Com_Filter( match, cmd->name ) )
			continue;
		Com_Printf( "%s\n", cmd->name );
		i++;
	}
	Com_Printf( "%i commands\n", i );
}


/*
==================
Cmd_CompleteCfgName
==================
*/
static void Cmd_CompleteCfgName( const char *args, int argNum ) {
	if ( argNum == 2 ) {
		Field_CompleteFilename( "", "cfg", qfalse, FS_MATCH_ANY | FS_MATCH_STICK | FS_MATCH_SUBDIRS );
	}
}


/*
==================
Cmd_CompleteWriteCfgName
==================
*/
void Cmd_CompleteWriteCfgName( const char *args, int argNum ) {
	if( argNum == 2 ) {
		Field_CompleteFilename( "", "cfg", qfalse, FS_MATCH_EXTERN | FS_MATCH_STICK );
	}
}


/*
============
Cmd_Init
============
*/
void Cmd_Init( void ) {
	Cmd_AddCommand ("cmdlist",Cmd_List_f);
	Cmd_AddCommand ("exec",Cmd_Exec_f);
	Cmd_AddCommand ("execq",Cmd_Exec_f);
	Cmd_SetCommandCompletionFunc( "exec", Cmd_CompleteCfgName );
	Cmd_SetCommandCompletionFunc( "execq", Cmd_CompleteCfgName );
	Cmd_AddCommand ("vstr",Cmd_Vstr_f);
	Cmd_SetCommandCompletionFunc( "vstr", Cvar_CompleteCvarName );
	Cmd_AddCommand ("echo",Cmd_Echo_f);
	Cmd_AddCommand ("wait", Cmd_Wait_f);
}
