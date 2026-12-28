/* Standalone test, no game data required. From the repository root:
 * mkdir -p build
 * cc -O2 -pthread tools/collision_context_test.c code/qcommon/cm_*.c \
 *   code/qcommon/q_math.c code/qcommon/q_shared.c code/qcommon/md4.c \
 *   -lm -o build/collision_context_test
 * ./build/collision_context_test
 * For MinGW, use the cross compiler and omit -pthread.
 */
#include "../code/qcommon/cm_local.h"
#include <stdatomic.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <pthread.h>
#include <sched.h>
#endif

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "line %d: %s\n", __LINE__, #x); abort(); } } while (0)

enum { THREADS = 8, REPEATS = 512, BRUSH_REFS = 33, PATCH_INDEX = 64 };
static const char mapName[] = "maps/collision_context.bsp";
static const vec3_t patchStart = { 0, 40, 20 }, patchEnd = { 0, 40, -12 };

// Both leaves reference the same brushes and patch. The brush indices fill 33
// distinct bitset words, and adding a patch to the first leaf forces a spill.
static struct {
	dheader_t header;
	dshader_t shaders[2];
	dplane_t planes[14];
	dnode_t node;
	dleaf_t leaves[2];
	int leafBrushes[BRUSH_REFS], leafSurface;
	dmodel_t models[2];
	dbrush_t brushes[32 * (BRUSH_REFS - 1) + 1];
	dbrushside_t sides[6];
	dsurface_t surfaces[PATCH_INDEX + 1];
	drawVert_t verts[9];
} bsp;

static void BuildMap( void ) {
	int i;
	bsp.header.ident = BSP_IDENT;
	bsp.header.version = BSP_VERSION;
#define LUMP(n, f) bsp.header.lumps[n] = (lump_t){ (byte *)&bsp.f - (byte *)&bsp, sizeof(bsp.f) }
	LUMP( LUMP_SHADERS, shaders );
	LUMP( LUMP_PLANES, planes );
	LUMP( LUMP_NODES, node );
	LUMP( LUMP_LEAFS, leaves );
	LUMP( LUMP_LEAFBRUSHES, leafBrushes );
	LUMP( LUMP_LEAFSURFACES, leafSurface );
	LUMP( LUMP_MODELS, models );
	LUMP( LUMP_BRUSHES, brushes );
	LUMP( LUMP_BRUSHSIDES, sides );
	LUMP( LUMP_SURFACES, surfaces );
	LUMP( LUMP_DRAWVERTS, verts );
#undef LUMP
	bsp.shaders[0].contentFlags = CONTENTS_SOLID;
	bsp.shaders[0].surfaceFlags = SURF_METALSTEPS;
	bsp.shaders[1].contentFlags = CONTENTS_PLAYERCLIP;
	bsp.shaders[1].surfaceFlags = SURF_SLICK;

	bsp.planes[0].normal[0] = 1;
	bsp.planes[1].normal[0] = -1;
	bsp.node.children[0] = -1;
	bsp.node.children[1] = -2;
	for ( i = 0; i < 2; i++ ) {
		bsp.leaves[i].cluster = bsp.leaves[i].area = i;
		bsp.leaves[i].numLeafBrushes = BRUSH_REFS - (i == 0);
		bsp.leaves[i].numLeafSurfaces = 1;
	}
	for ( i = 0; i < BRUSH_REFS; i++ ) {
		bsp.leafBrushes[i] = 32 * i;
	}
	bsp.leafSurface = PATCH_INDEX;
	for ( i = 0; i < ARRAY_LEN( bsp.brushes ); i++ ) {
		bsp.brushes[i].numSides = ARRAY_LEN( bsp.sides );
	}
	for ( i = 0; i < ARRAY_LEN( bsp.sides ); i++ ) {
		int p = 2 + i * 2;
		bsp.sides[i].planeNum = p;
		bsp.planes[p].normal[i >> 1] = (i & 1) ? 1 : -1;
		bsp.planes[p].dist = i < 4 ? 8 : 4;
		bsp.planes[p + 1].normal[i >> 1] = -bsp.planes[p].normal[i >> 1];
		bsp.planes[p + 1].dist = -bsp.planes[p].dist;
	}
	VectorSet( bsp.models[1].mins, -8, -8, -4 );
	VectorSet( bsp.models[1].maxs, 8, 8, 4 );
	bsp.models[1].numBrushes = 1;

	bsp.surfaces[PATCH_INDEX].surfaceType = MST_PATCH;
	bsp.surfaces[PATCH_INDEX].shaderNum = 1;
	bsp.surfaces[PATCH_INDEX].patchWidth = bsp.surfaces[PATCH_INDEX].patchHeight = 3;
	for ( i = 0; i < 9; i++ ) {
		VectorSet( bsp.verts[i].xyz, (i % 3 - 1) * 14, 30 + i / 3 * 10, 6 );
	}
}

// The only engine services used here are main/debug-owner stubs. Queries
// cannot use them. The arena preserves the hunk's contiguous submodel data.
static CM_THREAD_LOCAL int engineOwner, polygons;
static union { max_align_t align; byte bytes[128 * 1024]; } hunk;
static size_t hunkUsed;
static struct {
	const char *name;
	cvar_t value;
} cvars[] = {
	{ "cm_noAreas", { .integer = 0 } },
	{ "cm_noCurves", { .integer = 0 } },
	{ "cm_playerCurveClip", { .integer = 1 } },
	{ "r_debugSurfaceUpdate", { .integer = 1 } },
	{ "r_debugSurface", { .integer = 1 } },
	{ "cm_debugSize", { .value = 2 } }
};

cvar_t *Cvar_Get( const char *name, const char *value, int flags ) {
	int i;
	(void)value;
	(void)flags;
	CHECK( engineOwner );
	for ( i = 0; i < ARRAY_LEN( cvars ); i++ ) {
		if ( !strcmp( name, cvars[i].name ) ) {
			return &cvars[i].value;
		}
	}
	abort();
}

void Cvar_SetDescription( cvar_t *var, const char *description ) {
	(void)var;
	(void)description;
	CHECK( engineOwner );
}

int FS_ReadFile( const char *path, void **buffer ) {
	CHECK( engineOwner && !strcmp( path, mapName ) );
	*buffer = &bsp;
	return sizeof( bsp );
}

void *Hunk_Alloc( size_t size, ha_pref pref ) {
	void *ptr = hunk.bytes + hunkUsed;
	(void)pref;
	CHECK( engineOwner && size <= sizeof( hunk.bytes ) - hunkUsed );
	hunkUsed += PAD( size, 16 );
	return memset( ptr, 0, size );
}

void *Z_Malloc( size_t size ) {
	void *ptr;
	CHECK( engineOwner );
	ptr = calloc( 1, size );
	CHECK( ptr );
	return ptr;
}

void Z_Free( void *ptr ) { CHECK( engineOwner ); free( ptr ); }
void *Hunk_AllocateTempMemory( size_t size ) { return Z_Malloc( size ); }
void Hunk_FreeTempMemory( void *ptr ) { Z_Free( ptr ); }
void QDECL Com_Printf( const char *msg, ... ) { (void)msg; CHECK( engineOwner ); }
void QDECL Com_DPrintf( const char *msg, ... ) { (void)msg; CHECK( engineOwner ); }
void BotDrawDebugPolygons( void (*drawPoly)(int, int, float *), int value ) {
	(void)drawPoly;
	(void)value;
	CHECK( engineOwner );
}

void QDECL Com_Error( errorParm_t code, const char *msg, ... ) {
	va_list args;
	(void)code;
	va_start( args, msg );
	vfprintf( stderr, msg, args );
	va_end( args );
	fputc( '\n', stderr );
	abort();
}

static void CountPolygon( int color, int points, float *xyz ) {
	CHECK( points >= 3 && xyz );
	polygons += color == 4;
}

static void CheckBounds( clipHandle_t handle, const vec3_t mins, const vec3_t maxs ) {
	vec3_t gotMins, gotMaxs;
	CM_ModelBounds( handle, gotMins, gotMaxs );
	CHECK( VectorCompare( gotMins, mins ) && VectorCompare( gotMaxs, maxs ) );
}

enum { WORLD, POSITION, PATCH_POINT, PATCH_CAPSULE, PATCH_POSITION, INLINE,
       BOX, BOX_VS_CAPSULE, BOX_IN_CAPSULE, CAPSULE_VS_CAPSULE, NUM_TRACES };
static trace_t expected[THREADS][NUM_TRACES];
static unsigned snapshot;
static atomic_int phase, parked;

static void Sample( int id, unsigned options, trace_t *out ) {
	const vec3_t start = { 0, 0, 20 + id }, end = { 0, 0, -12 - id };
	const vec3_t patchPos = { 0, 40, 6 }, mins = { -1, -1, -2 }, maxs = { 1, 1, 2 };
	const vec3_t origin = { 4, 8, 0 }, angles = { id * 3 + 5, id * 17 + 3, id * 7 };
	const vec3_t inlineStart = { 4, 8, 20 + id }, inlineEnd = { 4, 8, -12 - id };
	const vec3_t from = { -40, 0, 0 }, to = { 32, 0, 0 };
	const vec3_t tempMins = { -3 - id, -3 - id, -13 }, tempMaxs = { 3 + id, 3 + id, 13 };
	cbrush_t *brushes[BRUSH_REFS];
	clipHandle_t handle;

	CM_BoxTraceWithOptions( &out[WORLD], start, end, NULL, NULL, 0, CONTENTS_SOLID, qfalse, options );
	CM_BoxTraceWithOptions( &out[POSITION], vec3_origin, vec3_origin, mins, maxs, 0, CONTENTS_SOLID, qtrue, options );
	CM_BoxTraceWithOptions( &out[PATCH_POINT], patchStart, patchEnd, NULL, NULL, 0, CONTENTS_PLAYERCLIP, qfalse, options );
	CM_BoxTraceWithOptions( &out[PATCH_CAPSULE], patchStart, patchEnd, mins, maxs, 0, CONTENTS_PLAYERCLIP, qtrue, options );
	CM_BoxTraceWithOptions( &out[PATCH_POSITION], patchPos, patchPos, mins, maxs, 0, CONTENTS_PLAYERCLIP, qfalse, options );
	CM_TransformedBoxTraceWithOptions( &out[INLINE], inlineStart, inlineEnd, mins, maxs, CM_InlineModel( 1 ),
									 CONTENTS_SOLID, origin, angles, qtrue, options );
	CHECK( CM_TransformedPointContents( origin, CM_InlineModel( 1 ), origin, angles ) == CONTENTS_SOLID );
	CHECK( CM_PointContents( vec3_origin, 0 ) == CONTENTS_SOLID );
	CHECK( CM_BoxBrushes( mins, maxs, brushes, ARRAY_LEN( brushes ) ) == BRUSH_REFS );
	for ( int i = 0; i < BRUSH_REFS; i++ ) {
		CHECK( brushes[i] == &cm.brushes[32 * i] );
	}

	handle = CM_TempBoxModel( tempMins, tempMaxs, qfalse );
	CM_BoxTraceWithOptions( &out[BOX], from, to, NULL, NULL, handle, CONTENTS_BODY, qfalse, options );
	CHECK( CM_PointContents( vec3_origin, handle ) == CONTENTS_BODY );
	handle = CM_TempBoxModel( tempMins, tempMaxs, qtrue );
	CM_BoxTraceWithOptions( &out[BOX_VS_CAPSULE], from, to, mins, maxs, handle, CONTENTS_BODY, qfalse, options );
	CM_BoxTraceWithOptions( &out[BOX_IN_CAPSULE], vec3_origin, vec3_origin, mins, maxs, handle, CONTENTS_BODY, qfalse, options );
	CheckBounds( handle, tempMins, tempMaxs );
	CM_BoxTraceWithOptions( &out[CAPSULE_VS_CAPSULE], from, to, mins, maxs, handle, CONTENTS_BODY, qtrue, options );
}

#ifdef _WIN32
#define THREAD_RESULT DWORD WINAPI
#define TestYield() SwitchToThread()
#else
#define THREAD_RESULT void *
#define TestYield() sched_yield()
#endif

static THREAD_RESULT Worker( void *arg ) {
	int id = *(int *)arg;
	trace_t actual[NUM_TRACES];

	while ( atomic_load( &phase ) == 0 ) {
		TestYield();
	}
	for ( int i = 0; i < REPEATS; i++ ) {
		Sample( id, snapshot, actual );
		for ( int t = 0; t < NUM_TRACES; t++ ) {
			if ( memcmp( &actual[t], &expected[id][t], sizeof( trace_t ) ) ) {
				fprintf( stderr, "trace %d differs on worker %d, iteration %d\n", t, id, i );
				abort();
			}
		}
	}
	if ( id == 0 ) {
		engineOwner = 1; // sole debug owner at this point
		CM_DrawDebugSurface( CountPolygon );
		CHECK( polygons > 0 );
	}
	atomic_fetch_add( &parked, 1 );
	while ( atomic_load( &phase ) == 1 ) {
		TestYield();
	}
	// Inspect the lazy reset directly; a caller must rebuild old handles.
	CheckBounds( BOX_MODEL_HANDLE, vec3_origin, vec3_origin );
	if ( id == 0 ) {
		polygons = 0;
		CM_DrawDebugSurface( CountPolygon );
		CHECK( polygons == 0 );
	}
	CM_BoxTraceWithOptions( &actual[0], patchStart, patchEnd, NULL, NULL, 0, CONTENTS_PLAYERCLIP, qfalse, snapshot );
	CHECK( actual[0].contents == CONTENTS_PLAYERCLIP && actual[0].plane.dist == 10 );
	return 0;
}

static void ReadStats( int stats[4] ) {
	CM_TakeTraceStats( &stats[0], &stats[1], &stats[2], &stats[3] );
}

int main( void ) {
#ifdef _WIN32
	HANDLE threads[THREADS];
#else
	pthread_t threads[THREADS];
#endif
	int ids[THREADS], serial[4], parallel[4], checksum, cached;
	trace_t trace;
	vec3_t start = { 0, 0, 20 }, end = { 0, 0, -12 };
	const vec3_t tempMins = { -4, -5, -6 }, tempMaxs = { 4, 5, 6 };
	cvar_t *playerCurveClip;
	clipHandle_t handle;

	engineOwner = 1;
	BuildMap();
	CHECK( CM_LoadMap( mapName, qfalse, &checksum ) );
	handle = CM_TempBoxModel( tempMins, tempMaxs, qfalse );
	CHECK( !CM_LoadMap( mapName, qtrue, &cached ) && checksum == cached );
	CheckBounds( handle, tempMins, tempMaxs );
	CHECK( !CM_AreasConnected( 0, 1 ) );
	CM_AdjustAreaPortalState( 0, 1, qtrue );
	CHECK( CM_AreasConnected( 0, 1 ) );
	CM_AdjustAreaPortalState( 0, 1, qfalse );

	snapshot = CM_GetTraceOptions();
	CM_BoxTrace( &trace, start, end, NULL, NULL, 0, CONTENTS_SOLID | CONTENTS_PLAYERCLIP, qfalse );
	CHECK( trace.fraction == 15.875f / 32 && trace.contents == CONTENTS_SOLID && trace.surfaceFlags == SURF_METALSTEPS );
	ReadStats( serial );
	CHECK( serial[0] == 1 && serial[1] == BRUSH_REFS && serial[2] == 1 && serial[3] == 0 );
	playerCurveClip = Cvar_Get( "cm_playerCurveClip", "1", 0 );
	playerCurveClip->integer = 0;
	CM_BoxTrace( &trace, patchStart, patchEnd, NULL, NULL, 0, CONTENTS_PLAYERCLIP, qfalse );
	CHECK( trace.fraction == 1 );
	CM_BoxTraceWithOptions( &trace, patchStart, patchEnd, tempMins, tempMaxs, 0, CONTENTS_PLAYERCLIP, qfalse, 0 );
	CHECK( trace.fraction == 1 );
	ReadStats( serial );

	for ( int i = 0; i < THREADS; i++ ) {
		Sample( i, snapshot & ~CM_TRACE_DEBUG_FACETS, expected[i] );
		CHECK( expected[i][POSITION].allsolid && expected[i][PATCH_POSITION].allsolid );
		CHECK( expected[i][PATCH_POINT].plane.dist == 6 && expected[i][PATCH_POINT].surfaceFlags == SURF_SLICK );
		CHECK( expected[i][PATCH_CAPSULE].fraction < 1 && expected[i][INLINE].fraction < 1 );
		CHECK( expected[i][BOX].fraction < 1 && expected[i][BOX_IN_CAPSULE].allsolid );
		CHECK( expected[i][BOX_VS_CAPSULE].fraction < 1 && expected[i][CAPSULE_VS_CAPSULE].fraction < 1 );
	}
	ReadStats( serial );

	for ( int i = 0; i < THREADS; i++ ) {
		ids[i] = i;
#ifdef _WIN32
		threads[i] = CreateThread( NULL, 0, Worker, &ids[i], 0, NULL );
		CHECK( threads[i] );
#else
		CHECK( !pthread_create( &threads[i], NULL, Worker, &ids[i] ) );
#endif
	}
	atomic_store( &phase, 1 );
	while ( atomic_load( &parked ) != THREADS ) {
		TestYield();
	}
	ReadStats( parallel );
	for ( int i = 0; i < 4; i++ ) {
		CHECK( parallel[i] == serial[i] * REPEATS );
	}
	CM_DrawDebugSurface( CountPolygon );
	CHECK( polygons == 0 ); // no worker has published its debug hit on main

	CM_ClearMap();
	hunkUsed = 0;
	CHECK( CM_BoxBrushes( tempMins, tempMaxs, NULL, 0 ) == 0 );
	for ( int i = 0; i < 9; i++ ) {
		bsp.verts[i].xyz[2] = 10;
	}
	CHECK( CM_LoadMap( mapName, qfalse, &cached ) && checksum != cached );
	atomic_store( &phase, 2 );
	for ( int i = 0; i < THREADS; i++ ) {
#ifdef _WIN32
		CHECK( WaitForSingleObject( threads[i], INFINITE ) == WAIT_OBJECT_0 );
		CloseHandle( threads[i] );
#else
		CHECK( !pthread_join( threads[i], NULL ) );
#endif
	}
	CM_ClearMap();
	printf( "PASS: %d parallel traces match serial results; dedup, TLS hull/debug and map reload verified\n",
			THREADS * REPEATS * NUM_TRACES );
	return 0;
}
