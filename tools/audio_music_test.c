/* Linux, from the checkout root; no game data or audio device needed:
 * cc -O2 -ffunction-sections -fdata-sections -pthread tools/audio_music_test.c \
 *   code/client/snd_codec.c code/client/snd_codec_wav.c code/client/snd_codec_ogg.c \
 *   code/qcommon/q_shared.c code/unix/unix_shared.c \
 *   -Wl,--gc-sections -Wl,--wrap=Sys_CreateThread -lm -o /tmp/q3e-audio-music
 * timeout 10 /tmp/q3e-audio-music
 * To also exercise Ogg/Vorbis on generated silence, rebuild with -DUSE_OGG_VORBIS
 * and add -lvorbisenc -lvorbisfile -lvorbis -logg before -lm. For ASan/UBSan,
 * add -g -O1 -fsanitize=address,undefined -fno-omit-frame-pointer.
 *
 * The test uses actual codecs and Sys threads with a fake DMA and VFS. It stalls
 * the worker, disables VFS while snapshots play, and forces staging/worker errors.
 * For an in-client smoke test use synthetic tracks in a local test mod: run
 * `music <intro> <loop>`, toggle `s_musicvolume`, and try `fs_restart` (a staged
 * track can continue) and `snd_restart` (the previous worker must be stopped).
 * On a demo, try `video` then `stopvideo` during a loop; for journal timing use
 * separate sessions started with `+set journal 1` and `+set journal 2`.
 */
#include "../code/client/snd_dma.c"
#include <assert.h>
#include <pthread.h>
#include <time.h>
#ifdef USE_OGG_VORBIS
#include <vorbis/vorbisenc.h>
#endif

static cvar_t volume = { .value = 1 }, mixAhead = { .value = 0.1f }, off, journal = { .integer = 2 };
static cvar_t aviRate = { .value = 25 };
cvar_t *s_musicVolume = &volume, *cl_aviFrameRate = &aviRate, *com_journal = &journal, *com_dedicated = &off;
fileHandle_t com_journalDataFile = FS_INVALID_HANDLE;
clientConnection_t clc;
clientStatic_t cls;

static pthread_t engineThread;
static unsigned workerGate;
static qboolean failWorker, recording, fsOffline;
static int engineDepth, activeFile = -1, filePos, openCalls, readCalls, journalCalls, dmaPos;
static struct {
	const char *name;
	byte data[16384];
	int bytes, length;
} assets[] = { { .name = "intro.wav" }, { .name = "loop.wav" }, { .name = "large.wav" },
	{ .name = "bad.wav" }, { .name = "zero.ogg" } };

static void Test_CheckFS( void ) {
	assert( pthread_equal( pthread_self(), engineThread ) && engineDepth && !fsOffline );
}

void Com_LockEngine( void ) { assert( pthread_equal( pthread_self(), engineThread ) ); engineDepth++; }
void Com_UnlockEngine( void ) { assert( engineDepth > 0 ); engineDepth--; }
void QDECL Com_Printf( const char *fmt, ... ) { (void)fmt; }
void QDECL Com_DPrintf( const char *fmt, ... ) { (void)fmt; }
void QDECL Com_Error( errorParm_t code, const char *fmt, ... ) { (void)code; fputs( fmt, stderr ); abort(); }
int Com_Milliseconds( void ) { return 100 * ++journalCalls; }
qboolean CL_VideoRecording( void ) { return recording; }
int SNDDMA_GetDMAPos( void ) { return dmaPos; }
void SNDDMA_BeginPainting( void ) {}
void SNDDMA_Submit( void ) {}
void SNDDMA_Shutdown( void ) {}
void S_PaintChannels( int endtime ) { assert( endtime >= s_paintedtime ); }
void SND_shutdown( void ) {}
void Cmd_RemoveCommand( const char *name ) { (void)name; }

int64_t Sys_Microseconds( void ) {
	struct timespec t;
	assert( !clock_gettime( CLOCK_MONOTONIC, &t ) );
	return (int64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000;
}

void *Z_Malloc( size_t bytes ) { Test_CheckFS(); return calloc( 1, bytes ); }
void Z_Free( void *ptr ) { Test_CheckFS(); free( ptr ); }
void *Hunk_AllocateTempMemory( size_t bytes ) { Test_CheckFS(); return malloc( bytes ); }
void Hunk_FreeTempMemory( void *ptr ) { Test_CheckFS(); free( ptr ); }

int FS_FOpenFileRead( const char *name, fileHandle_t *file, qboolean unique ) {
	int i;
	Test_CheckFS();
	assert( unique && activeFile == -1 );
	openCalls++;
	for ( i = 0; i < ARRAY_LEN( assets ); i++ ) {
		if ( assets[i].bytes && !strcmp( assets[i].name, name ) ) {
			activeFile = i;
			*file = 1;
			filePos = 0;
			return assets[i].length;
		}
	}
	*file = FS_INVALID_HANDLE;
	return -1;
}

void FS_FCloseFile( fileHandle_t file ) {
	Test_CheckFS();
	assert( file == 1 && activeFile >= 0 );
	activeFile = -1;
}

int FS_Read( void *buffer, int bytes, fileHandle_t file ) {
	Test_CheckFS();
	assert( file == 1 && activeFile >= 0 && bytes >= 0 );
	readCalls++;
	bytes = MIN( bytes, MAX( 0, assets[activeFile].bytes - filePos ) );
	if ( bytes ) {
		memcpy( buffer, assets[activeFile].data + filePos, bytes );
		filePos += bytes;
	}
	return bytes;
}

int FS_FTell( fileHandle_t file ) {
	Test_CheckFS();
	assert( file == 1 && activeFile >= 0 );
	return filePos;
}

int FS_Seek( fileHandle_t file, long offset, fsOrigin_t origin ) {
	int len;
	Test_CheckFS();
	assert( file == 1 && activeFile >= 0 );
	len = assets[activeFile].length;
	if ( origin == FS_SEEK_CUR )
		offset += filePos;
	else if ( origin == FS_SEEK_END )
		offset += len;
	if ( offset < 0 || offset > len )
		return -1;
	filePos = offset;
	return 0;
}

typedef struct { sysThreadFunc_t func; void *data; } testWorker_t;
static testWorker_t worker;
sysThread_t *__real_Sys_CreateThread( const char *name, sysThreadFunc_t func, void *data );

static int Test_GatedWorker( void *data ) {
	testWorker_t *w = data;
	while ( S_MusicLoad( &workerGate ) )
		Sys_SleepUs( 100 );
	return w->func( w->data );
}

sysThread_t *__wrap_Sys_CreateThread( const char *name, sysThreadFunc_t func, void *data ) {
	if ( failWorker )
		return NULL;
	worker.func = func;
	worker.data = data;
	return __real_Sys_CreateThread( name, Test_GatedWorker, &worker );
}

static void Test_WaitFor( unsigned *p, unsigned value ) {
	int64_t deadline = Sys_Microseconds() + 2000000;
	while ( S_MusicLoad( p ) != value ) {
		assert( Sys_Microseconds() < deadline );
		Sys_SleepUs( 500 );
	}
}

static void Test_U16( byte *p, unsigned int v ) { p[0] = v; p[1] = v >> 8; }
static void Test_U32( byte *p, unsigned int v ) { Test_U16( p, v ); Test_U16( p + 2, v >> 16 ); }

static void Test_Wave( int file, int rate, const short *pcm, int frames ) {
	int i;
	byte *p = assets[file].data;
	assets[file].bytes = assets[file].length = 54 + 2 * frames;
	memcpy( p, "RIFF", 4 );
	Test_U32( p + 4, assets[file].bytes - 8 );
	memcpy( p + 8, "WAVEJUNK", 8 );
	Test_U32( p + 16, 1 ); // odd chunk must be skipped including its pad byte
	memcpy( p + 22, "fmt ", 4 );
	Test_U32( p + 26, 16 );
	Test_U16( p + 30, 1 );
	Test_U16( p + 32, 1 );
	Test_U32( p + 34, rate );
	Test_U32( p + 38, rate * 2 );
	Test_U16( p + 42, 2 );
	Test_U16( p + 44, 16 );
	memcpy( p + 46, "data", 4 );
	Test_U32( p + 50, 2 * frames );
	for ( i = 0; i < frames; i++ )
		Test_U16( p + 54 + i * 2, (unsigned short)pcm[i] );
}

static void Test_Sample( int i, int value ) {
	assert( s_rawsamples[i & (MAX_RAW_SAMPLES - 1)].left == value );
	assert( s_rawsamples[i & (MAX_RAW_SAMPLES - 1)].right == value );
}

static void Test_LiveAndCapture( void ) {
	int start;
	S_MusicStore( &workerGate, 1 );
	S_Base_StartBackgroundTrack( "intro", "loop.wav" );
	assert( s_music.thread && activeFile == -1 );
	fsOffline = qtrue; // no handle or qpath lookup after staging, even at loop/AVI transitions
	dmaPos = 2;
	S_Update_( 10 ); // worker is stalled; the tick must still complete
	assert( !journalCalls && s_music.play.frame == 0 && s_rawend == s_soundtime );
	S_MusicStore( &workerGate, 0 );
	Test_WaitFor( &s_music.written, MUSIC_BLOCKS );

	volume.value = 0;
	S_UpdateBackgroundTrack( qfalse );
	assert( s_rawend == s_soundtime && S_MusicLoad( &s_music.read ) == 0 );
	volume.value = 1;
	start = s_soundtime + MAX_RAW_SAMPLES - 7;
	s_rawend = start;
	S_UpdateBackgroundTrack( qfalse );
	Test_Sample( start, 10 * 256 );
	Test_Sample( start + 1, 10 * 256 );
	Test_Sample( start + 5, 30 * 256 );
	Test_Sample( start + 6, 100 * 256 );
	assert( s_music.play.part == MUSIC_LOOP && s_music.play.frame == 1 );

	start = s_rawend;
	recording = qtrue;
	volume.value = 0.5f;
	S_Update_( 10 );
	assert( s_music.synchronous && !journalCalls && s_paintedtime == s_soundtime );
	Test_Sample( start, -100 * 128 );
	Test_Sample( start + 1, 200 * 128 );
	// Resume live, preserving the capture cursor and refilling in the worker.
	start = s_rawend;
	{
		static const int values[] = { 100, -100, 200 };
		int next = values[s_music.play.frame % ARRAY_LEN( values )];
		recording = qfalse;
		S_UpdateBackgroundTrack( qfalse );
		Test_WaitFor( &s_music.written, MUSIC_BLOCKS );
		s_soundtime += 20;
		S_UpdateBackgroundTrack( qfalse );
		Test_Sample( start, next * 128 );
	}
	S_Base_DisableSounds();
	assert( s_soundMuted && !s_music.active && !s_music.thread && !s_rawend );
	s_soundMuted = qfalse;
	fsOffline = qfalse;
	volume.value = 1;
}

static void Test_JournalAndFallback( void ) {
	int opens, reads;
	S_Base_StartBackgroundTrack( "large.wav", NULL );
	assert( s_music.active && !s_music.thread && s_music.tracks[MUSIC_LOOP].needsFile );
	opens = openCalls;
	reads = readCalls;
	S_UpdateBackgroundTrack( qfalse );
	assert( openCalls == opens && readCalls == reads );
	S_Base_StopBackgroundTrack();

	com_journalDataFile = 12;
	S_Base_StartBackgroundTrack( "large.wav", NULL );
	assert( s_music.synchronous && !s_music.thread );
	// Even when DMA hasn't moved, keep consuming the journal time event.
	dmaPos = 4;
	S_Update_( 10 );
	S_Update_( 10 );
	assert( journalCalls == 2 && activeFile == -1 && s_rawend > s_soundtime );
	Test_Sample( s_soundtime, 100 * 256 );
	com_journalDataFile = FS_INVALID_HANDLE;

	failWorker = qtrue;
	S_Base_StartBackgroundTrack( "loop.wav", NULL );
	assert( s_music.active && !s_music.thread );
	opens = openCalls;
	reads = readCalls;
	S_UpdateBackgroundTrack( qfalse );
	assert( openCalls == opens && readCalls == reads && !s_rawend );
	S_UpdateBackgroundTrack( qtrue );
	assert( s_rawend > s_soundtime );
	failWorker = qfalse;
	S_Base_StopBackgroundTrack();
}

static int Test_ReadError( snd_stream_t *stream, int bytes, void *out ) {
	(void)stream; (void)bytes; (void)out;
	return -1;
}

static void Test_ErrorsAndShutdown( void ) {
	snd_codec_t failingCodec = wav_codec;
	S_Base_StartBackgroundTrack( "bad.wav", NULL );
	assert( !s_music.active && activeFile == -1 );

	S_MusicStore( &workerGate, 1 );
	S_Base_StartBackgroundTrack( "loop.wav", NULL );
	failingCodec.read = Test_ReadError;
	s_music.tracks[MUSIC_LOOP].buffered->codec = &failingCodec;
	S_MusicStore( &workerGate, 0 );
	Test_WaitFor( &s_music.error, 1 );
	fsOffline = qtrue;
	S_UpdateBackgroundTrack( qfalse );
	assert( !S_MusicLoad( &s_music.written ) && s_rawend == s_soundtime );
	S_Base_Shutdown();
	assert( !s_music.thread && !s_music.active && !s_soundStarted );
	fsOffline = qfalse;
}

#ifdef USE_OGG_VORBIS
static void Test_OggPage( ogg_page *page ) {
	int used = assets[4].bytes;
	assert( used + page->header_len + page->body_len <= sizeof( assets[4].data ) );
	memcpy( assets[4].data + used, page->header, page->header_len );
	memcpy( assets[4].data + used + page->header_len, page->body, page->body_len );
	assets[4].length = assets[4].bytes += page->header_len + page->body_len;
}

static void Test_Vorbis( void ) {
	vorbis_info info;
	vorbis_comment comments;
	vorbis_dsp_state dsp;
	vorbis_block block;
	ogg_stream_state ogg;
	ogg_packet headers[3], packet;
	ogg_page page;
	snd_stream_t *snapshot, *file;
	short a[256], b[256];
	float **pcm;
	qboolean needsFile;
	int i;

	vorbis_info_init( &info );
	assert( vorbis_encode_init_vbr( &info, 1, 24000, 0.3f ) == 0 );
	vorbis_comment_init( &comments );
	assert( vorbis_analysis_init( &dsp, &info ) == 0 );
	assert( vorbis_block_init( &dsp, &block ) == 0 );
	assert( ogg_stream_init( &ogg, 23 ) == 0 );
	assert( vorbis_analysis_headerout( &dsp, &comments, &headers[0], &headers[1], &headers[2] ) == 0 );
	for ( i = 0; i < 3; i++ )
		ogg_stream_packetin( &ogg, &headers[i] );
	while ( ogg_stream_flush( &ogg, &page ) )
		Test_OggPage( &page );
	pcm = vorbis_analysis_buffer( &dsp, 3000 );
	memset( pcm[0], 0, 3000 * sizeof( float ) );
	vorbis_analysis_wrote( &dsp, 3000 );
	vorbis_analysis_wrote( &dsp, 0 );
	while ( vorbis_analysis_blockout( &dsp, &block ) == 1 ) {
		vorbis_analysis( &block, NULL );
		vorbis_bitrate_addblock( &block );
		while ( vorbis_bitrate_flushpacket( &dsp, &packet ) )
			ogg_stream_packetin( &ogg, &packet );
	}
	while ( ogg_stream_flush( &ogg, &page ) )
		Test_OggPage( &page );
	ogg_stream_clear( &ogg );
	vorbis_block_clear( &block );
	vorbis_dsp_clear( &dsp );
	vorbis_comment_clear( &comments );
	vorbis_info_clear( &info );

	Com_LockEngine();
	file = S_CodecOpenStream( "zero.ogg" );
	assert( file && S_CodecSeekStream( file, 100 ) );
	assert( S_CodecReadStream( file, sizeof( a ), a ) == sizeof( a ) );
	S_CodecCloseStream( file );
	snapshot = S_CodecOpenBufferedStream( "zero.ogg", MUSIC_SNAPSHOT_BYTES, &needsFile );
	Com_UnlockEngine();
	assert( snapshot && !needsFile && activeFile == -1 );
	fsOffline = qtrue;
	assert( S_CodecSeekStream( snapshot, 100 ) );
	assert( S_CodecReadStream( snapshot, sizeof( b ), b ) == sizeof( b ) );
	assert( !memcmp( a, b, sizeof( a ) ) && S_CodecSeekStream( snapshot, 0 ) );
	for ( i = 0; i < ARRAY_LEN( b ); i++ )
		assert( b[i] == 0 );
	S_CodecCloseStream( snapshot );
	fsOffline = qfalse;

	S_Base_StartBackgroundTrack( "zero.ogg", NULL );
	fsOffline = qtrue;
	Test_WaitFor( &s_music.written, MUSIC_BLOCKS );
	S_UpdateBackgroundTrack( qfalse );
	assert( s_rawend > s_soundtime && !S_MusicLoad( &s_music.error ) );
	S_Base_StopBackgroundTrack();
	fsOffline = qfalse;
}
#endif

int main( void ) {
	static const short intro[] = { 10, 20, 30 }, loop[] = { 100, -100, 200 };
	engineThread = pthread_self();
	s_soundStarted = qtrue;
	dma.speed = 48000;
	dma.channels = 2;
	dma.fullsamples = MAX_RAW_SAMPLES;
	dma.submission_chunk = 1;
	s_mixahead = &mixAhead;
	s_mixOffset = &off;
	Test_Wave( 0, 24000, intro, ARRAY_LEN( intro ) );
	Test_Wave( 1, 48000, loop, ARRAY_LEN( loop ) );
	Test_Wave( 2, 48000, loop, ARRAY_LEN( loop ) );
	assets[2].length = MUSIC_SNAPSHOT_BYTES + 1; // valid WAV followed by unused bytes
	Test_Wave( 3, 48000, loop, ARRAY_LEN( loop ) );
	Test_U32( assets[3].data + 50, 0x7fffffffu ); // data chunk past EOF
	S_CodecInit();
	Test_LiveAndCapture();
	Test_JournalAndFallback();
#ifdef USE_OGG_VORBIS
	Test_Vorbis();
#endif
	Test_ErrorsAndShutdown();
	S_CodecShutdown();
	puts( "PASS: buffered music, capture/journal timing, fallback and shutdown" );
	return 0;
}
