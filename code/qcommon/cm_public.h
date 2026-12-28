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

#include "qfiles.h"


// Main thread only: load/clear and hunk reuse require all map readers to
// quiesce. A cached client load of the same server map doesn't invalidate it.
void		*CM_LoadMap( const char *name, qboolean clientload, int *checksum );
void		CM_ClearMap( void );
clipHandle_t CM_InlineModel( int index );		// 0 = world, 1 + are bmodels
// Temporary handles alias one slot per thread. Use a handle on the creating
// thread before its next CM_TempBoxModel call or any map lifetime change.
clipHandle_t CM_TempBoxModel( const vec3_t mins, const vec3_t maxs, int capsule );

void		CM_ModelBounds( clipHandle_t model, vec3_t mins, vec3_t maxs );

int			CM_NumClusters (void);
int			CM_NumInlineModels( void );
// Returned map storage is read-only and valid only while the map is pinned.
char		*CM_EntityString (void);

// returns an ORed contents mask
int			CM_PointContents( const vec3_t p, clipHandle_t model );
int			CM_TransformedPointContents( const vec3_t p, clipHandle_t model, const vec3_t origin, const vec3_t angles );

// Legacy trace entry points read live cvars; serialize those reads with cvar writes.
void		CM_BoxTrace( trace_t *results, const vec3_t start, const vec3_t end,
						const vec3_t mins, const vec3_t maxs,
						clipHandle_t model, int brushmask, qboolean capsule );
void		CM_TransformedBoxTrace( trace_t *results, const vec3_t start, const vec3_t end,
						const vec3_t mins, const vec3_t maxs,
						clipHandle_t model, int brushmask,
						const vec3_t origin, const vec3_t angles, qboolean capsule );

#define CM_TRACE_CURVES			(1u << 0)
#define CM_TRACE_POINT_CURVES	(1u << 1)
#define CM_TRACE_DEBUG_FACETS	(1u << 2)

// Capture with cvar writers excluded. Pass the snapshot by value to trace on a
// stable map without reading live cvars. Use valid handles and pin the map for
// the duration of all queries, including any calls to CM_TempBoxModel.
unsigned	CM_GetTraceOptions( void );
void		CM_BoxTraceWithOptions( trace_t *results, const vec3_t start, const vec3_t end,
									const vec3_t mins, const vec3_t maxs,
									clipHandle_t model, int brushmask, qboolean capsule, unsigned options );
void		CM_TransformedBoxTraceWithOptions( trace_t *results, const vec3_t start, const vec3_t end,
									const vec3_t mins, const vec3_t maxs,
									clipHandle_t model, int brushmask, const vec3_t origin,
									const vec3_t angles, qboolean capsule, unsigned options );

// Drain the counters independently; don't read/reset the backing ints directly
// while queries can run concurrently.
void		CM_TakeTraceStats( int *traces, int *brushTraces, int *patchTraces, int *pointContents );

// Returned map storage is read-only and valid only while the map is pinned.
byte		*CM_ClusterPVS (int cluster);

int			CM_PointLeafnum( const vec3_t p );

// only returns non-solid leafs
// overflow if return listsize and if *lastLeaf != list[listsize-1]
int			CM_BoxLeafnums( const vec3_t mins, const vec3_t maxs, int *list,
		 					int listsize, int *lastLeaf );

int			CM_LeafCluster (int leafnum);
int			CM_LeafArea (int leafnum);

// Serialize portal writes with each other and with the flood readers below.
// The readers also need cm_noAreas to be stable.
void		CM_AdjustAreaPortalState( int area1, int area2, qboolean open );
qboolean	CM_AreasConnected( int area1, int area2 );

int			CM_WriteAreaBits( byte *buffer, int area );

// Renderer/debug-owner only, serialized with cvar/zone/bot access. The patch
// overlay uses the last debug hit on the drawing thread in the current map.
void CM_DrawDebugSurface( void (*drawPoly)(int color, int numPoints, float *points) );
