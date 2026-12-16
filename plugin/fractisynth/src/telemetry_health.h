/* Track poll success separately from retained DSP values. All fields are
 * published together under the same lock as the oscillator snapshot. */
#ifndef SYNTHOBS_TELEMETRY_HEALTH_H
#define SYNTHOBS_TELEMETRY_HEALTH_H

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <time.h>

/* CPU panels reuse the uploaded texture across render passes. Check health
 * on every HUD draw so a signed frame can never survive a HOLD transition. */
struct synthobs_panel {
	uint64_t tick;
	uint32_t acquired, wind, flux;
	int feed, metric;
	bool current, wind_current, calibrated, locked, audio, marker;
};

static inline bool synthobs_panel_reusable(struct synthobs_panel a, struct synthobs_panel b)
{
	uint64_t period = b.audio ? 100000000ULL : 500000000ULL;
	return !a.marker && !b.marker && a.tick && b.tick >= a.tick && b.tick - a.tick < period &&
	       a.feed == b.feed && a.metric == b.metric && a.audio == b.audio &&
	       a.current == b.current && a.wind_current == b.wind_current &&
	       a.calibrated == b.calibrated && a.locked == b.locked &&
	       a.acquired == b.acquired && a.wind == b.wind && a.flux == b.flux;
}

struct synthobs_poll {
	uint64_t received_ns;
	time_t received_utc;
	double expires_utc;
};

static inline struct synthobs_poll synthobs_poll_result(bool accepted, uint64_t now_ns,
							time_t utc, double deadline)
{
	struct synthobs_poll stamp = {0};
	if (accepted && utc > 0 && isfinite(deadline) && deadline > (double)utc) {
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
	       (double)utc < stamp.expires_utc && difftime(utc, stamp.received_utc) < max_gap_s &&
	       now_ns >= stamp.received_ns && now_ns - stamp.received_ns < max_gap_s * 1000000000ULL;
}

#endif
