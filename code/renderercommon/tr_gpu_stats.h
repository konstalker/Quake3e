#ifndef TR_GPU_STATS_H
#define TR_GPU_STATS_H

// CPU time inside the driver calls, not GPU execution or scanout time.
typedef struct {
	int64_t total, peak;
	int count;
} gpuWait_t;

typedef struct {
	cvar_t *enabled;
	int modificationCount;
	int64_t start;
#ifdef USE_VULKAN
	gpuWait_t fence, acquire, present;
#else
	gpuWait_t swap;
#endif
} gpuStats_t;

static ID_INLINE void RB_AddGPUWait( gpuWait_t *wait, int64_t usec )
{
	wait->count++;
	wait->total += usec;
	if ( usec > wait->peak )
		wait->peak = usec;
}

typedef char gpuWaitText_t[48];

static ID_INLINE const char *RB_FormatGPUWait( const gpuWait_t *wait, gpuWaitText_t text )
{
	if ( !wait->count )
		return "-";
	Com_sprintf( text, sizeof( gpuWaitText_t ), "%.1f/%.0f", (double)wait->total / wait->count, (double)wait->peak );
	return text;
}

static ID_INLINE void RB_BeginGPUStats( gpuStats_t *stats )
{
	cvar_t *enabled = stats->enabled;
	int64_t now = ri.Microseconds();

	// Discard the old window on re-enable, even if no frames ran while off.
	if ( stats->modificationCount == enabled->modificationCount ) {
		if ( now - stats->start < 1000000 )
			return;
#ifdef USE_VULKAN
		if ( stats->fence.count || stats->acquire.count || stats->present.count ) {
			gpuWaitText_t fence, acquire, present;
			ri.Printf( PRINT_ALL, "GPU wait (us avg/peak): fence %s acquire %s present %s\n",
				RB_FormatGPUWait( &stats->fence, fence ), RB_FormatGPUWait( &stats->acquire, acquire ), RB_FormatGPUWait( &stats->present, present ) );
		}
#else
		if ( stats->swap.count ) {
			gpuWaitText_t swap;
			ri.Printf( PRINT_ALL, "GPU wait (us avg/peak): swap %s\n", RB_FormatGPUWait( &stats->swap, swap ) );
		}
#endif
	}
	Com_Memset( stats, 0, sizeof( *stats ) );
	stats->enabled = enabled;
	stats->modificationCount = enabled->modificationCount;
	stats->start = now;
}

#ifndef USE_VULKAN
static ID_INLINE void RB_GLEndFrame( gpuStats_t *stats )
{
	if ( stats->enabled->integer && Q_stricmp( r_drawBuffer->string, "GL_FRONT" ) ) {
		int64_t start;
		RB_BeginGPUStats( stats );
		start = ri.Microseconds();
		ri.GLimp_EndFrame();
		RB_AddGPUWait( &stats->swap, ri.Microseconds() - start );
	} else {
		ri.GLimp_EndFrame();
	}
}
#endif

#endif
