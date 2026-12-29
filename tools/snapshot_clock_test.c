/* cc -O2 tools/snapshot_clock_test.c -o build/snapshot_clock_test && build/snapshot_clock_test */
#include "../code/qcommon/q_shared.h"
#include "../code/client/cl_snapshot_clock.h"
#include <assert.h>

static void TestCadence( unsigned local, unsigned server, unsigned interval ) {
	clSnapshotClock_t clock = {0};
	unsigned t, lastLag = 0;
	assert( !clock.valid );
	for ( t = 0; t <= 5000; t += interval ) {
		unsigned lag, snap = server + t;
		int received = (int)(local + t);
		CL_ObserveSnapshotTime( &clock, received, (int)snap, 0 );
		assert( clock.valid );
		lag = snap - (unsigned)CL_SampleSnapshotTime( &clock, received );
		if ( !t )
			assert( !lag );
		assert( lag >= lastLag && lag <= interval + 5 );
		if ( t >= 3000 ) {
			assert( lag == interval + 5 );
			assert( (unsigned)CL_SampleSnapshotTime( &clock, (int)(local + t + interval) ) == snap - 5 );
		}
		lastLag = lag;
	}
}

typedef struct {
	clSnapshotClock_t clock;
	int next, last;
} stream_t;

// Deliver everything received by this frame, using the original packet stamps.
static int Frame( stream_t *stream, int now, int frameMsec ) {
	int sample;
	for ( ;; ) {
		int sent = stream->next, received = sent;
		if ( sent >= 3000 && sent < 3600 )
			received = 3600; // delayed burst
		if ( sent >= 5000 && sent < 9000 )
			received = MIN( sent + 160, 9000 ); // latency step, then drain the queue
		if ( received > now )
			break;
		stream->next += 50;
		if ( sent >= 4000 && sent < 4500 )
			continue; // lost, not delayed
		CL_ObserveSnapshotTime( &stream->clock, received, 10000 + sent, 0 );
	}
	sample = CL_SampleSnapshotTime( &stream->clock, now );
	if ( now )
		assert( abs( sample - stream->last - frameMsec ) <= 1 );
	stream->last = sample;
	return sample;
}

static void TestNetwork( void ) {
	stream_t slow = {0}, fast = {0};
	int now;
	for ( now = 0; now <= 13000; now += 4 ) {
		int sample = Frame( &fast, now, 4 );
		int lag = 10000 + now - sample;
		int sinceChange = now <= 9000 ? now - 5160 : now - 9000;
		int target = now <= 9000 ? 55 + 160 : 55;
		if ( now % 8 == 0 ) {
			int other = Frame( &slow, now, 8 );
			assert( sample == other );
		}
		if ( now >= 3000 && now <= 5160 )
			assert( lag == 55 );
		if ( sinceChange == 800 )
			assert( lag > 55 && lag < 215 );
		if ( sinceChange >= 3500 )
			assert( lag == target );
		else if ( sinceChange >= 3000 )
			assert( abs( lag - target ) <= 1 );
	}
}

// No packets lost. The previous snapshot must cover playback right up
// to the next arrival, even when either transit time or send rate alternates.
static int TestJitter( int jitter, int extraStep ) {
	clSnapshotClock_t clock = {0};
	int i, sent = 0, overruns = 0, peak = 0;
	for ( i = 0; i < 300; i++ ) {
		int before = sent, arrival;
		sent += 50 + (i % 2 ? extraStep : 0);
		arrival = sent + (i % 2 ? jitter : 0);
		if ( i >= 100 ) {
			int ahead = CL_SampleSnapshotTime( &clock, arrival - 1 ) - (10000 + before);
			overruns += ahead > 0;
			peak = MAX( peak, ahead );
		}
		CL_ObserveSnapshotTime( &clock, arrival, 10000 + sent, 0 );
	}
	printf( "jitter %d ms, step 50/%d ms: %d/200 overruns, peak %d ms\n", jitter, 50 + extraStep, overruns, peak );
	return overruns;
}

static void TestReset( void ) {
	clSnapshotClock_t clock = {0};
	int before;
	CL_ObserveSnapshotTime( &clock, 0, 0, 0 );
	assert( clock.valid && CL_SampleSnapshotTime( &clock, 0 ) == 0 );
	CL_ObserveSnapshotTime( &clock, 50, 50, 0 );
	assert( CL_SampleSnapshotTime( &clock, 25 ) == 25 );
	before = CL_SampleSnapshotTime( &clock, 100 );
	assert( before > 50 && before < 100 );
	// Without another packet the active correction ends and playback coasts at 1x.
	assert( CL_SampleSnapshotTime( &clock, 650 ) - CL_SampleSnapshotTime( &clock, 150 ) == 500 );
	CL_ObserveSnapshotTime( &clock, 100, 100, SNAPFLAG_RATE_DELAYED );
	assert( CL_SampleSnapshotTime( &clock, 100 ) == before );

	CL_ObserveSnapshotTime( &clock, 150, 150, SNAPFLAG_SERVERCOUNT );
	assert( CL_SampleSnapshotTime( &clock, 150 ) == 150 );
	assert( CL_SampleSnapshotTime( &clock, 200 ) == 200 );
	CL_ObserveSnapshotTime( &clock, 200, 200, SNAPFLAG_SERVERCOUNT );
	CL_ObserveSnapshotTime( &clock, 250, 10, SNAPFLAG_SERVERCOUNT );
	assert( CL_SampleSnapshotTime( &clock, 250 ) == 10 );
	assert( CL_SampleSnapshotTime( &clock, 300 ) == 60 );
}

int main( void ) {
	TestCadence( 1000, 20000, 50 );
	TestCadence( INT_MAX - 3300u, UINT_MAX - 4100u, 25 );
	TestCadence( UINT_MAX - 3750u, INT_MAX - 3500u, 8 );
	TestNetwork();
	TestReset();
	int late = TestJitter( 20, 0 );
	late += TestJitter( 0, 50 );
	assert( !late );
	puts( "PASS: snapshot cadence, burst, loss, 160 ms step, 125/250 FPS, wrap and reset" );
	return 0;
}
