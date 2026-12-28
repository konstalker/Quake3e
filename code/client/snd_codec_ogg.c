/*
===========================================================================
Copyright (C) 1999-2005 Id Software, Inc.
Copyright (C) 2005 Stuart Dalton (badcdev@gmail.com)
Copyright (C) 2005-2006 Joerg Dietrich <dietrich_joerg@gmx.de>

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

#ifdef USE_OGG_VORBIS
#include "client.h"
#include "snd_codec.h"

#include <errno.h>
#include <limits.h>
#define OV_EXCLUDE_STATIC_CALLBACKS
#include <vorbis/vorbisfile.h>

#define OGG_SAMPLEWIDTH 2

static size_t S_OGG_CallbackRead( void *ptr, size_t size, size_t nmemb, void *source ) {
	int read;

	if ( !size || !nmemb )
		return 0;
	if ( nmemb > INT_MAX / size ) {
		errno = EINVAL;
		return 0;
	}
	read = S_CodecUtilRead( source, ptr, size * nmemb );
	if ( read < 0 ) {
		errno = EIO;
		return 0;
	}
	errno = 0;
	return read / size;
}

static int S_OGG_CallbackSeek( void *source, ogg_int64_t offset, int whence ) {
	fsOrigin_t origin;

	switch ( whence ) {
		case SEEK_SET: origin = FS_SEEK_SET; break;
		case SEEK_CUR: origin = FS_SEEK_CUR; break;
		case SEEK_END: origin = FS_SEEK_END; break;
		default: return -1;
	}
	return S_CodecUtilSeek( source, offset, origin ) ? 0 : -1;
}

static long S_OGG_CallbackTell( void *source ) {
	const snd_stream_t *stream = source;
	return stream->pos;
}

static const ov_callbacks S_OGG_Callbacks = {
	S_OGG_CallbackRead,
	S_OGG_CallbackSeek,
	NULL,	// the source is owned by S_CodecCloseStream
	S_OGG_CallbackTell
};

static qboolean S_OGG_CodecOpenStream( snd_stream_t *stream ) {
	OggVorbis_File *vf = malloc( sizeof( *vf ) );
	vorbis_info *info;
	ogg_int64_t frames;

	if ( !vf )
		return qfalse;
	if ( ov_open_callbacks( stream, vf, NULL, 0, S_OGG_Callbacks ) ) {
		free( vf );
		return qfalse;
	}
	stream->ptr = vf;

	if ( !ov_seekable( vf ) || ov_streams( vf ) != 1 )
		return qfalse;
	info = ov_info( vf, 0 );
	if ( !info || info->rate <= 0 || info->rate > INT_MAX || info->channels < 1 || info->channels > 2 )
		return qfalse;
	frames = ov_pcm_total( vf, 0 );
	if ( frames <= 0 || frames > INT_MAX / (info->channels * OGG_SAMPLEWIDTH) )
		return qfalse;

	stream->info.rate = info->rate;
	stream->info.width = OGG_SAMPLEWIDTH;
	stream->info.channels = info->channels;
	stream->info.samples = frames;
	stream->info.size = stream->info.samples * info->channels * OGG_SAMPLEWIDTH;
	return qtrue;
}

static void S_OGG_CodecCloseStream( snd_stream_t *stream ) {
	if ( stream->ptr ) {
		ov_clear( stream->ptr );
		free( stream->ptr );
	}
}

static int S_OGG_CodecReadStream( snd_stream_t *stream, int bytes, void *buffer ) {
	char *pcm = buffer;
	int section, read = 0;
#ifdef Q3_BIG_ENDIAN
	const int bigEndian = 1;
#else
	const int bigEndian = 0;
#endif

	while ( read < bytes ) {
		long n = ov_read( stream->ptr, pcm + read, bytes - read, bigEndian, OGG_SAMPLEWIDTH, 1, &section );
		if ( n < 0 )
			return -1;
		if ( !n )
			break;
		read += n;
	}
	return read;
}

static qboolean S_OGG_CodecSeekStream( snd_stream_t *stream, int frame ) {
	return ov_pcm_seek( stream->ptr, frame ) == 0;
}

static void *S_OGG_CodecLoad( const char *filename, snd_info_t *info ) {
	snd_stream_t *stream = S_CodecOpenFileStream( filename, &ogg_codec );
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

snd_codec_t ogg_codec = {
	"ogg",
	S_OGG_CodecLoad,
	S_OGG_CodecOpenStream,
	S_OGG_CodecReadStream,
	S_OGG_CodecSeekStream,
	S_OGG_CodecCloseStream,
	NULL
};
#endif // USE_OGG_VORBIS
