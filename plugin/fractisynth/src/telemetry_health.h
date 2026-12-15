/* Track poll success separately from retained DSP values. All fields are
 * published together under the same lock as the oscillator snapshot. */
#ifndef SYNTHOBS_TELEMETRY_HEALTH_H
#define SYNTHOBS_TELEMETRY_HEALTH_H

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <time.h>

struct synthobs_poll {
	uint64_t received_ns;
	time_t received_utc;
	double expires_utc;
};

static inline struct synthobs_poll synthobs_poll_result(bool accepted, uint64_t now_ns,
							time_t utc, double deadline)
{
	struct synthobs_poll stamp = {0};
	if (accepted && utc > 0 && isfinite(deadline) && deadline >= (double)utc) {
		stamp.received_ns = now_ns;
		stamp.received_utc = utc;
		stamp.expires_utc = deadline;
	}
	return stamp;
}

/* Monotonic timeout bounds stalled polls. Wall time also covers machine sleep
 * and an observation reaching its own age limit between successful polls. */
static inline bool synthobs_poll_current(struct synthobs_poll stamp, uint64_t now_ns,
					time_t utc, unsigned max_gap_s)
{
	return stamp.received_utc > 0 && utc >= stamp.received_utc &&
	       (double)utc <= stamp.expires_utc && difftime(utc, stamp.received_utc) < max_gap_s &&
	       now_ns >= stamp.received_ns && now_ns - stamp.received_ns < max_gap_s * 1000000000ULL;
}

#endif
