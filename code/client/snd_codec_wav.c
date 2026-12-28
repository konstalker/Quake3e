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
#include <limits.h>

static unsigned int S_WAV_U16( const byte *p ) {
	return p[0] | (p[1] << 8);
}

static unsigned int S_WAV_U32( const byte *p ) {
	return S_WAV_U16( p ) | (S_WAV_U16( p + 2 ) << 16);
}

static int S_WAV_FindChunk( snd_stream_t *stream, const char *name, int end ) {
	byte header[8];

	while ( end - stream->pos >= (int)sizeof( header ) ) {
		unsigned int len;

		if ( S_CodecUtilRead( stream, header, sizeof( header ) ) != sizeof( header ) )
			break;
		len = S_WAV_U32( header + 4 );
		if ( len > (unsigned int)(end - stream->pos) )
			break;
		if ( !memcmp( header, name, 4 ) )
			return len;
		len += len & 1;
		if ( len > (unsigned int)(end - stream->pos) || !S_CodecUtilSeek( stream, len, FS_SEEK_CUR ) )
			break;
	}
	return -1;
}

static qboolean S_WAV_CodecOpenStream( snd_stream_t *stream ) {
	byte header[12], fmt[16];
	unsigned int size, rate;
	int end, len, bits, stride;
	snd_info_t *info = &stream->info;

	if ( S_CodecUtilRead( stream, header, sizeof( header ) ) != sizeof( header ) ||
		memcmp( header, "RIFF", 4 ) || memcmp( header + 8, "WAVE", 4 ) )
		return qfalse;
	size = S_WAV_U32( header + 4 );
	if ( size < 4 || size > (unsigned int)(stream->length - 8) )
		return qfalse;
	end = size + 8;

	len = S_WAV_FindChunk( stream, "fmt ", end );
	if ( len < (int)sizeof( fmt ) || S_CodecUtilRead( stream, fmt, sizeof( fmt ) ) != sizeof( fmt ) )
		return qfalse;

	info->channels = S_WAV_U16( fmt + 2 );
	rate = S_WAV_U32( fmt + 4 );
	bits = S_WAV_U16( fmt + 14 );
	if ( S_WAV_U16( fmt ) != 1 || info->channels < 1 || info->channels > 2 ||
		rate == 0 || rate > INT_MAX || (bits != 8 && bits != 16) )
		return qfalse;
	info->rate = rate;
	info->width = bits / 8;
	stride = info->width * info->channels;

	len -= (int)sizeof( fmt );
	len += len & 1;
	if ( len > end - stream->pos || !S_CodecUtilSeek( stream, len, FS_SEEK_CUR ) )
		return qfalse;
	len = S_WAV_FindChunk( stream, "data", end );
	if ( len < stride )
		return qfalse;

	stream->dataStart = stream->pos;
	info->samples = len / stride;
	info->size = info->samples * stride;
	return qtrue;
}

static int S_WAV_CodecReadStream( snd_stream_t *stream, int bytes, void *buffer ) {
	int read = S_CodecUtilRead( stream, buffer, bytes );
#ifdef Q3_BIG_ENDIAN
	if ( stream->info.width == 2 ) {
		short *pcm = buffer;
		int i;
		for ( i = 0; i < read / 2; i++ )
			pcm[i] = LittleShort( pcm[i] );
	}
#endif
	return read;
}

static qboolean S_WAV_CodecSeekStream( snd_stream_t *stream, int frame ) {
	return S_CodecUtilSeek( stream, stream->dataStart + frame * stream->info.width * stream->info.channels,
		FS_SEEK_SET );
}

static void *S_WAV_CodecLoad( const char *filename, snd_info_t *info ) {
	snd_stream_t *stream = S_CodecOpenFileStream( filename, &wav_codec );
	void *buffer;

	if ( !stream )
		return NULL;
	*info = stream->info;
	buffer = Hunk_AllocateTempMemory( info->size );
	if ( buffer && S_CodecReadStream( stream, info->size, buffer ) != info->size ) {
		Hunk_FreeTempMemory( buffer );
		buffer = NULL;
	}
	S_CodecCloseStream( stream );
	return buffer;
}

snd_codec_t wav_codec = {
	"wav",
	S_WAV_CodecLoad,
	S_WAV_CodecOpenStream,
	S_WAV_CodecReadStream,
	S_WAV_CodecSeekStream,
	NULL,
	NULL
};
