#ifndef CL_SNAPSHOT_CLOCK_H
#define CL_SNAPSHOT_CLOCK_H

// Playback at the last receive stamp, before timeNudge. Carry fractional
// milliseconds between packets so rendering never has to advance the clock.
typedef struct {
	int64_t playbackUs;
	unsigned receivedTime, serverTime;
	int snapFlags, slewUsPerMs;
	unsigned coverage[6];
	unsigned samples, next;
	qboolean valid;
} clSnapshotClock_t;

static ID_INLINE int64_t CL_SnapshotPlaybackUs( const clSnapshotClock_t *clock, int localTime ) {
	int elapsed = (int)((unsigned)localTime - clock->receivedTime);
	// Don't apply a new correction to an earlier frame, or keep steering
	// indefinitely on a stale observation during packet loss.
	int slewTime = MAX( 0, MIN( elapsed, 100 ) );
	return clock->playbackUs + (int64_t)elapsed * 1000 + slewTime * clock->slewUsPerMs;
}

static ID_INLINE int CL_SampleSnapshotTime( const clSnapshotClock_t *clock, int localTime ) {
	if ( !clock->valid )
		return 0;
	return (int)(unsigned)(CL_SnapshotPlaybackUs( clock, localTime ) / 1000);
}

static ID_INLINE void CL_ObserveSnapshotTime( clSnapshotClock_t *clock, int receivedTime, int serverTime, int snapFlags ) {
	int step = (int)((unsigned)serverTime - clock->serverTime);
	if ( !clock->valid || step < 0 || ((snapFlags ^ clock->snapFlags) & SNAPFLAG_SERVERCOUNT) ) {
		clock->valid = qtrue;
		clock->playbackUs = (int64_t)(unsigned)serverTime * 1000;
		clock->samples = clock->next = clock->slewUsPerMs = 0;
	} else {
		unsigned phase, i;
		int lowest = INT_MAX, second = INT_MAX, error;
		if ( !step )
			return;

		// At arrival, the previous snapshot is the last one playback could
		// have used. Its offset from local time measures the buffer needed
		// for both uneven server ticks and transit jitter. Count a burst at
		// one timestamp only once, then use its newest snapshot as the base.
		if ( clock->receivedTime == (unsigned)receivedTime ) {
			clock->serverTime = (unsigned)serverTime;
			return;
		}
		clock->coverage[clock->next] = clock->serverTime - (unsigned)receivedTime;
		clock->next = (clock->next + 1) % ARRAY_LEN( clock->coverage );
		if ( clock->samples < ARRAY_LEN( clock->coverage ) )
			clock->samples++;

		// Ignore the worst isolated loss, not recurring long intervals.
		// Compare signed differences relative to playback across clock wrap.
		clock->playbackUs = CL_SnapshotPlaybackUs( clock, receivedTime );
		phase = (unsigned)(clock->playbackUs / 1000) - (unsigned)receivedTime;
		for ( i = 0; i < clock->samples; i++ ) {
			int offset = (int)(clock->coverage[i] - phase - 5u);
			if ( offset < lowest ) {
				second = lowest;
				lowest = offset;
			} else if ( offset < second ) {
				second = offset;
			}
		}
		error = clock->samples > 1 ? second : lowest;
		// Spread the error over half a second, bounded to 0.9x .. 1.1x.
		clock->slewUsPerMs = 2 * MAX( -50, MIN( error, 50 ) );
	}
	clock->receivedTime = (unsigned)receivedTime;
	clock->serverTime = (unsigned)serverTime;
	clock->snapFlags = snapFlags;
}

#endif
