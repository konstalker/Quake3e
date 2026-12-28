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

#include "q_shared.h"
#include "qcommon.h"
#include "cm_polylib.h"

#if defined(_MSC_VER)
#include <intrin.h>
#define CM_THREAD_LOCAL __declspec(thread)
#else
#define CM_THREAD_LOCAL __thread
#endif

#define	MAX_SUBMODELS			256
#define	BOX_MODEL_HANDLE		255
#define CAPSULE_MODEL_HANDLE	254


/*
 x87 code in fast-math mode often completely ignores size specifiers for local variables and calculates
 intermediates in double/extended precision, apply required fixes under this definition
*/
#define USE_FIXED_PRECISION


#ifdef USE_FIXED_PRECISION
// forced double-precison functions
#define DotProductDP(x,y)		((double)(x)[0]*(y)[0]+(double)(x)[1]*(y)[1]+(double)(x)[2]*(y)[2])
#define VectorSubtractDP(a,b,c)	((c)[0]=(double)((a)[0]-(b)[0]),(c)[1]=(double)((a)[1]-(b)[1]),(c)[2]=(double)((a)[2]-(b)[2]))
#define VectorAddDP(a,b,c)		((c)[0]=(double)((a)[0]+(b)[0]),(c)[1]=(double)((a)[1]+(b)[1]),(c)[2]=(double)((a)[2]+(b)[2]))


static ID_INLINE double DotProductDPf( const float *v1, const float *v2 ) {
	double x[3], y[3];
	VectorCopy( v1, x );
	VectorCopy( v2, y );
	return x[0]*y[0]+x[1]*y[1]+x[2]*y[2];
}


static ID_INLINE void CrossProductDP( const vec3_t v1, const vec3_t v2, vec3_t cross ) {
	double d1[3], d2[3];
	VectorCopy( v1, d1 );
	VectorCopy( v2, d2 );
	cross[0] = d1[1]*d2[2] - d1[2]*d2[1];
	cross[1] = d1[2]*d2[0] - d1[0]*d2[2];
	cross[2] = d1[0]*d2[1] - d1[1]*d2[0];
}

#define CrossProduct_(v1,v2,o) ((o)[0]=(v1)[1]*(v2)[2]-v1[2]*(v2)[1],(o)[1]=(v1)[2]*(v2)[0]-v1[0]*(v2)[2],(o)[2]=(v1)[0]*(v2)[1]-v1[1]*(v2)[0])


static ID_INLINE double VectorNormalizeDP( double *v ) {
	double length = v[0]*v[0] + v[1]*v[1] + v[2]*v[2];
	if ( length ) {
		/* writing it this way allows gcc to recognize that rsqrt can be used */
		const double ilength = 1.0 / sqrt( length );
		/* sqrt(length) = length * (1 / sqrt(length)) */
		length *= ilength;
		v[0] *= ilength;
		v[1] *= ilength;
		v[2] *= ilength;
	}

	return length;
}

#endif // USE_FIXED_PRECISION

typedef struct {
	cplane_t	*plane;
	int			children[2];		// negative numbers are leafs
} cNode_t;

typedef struct {
	int			cluster;
	int			area;

	int			firstLeafBrush;
	int			numLeafBrushes;

	int			firstLeafSurface;
	int			numLeafSurfaces;
} cLeaf_t;


typedef struct {
	cplane_t	*plane;
	int			surfaceFlags;
	int			shaderNum;
} cbrushside_t;

typedef struct {
	int			shaderNum;		// the shader that determined the contents
	int			contents;
	vec3_t		bounds[2];
	int			numsides;
	cbrushside_t	*sides;
} cbrush_t;


typedef struct cmodel_s {
	vec3_t		mins, maxs;
	cLeaf_t		leaf;			// submodels don't reference the main tree
	const cbrush_t *tempBrush;	// the temporary hull isn't part of the BSP
} cmodel_t;


typedef struct {
	cmodel_t	model;
	cbrush_t	brush;
	cbrushside_t sides[6];
	cplane_t	planes[12];
} cmBoxHull_t;


typedef struct {
	int			surfaceFlags;
	int			contents;
	const struct patchCollide_s	*pc;
} cPatch_t;


typedef struct {
	int			floodnum;
	int			floodvalid;
} cArea_t;

typedef struct {
	char		name[MAX_QPATH];

	int			numShaders;
	dshader_t	*shaders;

	int			numBrushSides;
	cbrushside_t *brushsides;

	int			numPlanes;
	cplane_t	*planes;

	int			numNodes;
	cNode_t		*nodes;

	int			numLeafs;
	cLeaf_t		*leafs;

	int			numLeafBrushes;
	int			*leafbrushes;

	int			numLeafSurfaces;
	int			*leafsurfaces;

	int			numSubModels;
	cmodel_t	*cmodels;

	int			numBrushes;
	cbrush_t	*brushes;

	int			numClusters;
	int			clusterBytes;
	byte		*visibility;
	byte		*novis;		// clusterBytes of 0xff

	int			numEntityChars;
	char		*entityString;

	int			numAreas;
	cArea_t		*areas;
	int			*areaPortals;	// [ numAreas*numAreas ] reference counts

	int			numSurfaces;
	cPatch_t	**surfaces;			// non-patches will be NULL

	int			floodvalid;

	unsigned int checksum;
} clipMap_t;


// keep 1/8 unit away to keep the position valid before network snapping
// and to avoid various numeric issues
#define	SURFACE_CLIP_EPSILON	(0.125)

extern	clipMap_t	cm;
extern	uint64_t	cm_mapGeneration;	// advanced only at the map lifetime barrier
extern	int			c_pointcontents;
extern	int			c_traces, c_brush_traces, c_patch_traces;
extern	cvar_t		*cm_noAreas;

static ID_INLINE void CM_AddTraceStat( int *counter, int count ) {
#if defined(_MSC_VER)
	_InterlockedExchangeAdd( (volatile long *)counter, count );
#else
	__atomic_fetch_add( counter, count, __ATOMIC_RELAXED );
#endif
}

// Only world BSP leaves can share references. Keep small queries on the
// stack and spill once to a dense bitset sized by the loaded map.
typedef struct {
	unsigned	key;
	uint32_t	bits;
} cmVisitBlock_t;

typedef struct {
	uint32_t	*dense;
	unsigned	brushWords, numWords;
	unsigned	count;
	cmVisitBlock_t local[64];
} cmVisited_t;

static ID_INLINE void CM_InitVisited( cmVisited_t *visited, qboolean patches ) {
	visited->dense = NULL;
	visited->brushWords = ((unsigned)cm.numBrushes + 31) >> 5;
	visited->numWords = visited->brushWords;
	if ( patches ) {
		visited->numWords += ((unsigned)cm.numSurfaces + 31) >> 5;
	}
	visited->count = 0;
	Com_Memset( visited->local, 0, sizeof( visited->local ) );
}

static ID_INLINE void CM_FreeVisited( cmVisited_t *visited ) {
	if ( visited->dense ) {
		free( visited->dense );
	}
}

void CM_ExpandVisited( cmVisited_t *visited );

static ID_INLINE qboolean CM_AlreadyVisited( cmVisited_t *visited, unsigned index, qboolean patch ) {
	unsigned key;
	uint32_t bit, *bits;
	qboolean already;

	if ( !visited ) {
		return qfalse; // inline models have unique references
	}
	key = (index >> 5) + (patch ? visited->brushWords : 0);
	bit = 1u << (index & 31);

	if ( visited->dense ) {
		bits = &visited->dense[key];
	} else {
		const unsigned mask = ARRAY_LEN( visited->local ) - 1;
		uint32_t hash = key * 0x9e3779b9u;
		unsigned slot = (hash ^ (hash >> 16)) & mask;
		cmVisitBlock_t *block;

		while ( visited->local[slot].bits && visited->local[slot].key != key ) {
			slot = (slot + 1) & mask;
		}
		block = &visited->local[slot];
		bits = &block->bits;
		if ( !block->bits ) {
			if ( visited->count == ARRAY_LEN( visited->local ) / 2 ) {
				CM_ExpandVisited( visited );
				bits = &visited->dense[key];
			} else {
				visited->count++;
				block->key = key;
			}
		}
	}
	already = (*bits & bit) != 0;
	*bits |= bit;
	return already;
}

// cm_test.c

// Used for oriented capsule collision detection
typedef struct
{
	qboolean	use;
	float		radius;
	float		halfheight;
	vec3_t		offset;
} sphere_t;

typedef struct {
	vec3_t		start;
	vec3_t		end;
	vec3_t		size[2];	// size of the box being swept through the model
	vec3_t		offsets[8];	// [signbits][x] = either size[0][x] or size[1][x]
	float		maxOffset;	// longest corner length from origin
	vec3_t		extents;	// greatest of abs(size[0]) and abs(size[1])
	vec3_t		bounds[2];	// enclosing box of start and end surrounding by size
	vec3_t		modelOrigin;// origin of the model tracing through
	int			contents;	// ored contents of the model tracing through
	qboolean	isPoint;	// optimized case
	trace_t		trace;		// returned from trace call
	sphere_t	sphere;		// sphere for oriendted capsule collision
	cmVisited_t *visited;
	unsigned	options;
	int			numBrushTraces, numPatchTraces;
} traceWork_t;

typedef struct leafList_s {
	int		count;
	int		maxcount;
	qboolean	overflowed;
	int		*list;
	cbrush_t **brushList;
	cmVisited_t *visited;
	vec3_t	bounds[2];
	int		lastLeaf;		// for overflows where each leaf can't be stored individually
	void	(*storeLeafs)( struct leafList_s *ll, int nodenum );
} leafList_t;


// The returned brush pointers refer to read-only map storage.
int CM_BoxBrushes( const vec3_t mins, const vec3_t maxs, cbrush_t **list, int listsize );

void CM_StoreLeafs( leafList_t *ll, int nodenum );
void CM_BoxLeafnums_r( leafList_t *ll, int nodenum );
void CM_AngleVectors( const vec3_t angles, vec3_t forward, vec3_t right, vec3_t up );
void CM_FloodAreaConnections( void );

const cmodel_t *CM_ClipHandleToModel( clipHandle_t handle );
void CM_InitBoxHull( cmBoxHull_t *hull );
void CM_SetBoxHullBounds( cmBoxHull_t *hull, const vec3_t mins, const vec3_t maxs );
qboolean CM_BoundsIntersect( const vec3_t mins, const vec3_t maxs, const vec3_t mins2, const vec3_t maxs2 );
qboolean CM_BoundsIntersectPoint( const vec3_t mins, const vec3_t maxs, const vec3_t point );

// cm_patch.c

struct patchCollide_s	*CM_GeneratePatchCollide( int width, int height, vec3_t *points );
void CM_TraceThroughPatchCollide( traceWork_t *tw, const struct patchCollide_s *pc );
qboolean CM_PositionTestInPatchCollide( traceWork_t *tw, const struct patchCollide_s *pc );
void CM_ClearLevelPatches( void );
