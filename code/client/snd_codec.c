/*
===========================================================================
Copyright (C) 1999-2005 Id Software, Inc.
Copyright (C) 2005 Stuart Dalton (badcdev@gmail.com)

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

#include "client.h"
#include "snd_codec.h"

static snd_codec_t *codecs;

static void S_CodecRegister( snd_codec_t *codec );
static snd_stream_t *S_CodecOpen( const char *filename, snd_codec_t *codec, int *maxBytes );

/*
=================
S_CodecGetSound

Opens/loads a sound, tries codec based on the sound's file extension
then tries all supported codecs.
=================
*/
static void *S_CodecGetSound( const char *filename, snd_info_t *info, int *maxBytes )
{
	snd_codec_t *codec;
	snd_codec_t *orgCodec = NULL;
	qboolean	orgNameFailed = qfalse;
	char		localName[ MAX_QPATH ];
	const char	*ext;
	char		altName[ MAX_QPATH ];
	void		*rtn = NULL;

	Q_strncpyz( localName, filename, sizeof( localName ) );

	ext = COM_GetExtension( localName );

	if ( *ext )
	{
		// Look for the correct loader and use it
		for ( codec = codecs; codec; codec = codec->next )
		{
			if ( !Q_stricmp( ext, codec->ext ) )
			{
				// Load
				if ( info )
					rtn = codec->load( localName, info );
				else
					rtn = S_CodecOpen( localName, codec, maxBytes );
				if ( maxBytes && *maxBytes < 0 )
					return NULL;
				break;
			}
		}

		// A loader was found
		if ( codec )
		{
			if ( !rtn )
			{
				// Loader failed, most likely because the file isn't there;
				// try again without the extension
				orgNameFailed = qtrue;
				orgCodec = codec;
				COM_StripExtension( filename, localName, MAX_QPATH );
			}
			else
			{
				// Something loaded
				return rtn;
			}
		}
	}

	// Try and find a suitable match using all
	// the sound codecs supported
	for ( codec = codecs; codec; codec = codec->next )
	{
		if ( codec == orgCodec )
			continue;

		Com_sprintf( altName, sizeof( altName ), "%s.%s", localName, codec->ext );

		// Load
		if ( info )
			rtn = codec->load( altName, info );
		else
			rtn = S_CodecOpen( altName, codec, maxBytes );
		if ( maxBytes && *maxBytes < 0 )
			return NULL;

		if ( rtn )
		{
			if ( orgNameFailed )
			{
				Com_DPrintf( S_COLOR_YELLOW "WARNING: %s not present, using %s instead\n",
					filename, altName );
			}

			return rtn;
		}
	}

	Com_DPrintf( S_COLOR_YELLOW "WARNING: Failed to %s sound %s!\n", info ? "load" : "open", filename );

	return NULL;
}


/*
=================
S_CodecInit
=================
*/
void S_CodecInit( void )
{
	codecs = NULL;

#ifdef USE_OGG_VORBIS
	S_CodecRegister( &ogg_codec );
#endif

	// Register wav codec last so that it is always tried first when a file extension was not found
	S_CodecRegister( &wav_codec );
}


/*
=================
S_CodecShutdown
=================
*/
void S_CodecShutdown( void )
{
	codecs = NULL;
}


/*
=================
S_CodecRegister
=================
*/
static void S_CodecRegister( snd_codec_t *codec )
{
	codec->next = codecs;
	codecs = codec;
}


/*
=================
S_CodecLoad
=================
*/
void *S_CodecLoad( const char *filename, snd_info_t *info )
{
	return S_CodecGetSound( filename, info, NULL );
}


/*
=================
S_CodecOpenStream
=================
*/
snd_stream_t *S_CodecOpenStream( const char *filename )
{
	return S_CodecGetSound( filename, NULL, NULL );
}

snd_stream_t *S_CodecOpenBufferedStream( const char *filename, int maxBytes, qboolean *needsFile )
{
	snd_stream_t *stream = maxBytes > 0 ? S_CodecGetSound( filename, NULL, &maxBytes ) : NULL;
	*needsFile = maxBytes <= 0;
	return stream;
}


/*
=================
S_CodecCloseStream
=================
*/
void S_CodecCloseStream( snd_stream_t *stream )
{
	if ( !stream )
		return;
	if ( stream->codec->close )
		stream->codec->close( stream );

	if ( stream->data ) {
		free( (void *)stream->data );
		free( stream );
	} else {
		FS_FCloseFile( stream->file );
		Z_Free( stream );
	}
}


/*
=================
S_CodecReadStream
=================
*/
int S_CodecReadStream( snd_stream_t *stream, int bytes, void *buffer )
{
	const int stride = stream->info.width * stream->info.channels;
	int read;

	if ( stream->pcmPos < 0 )
		return -1;
	if ( bytes <= 0 )
		return 0;
	bytes = MIN( bytes - bytes % stride, (stream->info.samples - stream->pcmPos) * stride );
	if ( !bytes )
		return 0;
	read = stream->codec->read( stream, bytes, buffer );
	if ( read < 0 || read > bytes || read % stride ) {
		stream->pcmPos = -1;
		return -1;
	}
	stream->pcmPos += read / stride;
	return read;
}


qboolean S_CodecSeekStream( snd_stream_t *stream, int frame )
{
	if ( frame < 0 || frame > stream->info.samples )
		return qfalse;
	if ( frame != stream->pcmPos && !stream->codec->seek( stream, frame ) ) {
		stream->pcmPos = -1;
		return qfalse;
	}
	stream->pcmPos = frame;
	return qtrue;
}


// A unique handle still uses shared FS state. Snapshot the file and close the
// handle here, before any stream state is handed to the worker.
static snd_stream_t *S_CodecOpen( const char *filename, snd_codec_t *codec, int *maxBytes )
{
	snd_stream_t *stream;
	fileHandle_t hnd;
	int length;

	length = FS_FOpenFileRead( filename, &hnd, qtrue );
	if ( hnd == FS_INVALID_HANDLE ) {
		Com_DPrintf( "Can't read sound file %s\n", filename );
		return NULL;
	}

	if ( length <= 0 ) {
		FS_FCloseFile( hnd );
		return NULL;
	}

	if ( maxBytes ) {
		byte *data = NULL;
		if ( length <= *maxBytes )
			data = malloc( length );
		if ( data && FS_Read( data, length, hnd ) == length )
			stream = calloc( 1, sizeof( *stream ) );
		else
			stream = NULL;
		FS_FCloseFile( hnd );

		if ( !stream ) {
			free( data );
			// Use the original streaming search order if this candidate could
			// not be staged. In particular, don't skip an oversized preferred file.
			*maxBytes = -1;
			return NULL;
		}
		stream->data = data;
	} else {
		stream = Z_Malloc( sizeof( *stream ) );
		if ( !stream ) {
			FS_FCloseFile( hnd );
			return NULL;
		}
		stream->file = hnd;
	}

	stream->codec = codec;
	stream->length = length;
	if ( !codec->open( stream ) ) {
		S_CodecCloseStream( stream );
		return NULL;
	}
	return stream;
}

snd_stream_t *S_CodecOpenFileStream( const char *filename, snd_codec_t *codec )
{
	return S_CodecOpen( filename, codec, NULL );
}

int S_CodecUtilRead( snd_stream_t *stream, void *buffer, int bytes )
{
	if ( stream->pos < 0 || stream->pos > stream->length )
		return -1;
	bytes = MIN( bytes, stream->length - stream->pos );
	if ( bytes <= 0 )
		return 0;

	if ( stream->data ) {
		memcpy( buffer, stream->data + stream->pos, bytes );
	} else {
		bytes = FS_Read( buffer, bytes, stream->file );
	}
	if ( bytes > 0 )
		stream->pos += bytes;
	return bytes;
}

qboolean S_CodecUtilSeek( snd_stream_t *stream, int64_t offset, fsOrigin_t origin )
{
	int base, pos, result;

	switch ( origin ) {
		case FS_SEEK_SET: base = 0; break;
		case FS_SEEK_CUR: base = stream->pos; break;
		case FS_SEEK_END: base = stream->length; break;
		default: return qfalse;
	}
	if ( offset < -(int64_t)base || offset > (int64_t)stream->length - base )
		return qfalse;
	pos = (int)( base + offset );

	if ( !stream->data && pos != stream->pos ) {
		// Forward seeks within a pk3 entry can keep the current inflater.
		if ( pos > stream->pos )
			result = FS_Seek( stream->file, pos - stream->pos, FS_SEEK_CUR );
		else
			result = FS_Seek( stream->file, pos, FS_SEEK_SET );
		stream->pos = FS_FTell( stream->file );
		return result >= 0 && stream->pos == pos;
	}
	stream->pos = pos;
	return qtrue;
}
