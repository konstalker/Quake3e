#ifndef CL_SNAPSHOT_CLOCK_H
#define CL_SNAPSHOT_CLOCK_H

// Playback at the last receive stamp, before timeNudge. Carry fractional
// milliseconds between packets so rendering never has to advance the clock.
typedef struct {
	int64_t playbackUs;
	unsigned receivedTime, serverTime;
	int snapFlags, lastInterval, slewUsPerMs;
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
		clock->lastInterval = clock->slewUsPerMs = 0;
	} else {
		int interval, error;
		unsigned target;
		if ( !step )
			return;

		// A single missing packet shouldn't double the interpolation delay.
		interval = clock->lastInterval ? MIN( step, clock->lastInterval ) : step;
		clock->lastInterval = step;
		target = (unsigned)serverTime - (unsigned)interval - 5;

		// Finish the old slope at arrival. A burst at one stamp can replace
		// the target, but can't advance playback more than once.
		clock->playbackUs = CL_SnapshotPlaybackUs( clock, receivedTime );
		error = (int)(target - (unsigned)(clock->playbackUs / 1000));
		// Spread the error over half a second, bounded to 0.9x .. 1.1x.
		clock->slewUsPerMs = 2 * MAX( -50, MIN( error, 50 ) );
	}
	clock->receivedTime = (unsigned)receivedTime;
	clock->serverTime = (unsigned)serverTime;
	clock->snapFlags = snapFlags;
}

#endif
