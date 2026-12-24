/*
 * FractiSynth — the native transducer core for SynthOBS (v1.619.2).
 *
 * A libobs plugin exposing three filters and an interactive console source bound
 * natively to El Gran Sol's Fractal
 * Constant, φ = 1.61803398875f (the Goldilocks Calibration Standard):
 *
 *   - fractisynth_video : intercepts the render loop and scales spatial bounds
 *                          against φ to establish the calibrated harmonic box.
 *   - fractisynth_audio : soft-limits sample buffers along a recursive 1/φ knee
 *                          curve (no harsh clipping; presence without fatigue).
 *
 * The filters and console read a single, process-global Solar Wavefield Oscillator (SWO)
 * calibration struct. A background libcurl thread polls live NOAA SWPC space
 * weather (10.7 cm flux + active sunspot count) and phase-locks the oscillator.
 * The system bans historical/averaged fallbacks: on any telemetry failure the
 * oscillator HOLDS its last verified vector (fail closed).
 *
 * This mirrors the tested Python engine in ../../src/synthobs. The φ literal,
 * the SWO formula, and the fail-closed rule are identical across both.
 *
 * Build: requires the OBS plugin SDK / libobs dev headers + libcurl.
 *   cmake -B build && cmake --build build
 */

#include <obs-module.h>
#include <graphics/graphics.h>
#include <util/threading.h>
#include <util/platform.h>
#include <util/bmem.h>

#include <math.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <time.h>

#include "telemetry_health.h"
#include "text8x8.h"   /* embedded bitmap font + RGBA draw helpers (Telemetry HUD) */
#include "sha256.h"    /* FIPS-180-4 SHA-256 — provenance signature, matches Python */
#include "rtsw_parser.h" /* current NOAA RTSW object feed; standalone-testable mirror */

#ifdef HAVE_CURL
#include <curl/curl.h>
#endif

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE("fractisynth", "en-US")

/* El Gran Sol's golden-ratio layout constant — single source of truth (matches Python PHI). */
#define EGS_PHI 1.61803398875f
#define EGS_INV_PHI 0.61803398875f /* 1/φ — the 61.8% knee fraction */

/* The EGS Fractal Constant / gateway key K_EGS = φ·(λ_reader/λ_Hα) ≈ 2.539427.
 * The dimensionless solar↔hydrogen lock (1030 nm reader / 656.28 nm H-alpha).
 * Distinct from EGS_PHI: φ governs layout, K_EGS governs gateway phase locking.
 * Pinned to the Python synthobs.constants.EGS_GATEWAY_KEY_C_LITERAL by test. */
#define EGS_GATEWAY_KEY 2.53942700f
#define LAMBDA_READER_NM 1030.0f
#define LAMBDA_H_ALPHA_NM 656.28f
#define REFERENCE_SOLAR_WIND_KMS 400.0f
#define CRAB_PULSAR_HZ 29.94f /* cosmic process-scheduler clock (visual breathing) */

/* NOAA SWPC live endpoints consumed by the telemetry thread. */
#define NOAA_F107_URL "https://services.swpc.noaa.gov/json/f107_cm_flux.json"
/* solar_regions.json = one record per numbered region per day; we count the
 * latest day's regions (the true active-region count, ~10), NOT sunspot_report
 * .json's hundreds of per-station observation records. */
#define NOAA_SUNSPOT_URL "https://services.swpc.noaa.gov/json/solar_regions.json"
#define NOAA_SOLARWIND_URL "https://services.swpc.noaa.gov/json/rtsw/rtsw_wind_1m.json"
#define NOAA_XRAY_URL "https://services.swpc.noaa.gov/json/goes/primary/xrays-6-hour.json"
#define NOAA_KP_URL "https://services.swpc.noaa.gov/json/planetary_k_index_1m.json"
#define TELEMETRY_POLL_SECONDS 60
/* Bound every telemetry body at the same 8 MiB ceiling as the Python client. */
#define TELEMETRY_MAX_RESPONSE_BYTES (8 * 1024 * 1024)
/* A minute plasma feed and three daily Penticton readings run on
 * different clocks. Never use the chart horizon to certify current wind. */
#define POLL_TIMEOUT_SECONDS 90
#define WIND_MAX_AGE_SECONDS (10 * 60)
#define FLUX_MAX_AGE_SECONDS (24 * 60 * 60)
#define PLASMA_HISTORY_SECONDS (3 * 60 * 60)
#define REGIONS_MAX_AGE_SECONDS (3 * 24 * 60 * 60)
#define M_TWO_PI 6.28318530717958647692f
#define FCV_FEED_COUNT 7
#define FCV_TAB_CELLS 7.0f
#define FCV_TAB_HEIGHT_FRAC 0.09f
#define FCV_LAYER_RAIL_WIDTH_FRAC 0.07f
#define FCV_MARKER_LIFETIME 4.0f

enum fcv_target_action {
	TargetActionNone = 0,
	TargetActionFeed = 1,
	TargetActionLayerToggle = 2,
	TargetActionMarker = 3,
};

/* ------------------------------------------------------------------ */
/*  Solar Wavefield Oscillator — shared, mutex-guarded calibration core */
/* ------------------------------------------------------------------ */

typedef struct fractisynth_swo {
	float active_f107_flux;     /* current 10.7 cm solar radio flux  */
	int monitored_sunspots;     /* active sunspot regions on the disk */
	float system_phase_vector;  /* foundational output coefficient    */
	bool is_calibrated;         /* false until first valid lock        */
	/* EGS gateway (phase) plane — locked from live solar wind. */
	float solar_wind_kms;       /* live bulk solar-wind speed (km/s)   */
	float lock_strength;        /* |cos(wind phase bias)| ∈ [0,1]      */
	float wind_phase;           /* gateway phase bias (radians)        */
	bool gateway_locked;        /* false until first valid wind lock   */
	double flux_at, regions_at, wind_at; /* UTC observations, retained with their values */
	struct synthobs_poll wind_poll;
} fractisynth_swo_t;

static fractisynth_swo_t g_swo = {.system_phase_vector = 0.0f};
static struct synthobs_poll g_primary_poll;
static pthread_mutex_t g_swo_mutex = PTHREAD_MUTEX_INITIALIZER;
static atomic_int g_console_theme = 0; /* exported to the Qt dock; default Observatory */

typedef struct fractisynth_audio_envelope {
	float rms;        /* post-limiter root mean square */
	float peak;       /* post-limiter peak magnitude */
	float reactivity; /* φ-scaled RMS/threshold, clamped to [0,1] */
	bool has_audio;
	uint64_t updated_ns; /* os_gettime_ns() of the last filter update */
} fractisynth_audio_envelope_t;

/* When a source stops feeding the filter (media ends, scene switch, source
 * removed) OBS simply stops calling filter_audio — it never delivers a final
 * "silence" buffer — so the last envelope would otherwise stick lit forever.
 * Reads older than this hold window are treated as silence, giving the meter
 * proper release ballistics and a truthful idle state. */
#define AUDIO_ENVELOPE_HOLD_NS 200000000ULL /* 200 ms */

static fractisynth_audio_envelope_t g_audio = {0.0f, 0.0f, 0.0f, false, 0};
static pthread_mutex_t g_audio_mutex = PTHREAD_MUTEX_INITIALIZER;

/* ------------------------------------------------------------------ */
/*  Telemetry history ring buffer (mirrors src/synthobs/history.py)    */
/*  Feeds the Telemetry HUD waveform sparklines.                       */
/* ------------------------------------------------------------------ */
#define HIST_CAP 128
typedef struct {
	float flux[HIST_CAP];
	float wind[HIST_CAP];
	float lock[HIST_CAP];
	float phase[HIST_CAP];
	int head;  /* next write slot */
	int count; /* number of valid samples (<= HIST_CAP) */
} fractisynth_history_t;
static fractisynth_history_t g_hist = {0};
static pthread_mutex_t g_hist_mutex = PTHREAD_MUTEX_INITIALIZER;

static void history_append(float flux, float wind, float lock, float phase)
{
	pthread_mutex_lock(&g_hist_mutex);
	g_hist.flux[g_hist.head] = flux;
	g_hist.wind[g_hist.head] = wind;
	g_hist.lock[g_hist.head] = lock;
	g_hist.phase[g_hist.head] = phase;
	g_hist.head = (g_hist.head + 1) % HIST_CAP;
	if (g_hist.count < HIST_CAP)
		g_hist.count++;
	pthread_mutex_unlock(&g_hist_mutex);
}

/* Copy the recent samples of one field (0 flux,1 wind,2 lock,3 phase) into out[]
 * in chronological order; returns the count. */
static int history_series(int field, float *out, int max)
{
	pthread_mutex_lock(&g_hist_mutex);
	int n = g_hist.count;
	if (n > max)
		n = max;
	int first = (g_hist.head - n + HIST_CAP * 2) % HIST_CAP;
	for (int i = 0; i < n; i++) {
		int idx = (first + i) % HIST_CAP;
		out[i] = field == 0 ? g_hist.flux[idx]
			 : field == 1 ? g_hist.wind[idx]
			 : field == 2 ? g_hist.lock[idx]
				      : g_hist.phase[idx];
	}
	pthread_mutex_unlock(&g_hist_mutex);
	return n;
}

/* ------------------------------------------------------------------ */
/*  Live NOAA time-series store (real 1-min cadence) for realtime      */
/*  solar-data graphs. Populated from the live NOAA RTSW wind feed.     */
/* ------------------------------------------------------------------ */
#define SERIES_MAX 256
enum { SER_WIND = 0, SER_DENS = 1, SER_TEMP = 2, SER_XRAY = 3, SER_KP = 4, SER_COUNT = 5 };
typedef struct {
	float v[SERIES_MAX];
	int n;
} fractisynth_series_t;
static fractisynth_series_t g_series[SER_COUNT];
static pthread_mutex_t g_series_mutex = PTHREAD_MUTEX_INITIALIZER;

static void series_store(int idx, const float *vals, int n)
{
	if (idx < 0 || idx >= SER_COUNT || n <= 0)
		return;
	if (n > SERIES_MAX) {
		vals += (n - SERIES_MAX); /* keep the most recent */
		n = SERIES_MAX;
	}
	pthread_mutex_lock(&g_series_mutex);
	for (int i = 0; i < n; i++)
		g_series[idx].v[i] = vals[i];
	g_series[idx].n = n;
	pthread_mutex_unlock(&g_series_mutex);
}

/* Copy the most-recent <=max samples of a series in chronological order. */
static int series_get(int idx, float *out, int max)
{
	if (idx < 0 || idx >= SER_COUNT)
		return 0;
	pthread_mutex_lock(&g_series_mutex);
	int n = g_series[idx].n;
	if (n > max)
		n = max;
	int off = g_series[idx].n - n;
	for (int i = 0; i < n; i++)
		out[i] = g_series[idx].v[off + i];
	pthread_mutex_unlock(&g_series_mutex);
	return n;
}

/*
 * Calibrate the software matrix exclusively from current telemetry. Fails
 * closed: non-positive flux or spots leaves the last good vector untouched.
 * Returns true on a successful (re)lock.
 */
static bool synchronize_swo_calibration(fractisynth_swo_t *swo, float current_flux,
					int active_spots)
{
	/* ENFORCEMENT: block stale, default, zeroed, or non-finite indicators. */
	if (!isfinite(current_flux) || current_flux <= 0.0f || active_spots <= 0) {
		swo->is_calibrated = false;
		return false; /* escape to Hold Pattern — vector unchanged */
	}

	float vector = (current_flux / (float)active_spots) * EGS_PHI;
	if (!isfinite(vector) || vector <= 0.0f) {
		swo->is_calibrated = false;
		return false;
	}

	swo->active_f107_flux = current_flux;
	swo->monitored_sunspots = active_spots;
	swo->system_phase_vector = vector;
	swo->is_calibrated = true;
	return true;
}

/*
 * Lock the EGS gateway phase plane from a live solar-wind reading. Fail-closed:
 * a non-positive/non-finite wind leaves the last gateway lock untouched.
 *   phase_bias = (2π · wind/REF · K_EGS) mod 2π ;  lock = |cos(phase_bias)|
 * Independent of the amplitude (flux/spots) calibration above.
 */
static bool synchronize_gateway_lock(fractisynth_swo_t *swo, float solar_wind_kms)
{
	if (!isfinite(solar_wind_kms) || solar_wind_kms <= 0.0f)
		return false; /* Hold State — gateway lock unchanged */

	float norm = solar_wind_kms / REFERENCE_SOLAR_WIND_KMS;
	float phase = fmodf(M_TWO_PI * norm * EGS_GATEWAY_KEY, M_TWO_PI);
	if (phase < 0.0f)
		phase += M_TWO_PI;
	swo->solar_wind_kms = solar_wind_kms;
	swo->wind_phase = phase;
	swo->lock_strength = fabsf(cosf(phase));
	swo->gateway_locked = true;
	return true;
}

/* Writer holds g_swo_mutex. A bad plane must leave its prior DSP values
 * intact. The current badge requires two successes from this same poll. */
static struct synthobs_poll update_primary_poll(fractisynth_swo_t *swo, float flux, int spots,
						float wind, double flux_at, double regions_at,
						double wind_at, uint64_t now_ns, time_t utc)
{
	fractisynth_swo_t next = *swo;
	/* Time can cross an observation deadline during another blocking fetch. */
	bool amplitude = utc > 0 && isfinite(flux_at) && isfinite(regions_at) &&
			 flux_at > 0 && regions_at > 0 && flux_at <= utc && regions_at <= utc &&
			 flux_at >= swo->flux_at && regions_at >= swo->regions_at &&
			 utc - flux_at < FLUX_MAX_AGE_SECONDS &&
			 utc - regions_at < REGIONS_MAX_AGE_SECONDS &&
			 synchronize_swo_calibration(&next, flux, spots);
	if (amplitude) {
		next.flux_at = flux_at;
		next.regions_at = regions_at;
		*swo = next;
	}
	bool gateway = utc > 0 && isfinite(wind_at) && wind_at > 0 && wind_at <= utc &&
		       wind_at >= swo->wind_at && utc - wind_at < WIND_MAX_AGE_SECONDS &&
		       wind >= 0.1f && wind < 10000.0f && synchronize_gateway_lock(swo, wind);
	if (gateway)
		swo->wind_at = wind_at;
	double wind_deadline = wind_at + WIND_MAX_AGE_SECONDS;
	swo->wind_poll = synthobs_poll_result(gateway, now_ns, utc, wind_deadline);
	double deadline = fmin(wind_deadline, fmin(flux_at + FLUX_MAX_AGE_SECONDS,
						 regions_at + REGIONS_MAX_AGE_SECONDS));
	return synthobs_poll_result(amplitude && gateway, now_ns, utc, deadline);
}

/* Thread-safe read of the current phase vector (last verified value). */
static float swo_phase_vector(void)
{
	float v;
	pthread_mutex_lock(&g_swo_mutex);
	v = g_swo.system_phase_vector;
	pthread_mutex_unlock(&g_swo_mutex);
	return v;
}

/*
 * Thread-safe read of BOTH the phase vector and the calibration flag in one
 * locked snapshot. Consumers MUST gate modulation on the returned bool — the
 * fail-closed contract ("no calibration ⇒ no modulation") is enforced here on
 * the reader side, not merely promised by the writer. Returns is_calibrated;
 * *out_vector receives the last verified vector.
 */
static bool swo_read(float *out_vector)
{
	bool calibrated;
	pthread_mutex_lock(&g_swo_mutex);
	*out_vector = g_swo.system_phase_vector;
	calibrated = g_swo.is_calibrated;
	pthread_mutex_unlock(&g_swo_mutex);
	return calibrated;
}

/*
 * Locked snapshot of the EGS gateway plane. Fail-closed on the reader side: if the
 * gateway has never locked, lock strength and phase are returned as ZERO so the
 * shader applies no gateway-driven modulation. Returns gateway_locked.
 */
static bool gateway_read(float *out_lock, float *out_phase)
{
	bool locked;
	pthread_mutex_lock(&g_swo_mutex);
	locked = g_swo.gateway_locked;
	*out_lock = locked ? g_swo.lock_strength : 0.0f;
	*out_phase = locked ? g_swo.wind_phase : 0.0f;
	pthread_mutex_unlock(&g_swo_mutex);
	return locked;
}

static float unit_clamp(float v)
{
	if (!isfinite(v))
		return 0.0f;
	if (v < 0.0f)
		return 0.0f;
	if (v > 1.0f)
		return 1.0f;
	return v;
}

static void audio_envelope_store(float rms, float peak, float reactivity, bool has_audio)
{
	if (!isfinite(rms) || rms < 0.0f)
		rms = 0.0f;
	if (!isfinite(peak) || peak < 0.0f)
		peak = 0.0f;
	reactivity = unit_clamp(reactivity);

	pthread_mutex_lock(&g_audio_mutex);
	g_audio.rms = rms;
	g_audio.peak = peak;
	g_audio.reactivity = reactivity;
	g_audio.has_audio = has_audio;
	g_audio.updated_ns = os_gettime_ns();
	pthread_mutex_unlock(&g_audio_mutex);
}

static void audio_envelope_read(float *out_rms, float *out_peak,
				float *out_reactivity, bool *out_has_audio)
{
	pthread_mutex_lock(&g_audio_mutex);
	bool fresh = g_audio.has_audio &&
		     (os_gettime_ns() - g_audio.updated_ns) < AUDIO_ENVELOPE_HOLD_NS;
	if (fresh) {
		*out_rms = g_audio.rms;
		*out_peak = g_audio.peak;
		*out_reactivity = g_audio.reactivity;
		*out_has_audio = true;
	} else {
		*out_rms = 0.0f;
		*out_peak = 0.0f;
		*out_reactivity = 0.0f;
		*out_has_audio = false;
	}
	pthread_mutex_unlock(&g_audio_mutex);
}

/* ------------------------------------------------------------------ */
/*  Background telemetry thread (libcurl → SWO)                        */
/* ------------------------------------------------------------------ */

static pthread_t g_telemetry_thread;
static atomic_bool g_telemetry_run = false; /* cross-thread shutdown signal */
static bool g_thread_started = false;       /* main-thread only: was the thread created? */

#ifdef HAVE_CURL
struct curl_buffer {
	char *data;
	size_t len;
	bool overflow;
};

/*
 * libcurl progress callback. Aborts an in-flight transfer the instant the
 * shutdown flag clears, so obs_module_unload's pthread_join never blocks on a
 * stalled NOAA socket (the worst case for a streaming app — "OBS won't quit").
 */
static int curl_abort_cb(void *clientp, curl_off_t dltotal, curl_off_t dlnow,
			 curl_off_t ultotal, curl_off_t ulnow)
{
	UNUSED_PARAMETER(clientp);
	UNUSED_PARAMETER(dltotal);
	UNUSED_PARAMETER(dlnow);
	UNUSED_PARAMETER(ultotal);
	UNUSED_PARAMETER(ulnow);
	return atomic_load(&g_telemetry_run) ? 0 : 1; /* non-zero → abort transfer */
}

static size_t curl_write_cb(void *ptr, size_t size, size_t nmemb, void *userp)
{
	size_t total = size * nmemb;
	struct curl_buffer *buf = (struct curl_buffer *)userp;
	if (total > TELEMETRY_MAX_RESPONSE_BYTES ||
	    buf->len > TELEMETRY_MAX_RESPONSE_BYTES - total) {
		buf->overflow = true;
		blog(LOG_WARNING, "[fractisynth] telemetry response exceeds %d bytes — aborting",
		     TELEMETRY_MAX_RESPONSE_BYTES);
		return 0; /* short count → libcurl aborts with CURLE_WRITE_ERROR */
	}
	char *grown = brealloc(buf->data, buf->len + total + 1);
	if (!grown)
		return 0;
	buf->data = grown;
	memcpy(buf->data + buf->len, ptr, total);
	buf->len += total;
	buf->data[buf->len] = '\0';
	return total;
}

/* Fetch a URL into a heap buffer. Returns NULL on any error (fail closed). */
static char *telemetry_http_get(const char *url)
{
	CURL *curl = curl_easy_init();
	if (!curl)
		return NULL;

	struct curl_buffer buf = {bzalloc(1), 0, false};
	curl_easy_setopt(curl, CURLOPT_URL, url);
	curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_cb);
	curl_easy_setopt(curl, CURLOPT_WRITEDATA, &buf);
	curl_easy_setopt(curl, CURLOPT_MAXFILESIZE_LARGE, (curl_off_t)TELEMETRY_MAX_RESPONSE_BYTES);
	/* 25 s transfer: the GOES X-ray feed is ~160 KB and NOAA can be slow (the old
	 * 10 s truncated it). 12 s connect: NOAA's TLS handshake intermittently exceeds
	 * 5 s, which silently failed every fetch. Shutdown stays bounded by the XFERINFO
	 * abort during transfer (the slow phase); only a mid-TLS quit waits up to 12 s. */
	curl_easy_setopt(curl, CURLOPT_TIMEOUT, 25L);
	curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 12L);
	/* NOSIGNAL is mandatory off the main thread (the SIGALRM timeout path is
	 * unsafe in a multithreaded host like OBS). CAVEAT: NOSIGNAL also means a
	 * *synchronous* resolver's getaddrinfo() is NOT bounded by CONNECTTIMEOUT/
	 * TIMEOUT, and the XFERINFO abort cannot fire during name resolution — so a
	 * dead resolver can stall obs_module_unload's join until the OS gives up
	 * (~30s). Bounded DNS requires a threaded/c-ares libcurl; macOS system
	 * libcurl is threaded-resolver, and build.sh can be pointed at a brew curl
	 * (also threaded) — see telemetry_thread_stop. */
	curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
	curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
	curl_easy_setopt(curl, CURLOPT_USERAGENT, "FractiSynth/1.619.2");
	/* Abort a hung transfer as soon as shutdown is requested. */
	curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
	curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, curl_abort_cb);

	CURLcode res = curl_easy_perform(curl);
	long http_code = 0;
	curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
	curl_easy_cleanup(curl);

	if (res != CURLE_OK || http_code != 200 || buf.overflow) {
		blog(LOG_WARNING, "[fractisynth] fetch failed: curl=%d (%s) http=%ld %zuB%s %s",
		     res, curl_easy_strerror(res), http_code, buf.len,
		     buf.overflow ? " oversize" : "", url);
		bfree(buf.data);
		return NULL; /* connectivity drop / non-200 / oversize → Hold State */
	}
	return buf.data;
}

static float extract_last_flux(const char *json, double *observed)
{
	if (!synthobs_record_array(json))
		return -1.0f;
	float latest_flux = -1.0f;
	double latest = -1.0;
	const char *p = json;
	while ((p = strchr(p, '{')) != NULL) {
		const char *oend = synthobs_json_object_end(p);
		if (!oend)
			return -1.0f;
		char time_tag[64] = {0};
		double utc;
		if (synthobs_json_string_field(p, oend, "time_tag", time_tag, sizeof(time_tag)) &&
		    synthobs_parse_timestamp(time_tag, &utc) && utc > latest) {
			float flux;
			latest = utc;
			latest_flux = synthobs_timestamp_is_fresh(time_tag, FLUX_MAX_AGE_SECONDS) &&
					      synthobs_json_number_field(p, oend, "flux", &flux) && flux > 0.0f
					      ? flux : -1.0f;
		}
		p = oend + 1;
	}
	if (latest_flux > 0.0f)
		*observed = latest;
	return latest_flux;
}

/* Read the 10-char "observed_date":"YYYY-MM-DD" value at p into out[11]. */
static int read_observed_date(const char *p, char *out)
{
	while (*p && (*p == ':' || *p == ' ' || *p == '"'))
		p++;
	int i = 0;
	while (i < 10 && p[i] && p[i] != '"') {
		out[i] = p[i];
		i++;
	}
	out[i] = '\0';
	return i == 10;
}

/*
 * Count the number of ACTIVE SOLAR REGIONS from NOAA's solar_regions.json — one
 * record per numbered region per observed date. We take the count for the LATEST
 * observed_date (the regions currently on the disk), NOT the raw record count:
 * the feed spans ~a month, so counting all historical records or station rows
 * wildly over-counts the active-region divisor and corrupts the SWO phase vector.
 * Dependency-free; returns -1 when no region is
 * found (fail closed). Verified live: 10 regions vs the old 601-record over-count.
 */
static int extract_active_region_count(const char *json, double *observed)
{
	if (!synthobs_record_array(json))
		return -1;

	/* pass 1: find the maximum observed_date (ISO dates sort lexicographically) */
	char maxdate[11] = {0};
	const char *p = json;
	while ((p = strstr(p, "\"observed_date\"")) != NULL) {
		p += 15;
		char d[11];
		if (read_observed_date(p, d) && strcmp(d, maxdate) > 0)
			memcpy(maxdate, d, 11);
	}
	if (maxdate[0] == '\0')
		return -1;
	if (!synthobs_timestamp_is_fresh(maxdate, REGIONS_MAX_AGE_SECONDS) ||
	    !synthobs_parse_timestamp(maxdate, observed))
		return -1;

	/* pass 2: count records whose observed_date equals the latest */
	int count = 0;
	p = json;
	while ((p = strstr(p, "\"observed_date\"")) != NULL) {
		p += 15;
		char d[11];
		if (read_observed_date(p, d) && strcmp(d, maxdate) == 0)
			count++;
	}
	return count > 0 ? count : -1;
}

/*
 * Extract the bulk solar-wind speed (km/s) from NOAA's current object feed.
 * Returns -1.0f when no positive speed is found (fail closed).
 */
static float extract_last_wind_speed(const char *json, double *observed)
{
	return synthobs_extract_rtsw_wind_observation(json, WIND_MAX_AGE_SECONDS, observed);
}

static int parse_rtsw_plasma_series(const char *json, float *density, float *speed, float *temp, int max)
{
	return synthobs_parse_rtsw_plasma_series(json, density, speed, temp, max,
							PLASMA_HISTORY_SECONDS);
}

static int parse_plasma_series(const char *json, float *density, float *speed, float *temp, int max)
{
	return parse_rtsw_plasma_series(json, density, speed, temp, max);
}

/*
 * Parse GOES X-ray flux (xrays-6-hour.json): an array of objects, two per minute
 * (one per energy band). We take the long band "0.1-0.8nm" flux (W/m^2, scientific
 * notation, ~1e-9..1e-4). Dependency-free object scan. Returns the count.
 */
static int parse_xray_series(const char *json, float *out, int max)
{
	if (!json)
		return 0;
	int n = 0;
	const char *p = json;
	while (n < max) {
		const char *obj = strchr(p, '{');
		if (!obj)
			break;
		const char *oend = strchr(obj, '}');
		if (!oend)
			break;
		const char *f = strstr(obj, "\"flux\"");
		const char *band = strstr(obj, "0.1-0.8nm");
		if (f && f < oend && band && band < oend) {
			const char *q = f + 6;
			while (*q && (*q == ':' || *q == ' ' || *q == '"'))
				q++;
			float v = strtof(q, NULL);
			if (isfinite(v) && v > 0.0f) /* +Inf > 0 is true — require finiteness */
				out[n++] = v;
		}
		p = oend + 1;
	}
	return n;
}

/*
 * Parse the 1-min estimated planetary Kp (planetary_k_index_1m.json): array of
 * objects with an "estimated_kp" float (0..9). Kp may legitimately be 0.
 */
static int parse_kp_series(const char *json, float *out, int max)
{
	if (!json)
		return 0;
	int n = 0;
	const char *p = json;
	while (n < max) {
		const char *f = strstr(p, "\"estimated_kp\"");
		if (!f)
			break;
		const char *q = f + 14;
		while (*q && (*q == ':' || *q == ' ' || *q == '"'))
			q++;
		char *end = NULL;
		float v = strtof(q, &end);
		if (end == q)
			break;
		if (isfinite(v) && v >= 0.0f && v <= 12.0f)
			out[n++] = v;
		p = (end > q) ? end : q + 1;
	}
	return n;
}

/* A known failed request must clear the live badge before another
 * potentially slow transfer starts. Keep the DSP values untouched. */
static void expire_primary_poll(void)
{
	pthread_mutex_lock(&g_swo_mutex);
	g_primary_poll = (struct synthobs_poll){0};
	pthread_mutex_unlock(&g_swo_mutex);
}

static void *telemetry_thread_fn(void *arg)
{
	UNUSED_PARAMETER(arg);

	while (atomic_load(&g_telemetry_run)) {
		const uint64_t started_ns = os_gettime_ns();
		double flux_at = 0, regions_at = 0, wind_at = 0;
		char *flux_json = telemetry_http_get(NOAA_F107_URL);
		float flux = extract_last_flux(flux_json, &flux_at);
		if (flux <= 0.0f)
			expire_primary_poll();
		/* Bail before each subsequent blocking fetch if shutdown was requested
		 * while the prior one was in flight — bounds unload latency. */
		char *spot_json = atomic_load(&g_telemetry_run)
					  ? telemetry_http_get(NOAA_SUNSPOT_URL)
					  : NULL;
		int spots = extract_active_region_count(spot_json, &regions_at);
		if (spots <= 0)
			expire_primary_poll();
		char *wind_json = atomic_load(&g_telemetry_run)
					  ? telemetry_http_get(NOAA_SOLARWIND_URL)
					  : NULL;

		float wind = extract_last_wind_speed(wind_json, &wind_at);

		/* Commit independently valid planes together, before optional graph
		 * requests. Neither a rejected calibration nor a network error can
		 * replace the previous values used by the filters. */
		pthread_mutex_lock(&g_swo_mutex);
		g_primary_poll = update_primary_poll(&g_swo, flux, spots, wind, flux_at, regions_at,
						     wind_at, os_gettime_ns(), time(NULL));
		bool complete = g_primary_poll.received_utc > 0;
		bool wind_ok = g_swo.wind_poll.received_utc > 0;
		pthread_mutex_unlock(&g_swo_mutex);
		if (complete)
			blog(LOG_INFO, "[fractisynth] SWO phase=%.4f wind=%.1f km/s wind_utc=%.0f flux_utc=%.0f regions_utc=%.0f",
			     swo_phase_vector(), wind, wind_at, flux_at, regions_at);
		else
			blog(LOG_WARNING, "[fractisynth] HOLD flux=%.1f regions=%d wind=%s, observed UTC seconds %.0f/%.0f/%.0f",
			     flux, spots, wind_ok ? "current" : "held", flux_at, regions_at, wind_at);

		/* History can still be valid after the live calibration expires. */
		if (wind_json) {
			static float dens[SERIES_MAX], spd[SERIES_MAX], tmp[SERIES_MAX];
			int sn = parse_plasma_series(wind_json, dens, spd, tmp, SERIES_MAX);
			if (sn > 1) {
				series_store(SER_WIND, spd, sn);
				series_store(SER_DENS, dens, sn);
				series_store(SER_TEMP, tmp, sn);
			}
		}

		/* GOES X-ray flux + planetary Kp series (more live awareness streams). */
		if (atomic_load(&g_telemetry_run)) {
			char *xray_json = telemetry_http_get(NOAA_XRAY_URL);
			if (xray_json) {
				static float xr[SERIES_MAX];
				int xn = parse_xray_series(xray_json, xr, SERIES_MAX);
				if (xn > 1)
					series_store(SER_XRAY, xr, xn);
				bfree(xray_json);
			}
		}
		if (atomic_load(&g_telemetry_run)) {
			char *kp_json = telemetry_http_get(NOAA_KP_URL);
			if (kp_json) {
				static float kp[SERIES_MAX];
				int kn = parse_kp_series(kp_json, kp, SERIES_MAX);
				if (kn > 1)
					series_store(SER_KP, kp, kn);
				bfree(kp_json);
			}
		}

		bfree(flux_json);
		bfree(spot_json);
		bfree(wind_json);

		/* Count network time, including optional plots, towards the period.
		 * Never replay missed intervals. Check for shutdown every 250 ms. */
		while (atomic_load(&g_telemetry_run) &&
		       os_gettime_ns() - started_ns < TELEMETRY_POLL_SECONDS * 1000000000ULL)
			os_sleep_ms(250);
	}

	return NULL;
}
#endif /* HAVE_CURL */

static void telemetry_thread_start(void)
{
#ifdef HAVE_CURL
	atomic_store(&g_telemetry_run, true);
	if (pthread_create(&g_telemetry_thread, NULL, telemetry_thread_fn, NULL) == 0) {
		g_thread_started = true;
	} else {
		/* Creation failed: never join an indeterminate pthread_t. */
		atomic_store(&g_telemetry_run, false);
		g_thread_started = false;
		blog(LOG_WARNING, "[fractisynth] telemetry thread spawn failed — SWO remains uncalibrated");
	}
#else
	blog(LOG_WARNING, "[fractisynth] built without libcurl — live telemetry disabled; SWO remains uncalibrated");
#endif
}

static void telemetry_thread_stop(void)
{
#ifdef HAVE_CURL
	atomic_store(&g_telemetry_run, false);
	if (g_thread_started) {
		pthread_join(g_telemetry_thread, NULL);
		g_thread_started = false;
	}
#endif
}

/* ================================================================== */
/*  VIDEO FILTER — fractisynth_video                                   */
/* ================================================================== */

typedef struct fractisynth_video_data {
	obs_source_t *context;
	float scaling_factor;     /* φ — the golden-ratio layout constant */
	float displacement_gain;  /* user knob, modulated by the phase vector */
	float grid_opacity;       /* HOLO_GRID overlay strength (0 = off) */
	float hydrogen_tint;      /* user — H-alpha resonance tint strength */
	float interference;       /* user — holographic fringe intensity */
	float hex_opacity;        /* user — honeycomb lattice overlay */
	float spiral_density;     /* user — golden-spiral arm count */
	float elapsed;            /* seconds accumulator for gentle motion */
	uint32_t calibrated_width;
	uint32_t calibrated_height;

	/* Custom φ effect (NULL → fall back to the default pass-through effect). */
	gs_effect_t *effect;
	gs_eparam_t *p_image;
	gs_eparam_t *p_swo_phase;
	gs_eparam_t *p_displacement;
	gs_eparam_t *p_elapsed;
	gs_eparam_t *p_grid_opacity;
	gs_eparam_t *p_uv_size;
	/* EGS gateway uniforms */
	gs_eparam_t *p_egs_key;
	gs_eparam_t *p_lock_strength;
	gs_eparam_t *p_wind_phase;
	gs_eparam_t *p_hydrogen_tint;
	gs_eparam_t *p_interference;
	gs_eparam_t *p_hex_opacity;
	gs_eparam_t *p_spiral_density;
} fractisynth_video_data_t;

static const char *fsv_get_name(void *unused)
{
	UNUSED_PARAMETER(unused);
	return obs_module_text("FractiSynthVideo");
}

static void fsv_update(void *data, obs_data_t *settings)
{
	fractisynth_video_data_t *f = data;
	f->scaling_factor = EGS_PHI;
	f->displacement_gain = (float)obs_data_get_double(settings, "displacement_gain");
	f->grid_opacity = (float)obs_data_get_double(settings, "grid_opacity");
	f->hydrogen_tint = (float)obs_data_get_double(settings, "hydrogen_tint");
	f->interference = (float)obs_data_get_double(settings, "interference");
	f->hex_opacity = (float)obs_data_get_double(settings, "hex_opacity");
	f->spiral_density = (float)obs_data_get_double(settings, "spiral_density");
}

static void *fsv_create(obs_data_t *settings, obs_source_t *context)
{
	fractisynth_video_data_t *f = bzalloc(sizeof(*f));
	f->context = context;

	/* Load the custom φ effect from the module's data directory. If it is
	   missing or fails to compile, the filter falls back to a pass-through. */
	char *path = obs_module_file("fractisynth.effect");
	if (path) {
		obs_enter_graphics();
		char *errors = NULL;
		f->effect = gs_effect_create_from_file(path, &errors);
		obs_leave_graphics();
		if (!f->effect)
			blog(LOG_WARNING, "[fractisynth] effect load failed: %s",
			     errors ? errors : "(unknown)");
		bfree(errors);
		bfree(path);
	}
	if (f->effect) {
		f->p_image = gs_effect_get_param_by_name(f->effect, "image");
		f->p_swo_phase = gs_effect_get_param_by_name(f->effect, "swo_phase");
		f->p_displacement = gs_effect_get_param_by_name(f->effect, "displacement");
		f->p_elapsed = gs_effect_get_param_by_name(f->effect, "elapsed");
		f->p_grid_opacity = gs_effect_get_param_by_name(f->effect, "grid_opacity");
		f->p_uv_size = gs_effect_get_param_by_name(f->effect, "uv_size");
		f->p_egs_key = gs_effect_get_param_by_name(f->effect, "egs_key");
		f->p_lock_strength = gs_effect_get_param_by_name(f->effect, "lock_strength");
		f->p_wind_phase = gs_effect_get_param_by_name(f->effect, "wind_phase");
		f->p_hydrogen_tint = gs_effect_get_param_by_name(f->effect, "hydrogen_tint");
		f->p_interference = gs_effect_get_param_by_name(f->effect, "interference");
		f->p_hex_opacity = gs_effect_get_param_by_name(f->effect, "hex_opacity");
		f->p_spiral_density = gs_effect_get_param_by_name(f->effect, "spiral_density");
	}

	fsv_update(f, settings);
	return f;
}

static void fsv_destroy(void *data)
{
	fractisynth_video_data_t *f = data;
	if (f->effect) {
		obs_enter_graphics();
		gs_effect_destroy(f->effect);
		obs_leave_graphics();
	}
	bfree(f);
}

static void fsv_video_tick(void *data, float seconds)
{
	fractisynth_video_data_t *f = data;
	f->elapsed += seconds;
}

static void fsv_defaults(obs_data_t *settings)
{
	obs_data_set_default_double(settings, "displacement_gain", 1.0);
	obs_data_set_default_double(settings, "grid_opacity", 0.0);
	obs_data_set_default_double(settings, "hydrogen_tint", 0.5);
	obs_data_set_default_double(settings, "interference", 0.4);
	obs_data_set_default_double(settings, "hex_opacity", 0.0);
	obs_data_set_default_double(settings, "spiral_density", 12.0);
}

static obs_properties_t *fsv_properties(void *data)
{
	UNUSED_PARAMETER(data);
	obs_properties_t *props = obs_properties_create();
	obs_properties_add_float_slider(props, "displacement_gain",
					obs_module_text("DisplacementGain"), 0.0, 4.0, 0.01);
	obs_properties_add_float_slider(props, "spiral_density",
					obs_module_text("SpiralDensity"), 4.0, 32.0, 1.0);
	obs_properties_add_float_slider(props, "interference",
					obs_module_text("Interference"), 0.0, 1.0, 0.01);
	obs_properties_add_float_slider(props, "hydrogen_tint",
					obs_module_text("HydrogenTint"), 0.0, 1.0, 0.01);
	obs_properties_add_float_slider(props, "hex_opacity",
					obs_module_text("HexOpacity"), 0.0, 1.0, 0.01);
	obs_properties_add_float_slider(props, "grid_opacity",
					obs_module_text("GridOpacity"), 0.0, 1.0, 0.01);
	return props;
}

/*
 * Intercept the render pass. Establish the calibrated bounding box by scaling
 * source dimensions against φ, then render the filtered texture downstream.
 * The live SWO phase vector modulates the shader displacement amount so the
 * overlay breathes with current space weather.
 */
static void fsv_video_render(void *data, gs_effect_t *effect)
{
	fractisynth_video_data_t *f = data;
	obs_source_t *parent = obs_filter_get_parent(f->context);
	obs_source_t *target = obs_filter_get_target(f->context);
	if (!parent || !target) {
		obs_source_skip_video_filter(f->context);
		return;
	}

	/* Base (un-filtered) dims of the target — never obs_source_get_width(parent),
	 * which would re-walk the filter chain and recurse (see fsv_get_width). */
	uint32_t source_w = obs_source_get_base_width(target);
	uint32_t source_h = obs_source_get_base_height(target);

	/* The internal φ-harmonic box (informational; NOT the OBS-reported size, so
	 * the filter never resizes its scene item). */
	f->calibrated_width = (uint32_t)((float)source_w / EGS_PHI);
	f->calibrated_height = (uint32_t)((float)source_h / EGS_PHI);

	/* Fail-closed on the reader side: an UNcalibrated oscillator contributes
	 * ZERO phase, so the shader applies no displacement until a real SWO lock
	 * lands. This enforces "no calibration ⇒ no modulation" where it is
	 * consumed, not merely where it is written. */
	float phase = 0.0f;
	if (!swo_read(&phase))
		phase = 0.0f;

	/* EGS gateway plane (fail-closed: zero lock/phase until first wind lock). */
	float lock = 0.0f, wind_phase = 0.0f;
	gateway_read(&lock, &wind_phase);

	/* No custom effect → render straight through the default effect. */
	if (!f->effect) {
		obs_source_skip_video_filter(f->context);
		return;
	}

	if (!obs_source_process_filter_begin(f->context, GS_RGBA, OBS_ALLOW_DIRECT_RENDERING)) {
		/* begin can legitimately fail (teardown, zero-size, no GPU surface);
		 * still draw the source rather than dropping the frame to black. */
		obs_source_skip_video_filter(f->context);
		return;
	}

	/* Drive the φ shader from the live Solar Wavefield Oscillator vector. */
	if (f->p_swo_phase)
		gs_effect_set_float(f->p_swo_phase, phase);
	if (f->p_displacement)
		gs_effect_set_float(f->p_displacement, f->displacement_gain);
	if (f->p_elapsed)
		gs_effect_set_float(f->p_elapsed, f->elapsed);
	if (f->p_grid_opacity)
		gs_effect_set_float(f->p_grid_opacity, f->grid_opacity);
	if (f->p_uv_size) {
		struct vec2 sz;
		vec2_set(&sz, (float)source_w, (float)source_h);
		gs_effect_set_vec2(f->p_uv_size, &sz);
	}

	/* EGS gateway uniforms — the canonical FractiAI design surface. */
	if (f->p_egs_key)
		gs_effect_set_float(f->p_egs_key, EGS_GATEWAY_KEY);
	if (f->p_lock_strength)
		gs_effect_set_float(f->p_lock_strength, lock);
	if (f->p_wind_phase)
		gs_effect_set_float(f->p_wind_phase, wind_phase);
	if (f->p_hydrogen_tint)
		gs_effect_set_float(f->p_hydrogen_tint, f->hydrogen_tint);
	if (f->p_interference)
		gs_effect_set_float(f->p_interference, f->interference);
	if (f->p_hex_opacity)
		gs_effect_set_float(f->p_hex_opacity, f->hex_opacity);
	if (f->p_spiral_density)
		gs_effect_set_float(f->p_spiral_density, f->spiral_density);

	obs_source_process_filter_end(f->context, f->effect, source_w, source_h);
	UNUSED_PARAMETER(effect);
}

/*
 * Report dimensions via the filter's TARGET base size — the canonical, NON-
 * RECURSIVE idiom. Using obs_source_get_width(obs_filter_get_parent()) here is a
 * fatal bug: obs_source_get_width re-walks the parent's whole filter chain, which
 * re-enters THIS callback, recursing until the stack overflows. OBS calls
 * get_width during scene-load transform (before any render), so the crash fires
 * at startup — taking OBS down. A modulation filter does not resize its source,
 * so we simply pass the target's base dimensions straight through.
 */
static uint32_t fsv_get_width(void *data)
{
	fractisynth_video_data_t *f = data;
	obs_source_t *target = obs_filter_get_target(f->context);
	return target ? obs_source_get_base_width(target) : 0;
}

static uint32_t fsv_get_height(void *data)
{
	fractisynth_video_data_t *f = data;
	obs_source_t *target = obs_filter_get_target(f->context);
	return target ? obs_source_get_base_height(target) : 0;
}

static struct obs_source_info fractisynth_video_filter = {
	.id = "fractisynth_video",
	.type = OBS_SOURCE_TYPE_FILTER,
	.output_flags = OBS_SOURCE_VIDEO,
	.get_name = fsv_get_name,
	.create = fsv_create,
	.destroy = fsv_destroy,
	.update = fsv_update,
	.get_defaults = fsv_defaults,
	.get_properties = fsv_properties,
	.video_render = fsv_video_render,
	.video_tick = fsv_video_tick,
	.get_width = fsv_get_width,
	.get_height = fsv_get_height,
};

/* ================================================================== */
/*  AUDIO FILTER — fractisynth_audio                                   */
/* ================================================================== */

typedef struct fractisynth_audio_data {
	obs_source_t *context;
	float threshold; /* ceiling magnitude (0,1] */
} fractisynth_audio_data_t;

static const char *fsa_get_name(void *unused)
{
	UNUSED_PARAMETER(unused);
	return obs_module_text("FractiSynthAudio");
}

static void fsa_update(void *data, obs_data_t *settings)
{
	fractisynth_audio_data_t *f = data;
	f->threshold = (float)obs_data_get_double(settings, "threshold");
	if (!isfinite(f->threshold) || f->threshold <= 0.0f)
		f->threshold = 1.0f;
}

static void *fsa_create(obs_data_t *settings, obs_source_t *context)
{
	fractisynth_audio_data_t *f = bzalloc(sizeof(*f));
	f->context = context;
	fsa_update(f, settings);
	return f;
}

static void fsa_destroy(void *data)
{
	bfree(data);
}

static void fsa_defaults(obs_data_t *settings)
{
	obs_data_set_default_double(settings, "threshold", 1.0);
}

static obs_properties_t *fsa_properties(void *data)
{
	UNUSED_PARAMETER(data);
	obs_properties_t *props = obs_properties_create();
	obs_properties_add_float_slider(props, "threshold",
					obs_module_text("Ceiling"), 0.05, 1.0, 0.01);
	return props;
}

/* φ-scaled soft limiter — identical curve to the Python phi_soft_limit_sample. */
static inline float phi_soft_limit_sample(float x, float threshold)
{
	if (!isfinite(threshold) || threshold <= 0.0f)
		threshold = 1.0f;
	if (!isfinite(x))
		return isnan(x) ? 0.0f : copysignf(threshold, x);

	float sign = (x < 0.0f) ? -1.0f : 1.0f;
	float mag = fabsf(x);
	float knee = threshold * EGS_INV_PHI;
	if (mag <= knee)
		return x; /* identity region — no premature distortion */

	float headroom = threshold - knee;
	float excess = mag - knee;
	float compressed = headroom * tanhf(excess / (headroom * EGS_PHI));
	float out = sign * (knee + compressed);
	if (fabsf(out) > threshold)
		out = sign * threshold;
	return out;
}

static struct obs_audio_data *fsa_filter_audio(void *data, struct obs_audio_data *audio)
{
	fractisynth_audio_data_t *f = data;
	if (!audio) {
		audio_envelope_store(0.0f, 0.0f, 0.0f, false);
		return audio;
	}
	float phase = swo_phase_vector();
	/* The SWO phase vector is intentionally NOT applied to the audio ceiling: the
	 * limiter must stay bit-for-curve identical to the Python phi_soft_limit /
	 * audio_envelope contract, which limits against the configured threshold alone.
	 * The phase is read (above) only so this decision is explicit and auditable. */
	float threshold = f->threshold;
	UNUSED_PARAMETER(phase);
	if (!isfinite(threshold) || threshold <= 0.0f)
		threshold = 1.0f;

	double sum_sq = 0.0;
	float peak = 0.0f;
	size_t count = 0;
	for (size_t ch = 0; ch < MAX_AV_PLANES; ch++) {
		float *samples = (float *)audio->data[ch];
		if (!samples)
			continue;
		for (uint32_t i = 0; i < audio->frames; i++) {
			float limited = phi_soft_limit_sample(samples[i], threshold);
			float mag = fabsf(limited);
			samples[i] = limited;
			sum_sq += (double)limited * (double)limited;
			if (mag > peak)
				peak = mag;
			count++;
		}
	}
	if (count > 0) {
		float rms = (float)sqrt(sum_sq / (double)count);
		float reactivity = unit_clamp((rms / threshold) * EGS_PHI);
		audio_envelope_store(rms, peak, reactivity, true);
	} else {
		audio_envelope_store(0.0f, 0.0f, 0.0f, false);
	}
	return audio;
}

static struct obs_source_info fractisynth_audio_filter = {
	.id = "fractisynth_audio",
	.type = OBS_SOURCE_TYPE_FILTER,
	.output_flags = OBS_SOURCE_AUDIO,
	.get_name = fsa_get_name,
	.create = fsa_create,
	.destroy = fsa_destroy,
	.update = fsa_update,
	.get_defaults = fsa_defaults,
	.get_properties = fsa_properties,
	.filter_audio = fsa_filter_audio,
};

/*
 * Public snapshot of the live transducer state, for the optional Qt frontend
 * dock (fractisynth_dock.cpp). Non-static so the C++ TU can call it; all reads
 * are mutex-guarded. Fail-closed: lock/phase are zero until the gateway locks.
 */
struct fractisynth_dock_state {
	float phase_vector;
	float lock_strength;
	float wind_phase;
	float solar_wind_kms;
	float audio_rms;
	float audio_peak;
	float audio_reactivity;
	float flux;        /* live F10.7 cm radio flux */
	int sunspots;      /* live active-region count */
	int verdict;       /* holographic gate: +1 constructive(AR14409), -1 destructive, 0 mixed */
	int swo_calibrated;
	int gateway_locked;
	int audio_active;
};

/* The existing state ABI describes retained values. Return current poll
 * status and its acquisition time in the same critical section. */
bool fractisynth_read_telemetry(struct fractisynth_dock_state *out, uint32_t *acquired,
				uint32_t *wind_utc, uint32_t *flux_utc, bool *wind_current)
{
	if (!out)
		return false;
	pthread_mutex_lock(&g_swo_mutex);
	out->phase_vector = g_swo.system_phase_vector;
	out->flux = g_swo.active_f107_flux;
	out->sunspots = g_swo.monitored_sunspots;
	out->swo_calibrated = g_swo.is_calibrated ? 1 : 0;
	out->gateway_locked = g_swo.gateway_locked ? 1 : 0;
	out->lock_strength = g_swo.gateway_locked ? g_swo.lock_strength : 0.0f;
	out->wind_phase = g_swo.gateway_locked ? g_swo.wind_phase : 0.0f;
	out->solar_wind_kms = g_swo.gateway_locked ? g_swo.solar_wind_kms : 0.0f;
	/* Holographic interference verdict (mirrors interference.holographic_gate):
	 * AR14409 node vs hydrogen phase-flip beat, amplitude = lock strength. */
	if (g_swo.gateway_locked) {
		float amp = g_swo.lock_strength;
		float ph = g_swo.wind_phase;
		float ar_re = amp * cosf(ph) + 1.0f, ar_im = amp * sinf(ph);
		float i_ar = ar_re * ar_re + ar_im * ar_im;          /* |ar + ref|^2 */
		float i_h = (2.0f * amp * cosf(ph)) * (2.0f * amp * cosf(ph)); /* |h + conj h|^2 */
		out->verdict = (i_ar > i_h + 1e-6f) ? 1 : (i_h > i_ar + 1e-6f) ? -1 : 0;
	} else {
		out->verdict = 0;
	}
	uint64_t tick = os_gettime_ns();
	time_t now = time(NULL);
	bool current = synthobs_poll_current(g_primary_poll, tick, now, POLL_TIMEOUT_SECONDS);
	if (wind_utc)
		*wind_utc = (uint32_t)g_swo.wind_at;
	if (flux_utc)
		*flux_utc = (uint32_t)g_swo.flux_at;
	if (wind_current)
		*wind_current = synthobs_poll_current(g_swo.wind_poll, tick, now, POLL_TIMEOUT_SECONDS);
	if (acquired)
		*acquired = current ? (uint32_t)g_primary_poll.received_utc : 0;
	pthread_mutex_unlock(&g_swo_mutex);
	bool has_audio = false;
	audio_envelope_read(&out->audio_rms, &out->audio_peak, &out->audio_reactivity, &has_audio);
	out->audio_active = has_audio ? 1 : 0;
	return current;
}

bool fractisynth_read_snapshot(struct fractisynth_dock_state *out, uint32_t *acquired)
{
	return fractisynth_read_telemetry(out, acquired, NULL, NULL, NULL);
}

void fractisynth_get_state(struct fractisynth_dock_state *out)
{
	(void)fractisynth_read_snapshot(out, NULL);
}

int fractisynth_get_console_theme(void)
{
	int theme = atomic_load(&g_console_theme);
	return (theme >= 0 && theme <= 2) ? theme : 0;
}

/* Exported for the frontend dock: copy a live NOAA series (0 wind, 1 density,
 * 2 temperature, 3 X-ray, 4 Kp) in chronological order. Returns the sample count. */
int fractisynth_get_series(int metric, float *out, int max)
{
	return series_get(metric, out, max);
}

/* ================================================================== */
/*  VIDEO FILTER — fractisynth_inspector (zoom loupe / packet sniffer)  */
/* ================================================================== */
/*
 * A "frame within the frame": passes the source through and overlays a magnified
 * inset of a chosen sub-region (the loupe) plus a box marking what is inspected —
 * zoom into the stream like a packet sniffer. Uses fractisynth_inspector.effect.
 */
typedef struct fractisynth_inspector_data {
	obs_source_t *context;
	float zoom;
	float region_x, region_y;
	int inspector_mode; /* 0 fixed region, 1 follow mouse */
	float mouse_x, mouse_y;
	bool have_mouse;
	float inset_size;
	int inset_corner; /* 0 TL, 1 TR, 2 BL, 3 BR */
	float show_grid, show_cross, show_box, show_annotation;
	gs_effect_t *effect;
	gs_eparam_t *p_zoom, *p_region, *p_inset_pos, *p_inset_size, *p_uv_size;
	gs_eparam_t *p_show_grid, *p_show_cross, *p_show_box, *p_lock_strength;
	uint8_t *ann_buf;
	size_t ann_cap;
	gs_texture_t *ann_tex;
	int ann_w, ann_h;
} fractisynth_inspector_data_t;

static uint8_t *fpi_ann_buf_ensure(fractisynth_inspector_data_t *f, int W, int H)
{
	if (W <= 0 || H <= 0)
		return NULL;
	size_t need = (size_t)W * (size_t)H * 4;
	if (need > f->ann_cap) {
		uint8_t *nb = brealloc(f->ann_buf, need);
		if (!nb)
			return NULL;
		f->ann_buf = nb;
		f->ann_cap = need;
	}
	memset(f->ann_buf, 0, need);
	return f->ann_buf;
}

static void fpi_blit_annotation(fractisynth_inspector_data_t *f, int W, int H,
				float rx, float ry)
{
	if (f->show_annotation < 0.5f)
		return;
	uint8_t *b = fpi_ann_buf_ensure(f, W, H);
	if (!b)
		return;

	int px = (int)(rx * (float)W + 0.5f);
	int py = (int)(ry * (float)H + 0.5f);
	if (px < 0) px = 0;
	if (py < 0) py = 0;
	if (px >= W) px = W - 1;
	if (py >= H) py = H - 1;

	int scale = W >= 1000 ? 2 : 1;
	int box_w = W - 24;
	if (box_w > 760)
		box_w = 760;
	int box_h = 18 * scale + 14;
	int x = 12;
	int y = H - box_h - 12;
	if (y < 8)
		y = 8;

	t8_fill_rect(b, W, H, x, y, box_w, box_h, 16, 16, 12, 220);
	t8_fill_rect(b, W, H, x, y, box_w, 2, 58, 175, 169, 245);

	char ln[160];
	snprintf(ln, sizeof ln, "INSPECTOR %s  UV %.3f %.3f  PX %d %d  Z %.1fX",
		 f->inspector_mode == 1 ? "FOLLOW" : "FIXED", (double)rx, (double)ry,
		 px, py, (double)f->zoom);
	t8_text(b, W, H, x + 8, y + 7, ln, scale, 239, 233, 220, 255);

	const uint8_t *data = b;
	if (!f->ann_tex || f->ann_w != W || f->ann_h != H) {
		if (f->ann_tex)
			gs_texture_destroy(f->ann_tex);
		f->ann_tex = gs_texture_create((uint32_t)W, (uint32_t)H, GS_RGBA, 1, &data,
					       GS_DYNAMIC);
		f->ann_w = W;
		f->ann_h = H;
	} else {
		gs_texture_set_image(f->ann_tex, b, (uint32_t)(W * 4), false);
	}
	if (!f->ann_tex)
		return;

	const bool prev_srgb = gs_framebuffer_srgb_enabled();
	gs_enable_framebuffer_srgb(false);
	gs_effect_t *def = obs_get_base_effect(OBS_EFFECT_DEFAULT);
	gs_eparam_t *img = gs_effect_get_param_by_name(def, "image");
	gs_effect_set_texture(img, f->ann_tex);
	while (gs_effect_loop(def, "Draw"))
		gs_draw_sprite(f->ann_tex, 0, (uint32_t)W, (uint32_t)H);
	gs_enable_framebuffer_srgb(prev_srgb);
}

static const char *fpi_get_name(void *u)
{
	UNUSED_PARAMETER(u);
	return obs_module_text("FractiSynthInspector");
}

static void fpi_update(void *data, obs_data_t *s)
{
	fractisynth_inspector_data_t *f = data;
	f->zoom = (float)obs_data_get_double(s, "zoom");
	f->region_x = (float)obs_data_get_double(s, "region_x");
	f->region_y = (float)obs_data_get_double(s, "region_y");
	f->inspector_mode = (int)obs_data_get_int(s, "inspector_mode");
	f->inset_size = (float)obs_data_get_double(s, "inset_size");
	f->inset_corner = (int)obs_data_get_int(s, "inset_corner");
	f->show_grid = obs_data_get_bool(s, "show_grid") ? 1.0f : 0.0f;
	f->show_cross = obs_data_get_bool(s, "show_cross") ? 1.0f : 0.0f;
	f->show_box = obs_data_get_bool(s, "show_box") ? 1.0f : 0.0f;
	f->show_annotation = obs_data_get_bool(s, "show_annotation") ? 1.0f : 0.0f;
}

static void *fpi_create(obs_data_t *settings, obs_source_t *context)
{
	fractisynth_inspector_data_t *f = bzalloc(sizeof(*f));
	f->context = context;
	char *path = obs_module_file("fractisynth_inspector.effect");
	if (path) {
		obs_enter_graphics();
		char *err = NULL;
		f->effect = gs_effect_create_from_file(path, &err);
		obs_leave_graphics();
		if (!f->effect)
			blog(LOG_WARNING, "[fractisynth] inspector effect load failed: %s",
			     err ? err : "(unknown)");
		bfree(err);
		bfree(path);
	}
	if (f->effect) {
		f->p_zoom = gs_effect_get_param_by_name(f->effect, "zoom");
		f->p_region = gs_effect_get_param_by_name(f->effect, "region");
		f->p_inset_pos = gs_effect_get_param_by_name(f->effect, "inset_pos");
		f->p_inset_size = gs_effect_get_param_by_name(f->effect, "inset_size");
		f->p_uv_size = gs_effect_get_param_by_name(f->effect, "uv_size");
		f->p_show_grid = gs_effect_get_param_by_name(f->effect, "show_grid");
		f->p_show_cross = gs_effect_get_param_by_name(f->effect, "show_cross");
		f->p_show_box = gs_effect_get_param_by_name(f->effect, "show_box");
		f->p_lock_strength = gs_effect_get_param_by_name(f->effect, "lock_strength");
	}
	fpi_update(f, settings);
	return f;
}

static void fpi_destroy(void *data)
{
	fractisynth_inspector_data_t *f = data;
	if (f->effect) {
		obs_enter_graphics();
		gs_effect_destroy(f->effect);
		if (f->ann_tex)
			gs_texture_destroy(f->ann_tex);
		obs_leave_graphics();
	}
	if (f->ann_buf)
		bfree(f->ann_buf);
	bfree(f);
}

static void fpi_defaults(obs_data_t *s)
{
	obs_data_set_default_double(s, "zoom", 4.0);
	obs_data_set_default_double(s, "region_x", 0.5);
	obs_data_set_default_double(s, "region_y", 0.5);
	obs_data_set_default_int(s, "inspector_mode", 0);
	obs_data_set_default_double(s, "inset_size", 0.33);
	obs_data_set_default_int(s, "inset_corner", 3);
	obs_data_set_default_bool(s, "show_grid", true);
	obs_data_set_default_bool(s, "show_cross", true);
	obs_data_set_default_bool(s, "show_box", true);
	obs_data_set_default_bool(s, "show_annotation", true);
}

static obs_properties_t *fpi_properties(void *data)
{
	UNUSED_PARAMETER(data);
	obs_properties_t *p = obs_properties_create();
	obs_property_t *mode = obs_properties_add_list(p, "inspector_mode",
		obs_module_text("InspectorMode"), OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(mode, obs_module_text("InspectorModeFixed"), 0);
	obs_property_list_add_int(mode, obs_module_text("InspectorModeFollowMouse"), 1);
	obs_properties_add_float_slider(p, "zoom", obs_module_text("InspectorZoom"), 1.5, 16.0, 0.5);
	obs_properties_add_float_slider(p, "region_x", obs_module_text("InspectorRegionX"), 0.0, 1.0, 0.01);
	obs_properties_add_float_slider(p, "region_y", obs_module_text("InspectorRegionY"), 0.0, 1.0, 0.01);
	obs_properties_add_float_slider(p, "inset_size", obs_module_text("InspectorInsetSize"), 0.15, 0.6, 0.01);
	obs_property_t *corner = obs_properties_add_list(p, "inset_corner",
		obs_module_text("InspectorCorner"), OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(corner, obs_module_text("CornerTL"), 0);
	obs_property_list_add_int(corner, obs_module_text("CornerTR"), 1);
	obs_property_list_add_int(corner, obs_module_text("CornerBL"), 2);
	obs_property_list_add_int(corner, obs_module_text("CornerBR"), 3);
	obs_properties_add_bool(p, "show_box", obs_module_text("InspectorShowBox"));
	obs_properties_add_bool(p, "show_grid", obs_module_text("InspectorShowGrid"));
	obs_properties_add_bool(p, "show_cross", obs_module_text("InspectorShowCross"));
	obs_properties_add_bool(p, "show_annotation", obs_module_text("InspectorShowAnnotation"));
	return p;
}

static void fpi_mouse_move(void *data, const struct obs_mouse_event *event, bool mouse_leave)
{
	fractisynth_inspector_data_t *f = data;
	if (!event || mouse_leave) {
		f->have_mouse = false;
		return;
	}
	obs_source_t *target = obs_filter_get_target(f->context);
	uint32_t w = target ? obs_source_get_base_width(target) : 0;
	uint32_t h = target ? obs_source_get_base_height(target) : 0;
	if (!w || !h)
		return;
	float x = (float)event->x / (float)w;
	float y = (float)event->y / (float)h;
	if (x < 0.0f) x = 0.0f;
	if (y < 0.0f) y = 0.0f;
	if (x > 1.0f) x = 1.0f;
	if (y > 1.0f) y = 1.0f;
	f->mouse_x = x;
	f->mouse_y = y;
	f->have_mouse = true;
}

static void fpi_video_render(void *data, gs_effect_t *effect)
{
	fractisynth_inspector_data_t *f = data;
	if (!f->effect) {
		obs_source_skip_video_filter(f->context);
		return;
	}
	obs_source_t *target = obs_filter_get_target(f->context);
	uint32_t w = target ? obs_source_get_base_width(target) : 0;
	uint32_t h = target ? obs_source_get_base_height(target) : 0;
	if (!obs_source_process_filter_begin(f->context, GS_RGBA, OBS_ALLOW_DIRECT_RENDERING)) {
		obs_source_skip_video_filter(f->context);
		return;
	}
	float aspect = h > 0 ? (float)w / (float)h : 1.0f;
	float sz = f->inset_size, szh = sz * aspect, m = 0.03f;
	float ix = (f->inset_corner == 1 || f->inset_corner == 3) ? (1.0f - sz - m) : m;
	float iy = (f->inset_corner == 2 || f->inset_corner == 3) ? (1.0f - szh - m) : m;
	float rx = (f->inspector_mode == 1 && f->have_mouse) ? f->mouse_x : f->region_x;
	float ry = (f->inspector_mode == 1 && f->have_mouse) ? f->mouse_y : f->region_y;
	float lock = 0.0f, wind = 0.0f;
	gateway_read(&lock, &wind);
	if (f->p_zoom)
		gs_effect_set_float(f->p_zoom, f->zoom);
	if (f->p_region) {
		struct vec2 r;
		vec2_set(&r, rx, ry);
		gs_effect_set_vec2(f->p_region, &r);
	}
	if (f->p_inset_pos) {
		struct vec2 ip;
		vec2_set(&ip, ix, iy);
		gs_effect_set_vec2(f->p_inset_pos, &ip);
	}
	if (f->p_inset_size)
		gs_effect_set_float(f->p_inset_size, sz);
	if (f->p_uv_size) {
		struct vec2 s;
		vec2_set(&s, (float)w, (float)h);
		gs_effect_set_vec2(f->p_uv_size, &s);
	}
	if (f->p_show_grid)
		gs_effect_set_float(f->p_show_grid, f->show_grid);
	if (f->p_show_cross)
		gs_effect_set_float(f->p_show_cross, f->show_cross);
	if (f->p_show_box)
		gs_effect_set_float(f->p_show_box, f->show_box);
	if (f->p_lock_strength)
		gs_effect_set_float(f->p_lock_strength, lock);
	obs_source_process_filter_end(f->context, f->effect, w, h);
	fpi_blit_annotation(f, (int)w, (int)h, rx, ry);
	UNUSED_PARAMETER(effect);
}

static struct obs_source_info fractisynth_inspector_filter = {
	.id = "fractisynth_inspector",
	.type = OBS_SOURCE_TYPE_FILTER,
	.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_INTERACTION,
	.get_name = fpi_get_name,
	.create = fpi_create,
	.destroy = fpi_destroy,
	.update = fpi_update,
	.get_defaults = fpi_defaults,
	.get_properties = fpi_properties,
	.video_render = fpi_video_render,
	.mouse_move = fpi_mouse_move,
};

/* ================================================================== */
/*  INPUT SOURCE — fractisynth_console (the addable, draggable pane)    */
/* ================================================================== */
/*
 * A generated video source (no input) that paints the live φ Wavefield Console
 * from a self-contained procedural shader (fractisynth_console.effect). This is
 * what appears in the Sources "+" menu and is dragged/resized on the canvas; it
 * renders the live SWO phase vector + EGS gateway lock so the operator can SEE
 * the transducer state directly.
 */

typedef struct fractisynth_console_data {
	obs_source_t *context;
	uint32_t width;
	uint32_t height;
	float elapsed;

	/* user configuration */
	float feed;           /* 0 Wavefield, 1 Hex Tunnel, 2 Interference Field, 3 Spectral Rings, 4 Spiral Drift, 5 Telemetry HUD, 6 Solar Graph */
	float graph_metric;   /* Solar Graph: 0 wind, 1 density, 2 temperature, 3 X-ray, 4 Kp */
	float chroma;         /* chromatic-shimmer intensity */
	float hue_cycle;      /* hue rotation amount over time (trippy) */
	float theme;          /* 0=Observatory, 1=Laboratory, 2=Expedition palette */
	float anim_speed;     /* animation rate multiplier */
	float intensity;      /* master overlay intensity */
	float fringe_density; /* interference-fringe spatial frequency */
	float show_ring;      /* element toggles (1/0 as float for the shader) */
	float show_spiral;
	float show_fringes;
	float show_grid;
	float show_hex;
	float show_dot;
	float show_tabs;      /* clickable feed-selector tab strip (interactive) */
	float layer_visible_mask; /* 7-bit visibility mask; old scenes default to all on */
	float marker_x, marker_y, marker_age; /* normalized marker drop, age in seconds */

	gs_effect_t *effect;
	gs_eparam_t *p_swo_phase;
	gs_eparam_t *p_lock_strength;
	gs_eparam_t *p_wind_phase;
	gs_eparam_t *p_egs_key;
	gs_eparam_t *p_audio_rms;
	gs_eparam_t *p_audio_peak;
	gs_eparam_t *p_audio_reactivity;
	gs_eparam_t *p_elapsed;
	gs_eparam_t *p_uv_size;
	gs_eparam_t *p_feed;
	gs_eparam_t *p_chroma;
	gs_eparam_t *p_hue_cycle;
	gs_eparam_t *p_theme;
	gs_eparam_t *p_anim_speed;
	gs_eparam_t *p_intensity;
	gs_eparam_t *p_fringe_density;
	gs_eparam_t *p_show_ring;
	gs_eparam_t *p_show_spiral;
	gs_eparam_t *p_show_fringes;
	gs_eparam_t *p_show_grid;
	gs_eparam_t *p_show_hex;
	gs_eparam_t *p_show_dot;
	gs_eparam_t *p_show_tabs;
	gs_eparam_t *p_layer_visible_mask;
	gs_eparam_t *p_marker_x, *p_marker_y, *p_marker_age;

	/* Telemetry HUD feed (feed 5): CPU-rendered metadata + waveforms + provenance */
	uint8_t *hud_buf;     /* RGBA scratch (W*H*4), reused across frames */
	size_t hud_cap;       /* allocated size of hud_buf */
	gs_texture_t *hud_tex;
	struct synthobs_panel panel;
	int hud_w, hud_h;     /* dimensions of hud_tex */
	float hist_t;         /* seconds accumulator for ~2 Hz history sampling */
} fractisynth_console_data_t;

static const char *fcv_get_name(void *unused)
{
	UNUSED_PARAMETER(unused);
	return obs_module_text("FractiSynthConsole");
}

static void fcv_update(void *data, obs_data_t *settings)
{
	fractisynth_console_data_t *f = data;
	int w = (int)obs_data_get_int(settings, "width");
	int h = (int)obs_data_get_int(settings, "height");
	f->width = w > 0 ? (uint32_t)w : 1280;
	f->height = h > 0 ? (uint32_t)h : 720;

	f->feed = (float)obs_data_get_int(settings, "feed");
	f->graph_metric = (float)obs_data_get_int(settings, "graph_metric");
	f->chroma = (float)obs_data_get_double(settings, "chroma");
	f->hue_cycle = (float)obs_data_get_double(settings, "hue_cycle");
	f->theme = (float)obs_data_get_int(settings, "theme");
	atomic_store(&g_console_theme, (int)f->theme);
	f->anim_speed = (float)obs_data_get_double(settings, "anim_speed");
	f->intensity = (float)obs_data_get_double(settings, "intensity");
	f->fringe_density = (float)obs_data_get_double(settings, "fringe_density");
	f->show_ring = obs_data_get_bool(settings, "show_ring") ? 1.0f : 0.0f;
	f->show_spiral = obs_data_get_bool(settings, "show_spiral") ? 1.0f : 0.0f;
	f->show_fringes = obs_data_get_bool(settings, "show_fringes") ? 1.0f : 0.0f;
	f->show_grid = obs_data_get_bool(settings, "show_grid") ? 1.0f : 0.0f;
	f->show_hex = obs_data_get_bool(settings, "show_hex") ? 1.0f : 0.0f;
	f->show_dot = obs_data_get_bool(settings, "show_dot") ? 1.0f : 0.0f;
	f->show_tabs = obs_data_get_bool(settings, "show_tabs") ? 1.0f : 0.0f;
	double mask = obs_data_get_double(settings, "layer_visible_mask");
	f->layer_visible_mask = mask > 0.0 ? (float)mask : (float)((1 << FCV_FEED_COUNT) - 1);
}

static void *fcv_create(obs_data_t *settings, obs_source_t *context)
{
	fractisynth_console_data_t *f = bzalloc(sizeof(*f));
	f->context = context;

	char *path = obs_module_file("fractisynth_console.effect");
	if (path) {
		obs_enter_graphics();
		char *errors = NULL;
		f->effect = gs_effect_create_from_file(path, &errors);
		obs_leave_graphics();
		if (!f->effect)
			blog(LOG_WARNING, "[fractisynth] console effect load failed: %s",
			     errors ? errors : "(unknown)");
		bfree(errors);
		bfree(path);
	}
	if (f->effect) {
		f->p_swo_phase = gs_effect_get_param_by_name(f->effect, "swo_phase");
		f->p_lock_strength = gs_effect_get_param_by_name(f->effect, "lock_strength");
		f->p_wind_phase = gs_effect_get_param_by_name(f->effect, "wind_phase");
		f->p_egs_key = gs_effect_get_param_by_name(f->effect, "egs_key");
		f->p_audio_rms = gs_effect_get_param_by_name(f->effect, "audio_rms");
		f->p_audio_peak = gs_effect_get_param_by_name(f->effect, "audio_peak");
		f->p_audio_reactivity = gs_effect_get_param_by_name(f->effect, "audio_reactivity");
		f->p_elapsed = gs_effect_get_param_by_name(f->effect, "elapsed");
		f->p_uv_size = gs_effect_get_param_by_name(f->effect, "uv_size");
		f->p_feed = gs_effect_get_param_by_name(f->effect, "feed");
		f->p_chroma = gs_effect_get_param_by_name(f->effect, "chroma");
		f->p_hue_cycle = gs_effect_get_param_by_name(f->effect, "hue_cycle");
		f->p_theme = gs_effect_get_param_by_name(f->effect, "theme");
		f->p_anim_speed = gs_effect_get_param_by_name(f->effect, "anim_speed");
		f->p_intensity = gs_effect_get_param_by_name(f->effect, "intensity");
		f->p_fringe_density = gs_effect_get_param_by_name(f->effect, "fringe_density");
		f->p_show_ring = gs_effect_get_param_by_name(f->effect, "show_ring");
		f->p_show_spiral = gs_effect_get_param_by_name(f->effect, "show_spiral");
		f->p_show_fringes = gs_effect_get_param_by_name(f->effect, "show_fringes");
		f->p_show_grid = gs_effect_get_param_by_name(f->effect, "show_grid");
		f->p_show_hex = gs_effect_get_param_by_name(f->effect, "show_hex");
		f->p_show_dot = gs_effect_get_param_by_name(f->effect, "show_dot");
		f->p_show_tabs = gs_effect_get_param_by_name(f->effect, "show_tabs");
		f->p_layer_visible_mask = gs_effect_get_param_by_name(f->effect, "layer_visible_mask");
		f->p_marker_x = gs_effect_get_param_by_name(f->effect, "marker_x");
		f->p_marker_y = gs_effect_get_param_by_name(f->effect, "marker_y");
		f->p_marker_age = gs_effect_get_param_by_name(f->effect, "marker_age");
	}

	fcv_update(f, settings);
	return f;
}

static void fcv_destroy(void *data)
{
	fractisynth_console_data_t *f = data;
	if (f->effect || f->hud_tex) {
		obs_enter_graphics();
		if (f->effect)
			gs_effect_destroy(f->effect);
		if (f->hud_tex)
			gs_texture_destroy(f->hud_tex);
		obs_leave_graphics();
	}
	if (f->hud_buf)
		bfree(f->hud_buf);
	bfree(f);
}

static void fcv_video_tick(void *data, float seconds)
{
	fractisynth_console_data_t *f = data;
	f->elapsed += seconds;
	if (f->marker_age > 0.0f) {
		f->marker_age += seconds;
		if (f->marker_age > FCV_MARKER_LIFETIME)
			f->marker_age = 0.0f;
	}

	/* Telemetry HUD: sample the live (held) SWO into the waveform history at
	 * ~2 Hz so the sparklines fill quickly and update live. Values between the
	 * 60 s NOAA polls are held (flat) — truthful: that IS the live state. */
	if (f->feed > 4.5f) {
		f->hist_t += seconds;
		if (f->hist_t >= 0.5f) {
			f->hist_t = 0.0f;
			struct fractisynth_dock_state st;
			fractisynth_get_state(&st);
			if (st.swo_calibrated || st.gateway_locked)
				history_append(st.flux, st.solar_wind_kms, st.lock_strength,
					       st.wind_phase);
		}
	}
}

static void fcv_defaults(obs_data_t *settings)
{
	obs_data_set_default_int(settings, "width", 1280);
	obs_data_set_default_int(settings, "height", 720);
	obs_data_set_default_int(settings, "feed", 0);
	obs_data_set_default_int(settings, "graph_metric", 0);
	obs_data_set_default_double(settings, "chroma", 0.25);
	obs_data_set_default_double(settings, "hue_cycle", 0.0);
	obs_data_set_default_int(settings, "theme", 0);
	obs_data_set_default_double(settings, "anim_speed", 1.0);
	obs_data_set_default_double(settings, "intensity", 1.0);
	obs_data_set_default_double(settings, "fringe_density", 26.0);
	obs_data_set_default_bool(settings, "show_ring", true);
	obs_data_set_default_bool(settings, "show_spiral", true);
	obs_data_set_default_bool(settings, "show_fringes", true);
	obs_data_set_default_bool(settings, "show_grid", true);
	obs_data_set_default_bool(settings, "show_hex", false);
	obs_data_set_default_bool(settings, "show_dot", true);
	obs_data_set_default_bool(settings, "show_tabs", true);
	obs_data_set_default_double(settings, "layer_visible_mask", (double)((1 << FCV_FEED_COUNT) - 1));
}

static obs_properties_t *fcv_properties(void *data)
{
	UNUSED_PARAMETER(data);
	obs_properties_t *props = obs_properties_create();

	obs_property_t *feed = obs_properties_add_list(props, "feed",
		obs_module_text("ConsoleFeed"), OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(feed, obs_module_text("FeedWavefield"), 0);
	obs_property_list_add_int(feed, obs_module_text("FeedHexTunnel"), 1);
	obs_property_list_add_int(feed, obs_module_text("FeedInterference"), 2);
	obs_property_list_add_int(feed, obs_module_text("FeedSpectral"), 3);
	obs_property_list_add_int(feed, obs_module_text("FeedSpiralDrift"), 4);
	obs_property_list_add_int(feed, obs_module_text("FeedTelemetryHUD"), 5);
	obs_property_list_add_int(feed, obs_module_text("FeedSolarGraph"), 6);

	obs_property_t *gm = obs_properties_add_list(props, "graph_metric",
		obs_module_text("GraphMetric"), OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(gm, obs_module_text("MetricWindSpeed"), 0);
	obs_property_list_add_int(gm, obs_module_text("MetricDensity"), 1);
	obs_property_list_add_int(gm, obs_module_text("MetricTemperature"), 2);
	obs_property_list_add_int(gm, obs_module_text("MetricXray"), 3);
	obs_property_list_add_int(gm, obs_module_text("MetricKp"), 4);

	obs_properties_add_float_slider(props, "chroma",
		obs_module_text("ConsoleChroma"), 0.0, 1.0, 0.01);
	obs_properties_add_float_slider(props, "hue_cycle",
		obs_module_text("ConsoleHueCycle"), 0.0, 1.0, 0.01);

	obs_property_t *theme = obs_properties_add_list(props, "theme",
		obs_module_text("ConsoleTheme"), OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(theme, obs_module_text("ThemeObservatory"), 0);
	obs_property_list_add_int(theme, obs_module_text("ThemeLaboratory"), 1);
	obs_property_list_add_int(theme, obs_module_text("ThemeExpedition"), 2);

	obs_properties_add_float_slider(props, "intensity",
		obs_module_text("ConsoleIntensity"), 0.0, 1.0, 0.01);
	obs_properties_add_float_slider(props, "anim_speed",
		obs_module_text("ConsoleAnimSpeed"), 0.0, 3.0, 0.05);
	obs_properties_add_float_slider(props, "fringe_density",
		obs_module_text("ConsoleFringeDensity"), 6.0, 48.0, 1.0);

	obs_properties_add_bool(props, "show_ring", obs_module_text("ShowRing"));
	obs_properties_add_bool(props, "show_fringes", obs_module_text("ShowFringes"));
	obs_properties_add_bool(props, "show_spiral", obs_module_text("ShowSpiral"));
	obs_properties_add_bool(props, "show_grid", obs_module_text("ShowGrid"));
	obs_properties_add_bool(props, "show_hex", obs_module_text("ShowHex"));
	obs_properties_add_bool(props, "show_dot", obs_module_text("ShowDot"));
	obs_properties_add_bool(props, "show_tabs", obs_module_text("ShowTargets"));

	obs_properties_add_int(props, "width", obs_module_text("ConsoleWidth"), 320, 3840, 2);
	obs_properties_add_int(props, "height", obs_module_text("ConsoleHeight"), 180, 2160, 2);
	return props;
}

static uint32_t fcv_get_width(void *data)
{
	return ((fractisynth_console_data_t *)data)->width;
}

static uint32_t fcv_get_height(void *data)
{
	return ((fractisynth_console_data_t *)data)->height;
}

/* ================================================================== */
/*  Telemetry HUD feed (feed 5) — CPU-rendered metadata + waveforms +  */
/*  steganographic provenance. Uses text8x8.h + sha256.h.              */
/* ================================================================== */

/* Bresenham line into an RGBA buffer (for waveform sparklines). */
static void hud_line(uint8_t *b, int W, int H, int x0, int y0, int x1, int y1,
		     uint8_t r, uint8_t g, uint8_t bl, uint8_t a)
{
	int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
	int dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
	int err = dx + dy;
	for (;;) {
		t8_putpx(b, W, H, x0, y0, r, g, bl, a);
		if (x0 == x1 && y0 == y1)
			break;
		int e2 = 2 * err;
		if (e2 >= dy) { err += dy; x0 += sx; }
		if (e2 <= dx) { err += dx; y0 += sy; }
	}
}

/* A labelled waveform box plotting the normalized recent values of one field.
 * use_series: 1 → real NOAA time-series (field = SER_*), 0 → 2 Hz held history. */
static void hud_sparkline(uint8_t *b, int W, int H, int bx, int by, int bw, int bh,
			  int field, int use_series, int lsc, const char *label,
			  uint8_t r, uint8_t g, uint8_t bl)
{
	t8_text(b, W, H, bx, by - 8 * lsc - 4, label, lsc, 150, 145, 132, 255);
	t8_fill_rect(b, W, H, bx, by, bw, bh, 14, 14, 11, 255);
	t8_hline(b, W, H, bx, by, bw, 60, 58, 50, 255);
	t8_hline(b, W, H, bx, by + bh - 1, bw, 60, 58, 50, 255);
	float s[SERIES_MAX];
	int n = use_series ? series_get(field, s, SERIES_MAX)
			   : history_series(field, s, HIST_CAP);
	if (n < 2)
		return;
	float mn = s[0], mx = s[0];
	for (int i = 1; i < n; i++) {
		if (s[i] < mn) mn = s[i];
		if (s[i] > mx) mx = s[i];
	}
	float range = mx - mn;
	int px = -1, py = 0;
	for (int i = 0; i < n; i++) {
		float nrm = range > 1e-6f ? (s[i] - mn) / range : 0.5f;
		int cx = bx + (bw - 1) * i / (n - 1);
		int cy = by + bh - 1 - (int)(nrm * (float)(bh - 1));
		if (px >= 0)
			hud_line(b, W, H, px, py, cx, cy, r, g, bl, 255);
		px = cx;
		py = cy;
	}
}

/* Ensure the reusable RGBA scratch buffer is at least W*H*4 bytes. */
static uint8_t *hud_buf_ensure(fractisynth_console_data_t *f, int W, int H)
{
	size_t need = (size_t)W * H * 4;
	if (f->hud_cap < need) {
		if (f->hud_buf)
			bfree(f->hud_buf);
		f->hud_buf = bzalloc(need);
		f->hud_cap = need;
	}
	return f->hud_buf;
}

static void hud_draw(fractisynth_console_data_t *f, int W, int H)
{
	if (!f->hud_tex)
		return;
	const bool prev_srgb = gs_framebuffer_srgb_enabled();
	gs_enable_framebuffer_srgb(false);
	gs_effect_t *def = obs_get_base_effect(OBS_EFFECT_DEFAULT);
	gs_eparam_t *img = gs_effect_get_param_by_name(def, "image");
	gs_effect_set_texture(img, f->hud_tex);
	while (gs_effect_loop(def, "Draw"))
		gs_draw_sprite(f->hud_tex, 0, (uint32_t)W, (uint32_t)H);
	gs_enable_framebuffer_srgb(prev_srgb);
}

static bool hud_reuse(fractisynth_console_data_t *f, int W, int H, struct synthobs_panel next)
{
	if (!f->hud_tex || f->hud_w != W || f->hud_h != H || !synthobs_panel_reusable(f->panel, next))
		return false;
	hud_draw(f, W, H);
	return true;
}

/* Upload f->hud_buf to a dynamic texture and draw it 1:1 (no sRGB transform, so
 * any embedded blue-LSB data survives). Shared by the HUD and Solar Graph feeds. */
static void hud_blit(fractisynth_console_data_t *f, int W, int H, struct synthobs_panel next)
{
	uint8_t *b = f->hud_buf;
	const uint8_t *data = b;
	if (!f->hud_tex || f->hud_w != W || f->hud_h != H) {
		if (f->hud_tex)
			gs_texture_destroy(f->hud_tex);
		f->hud_tex = gs_texture_create((uint32_t)W, (uint32_t)H, GS_RGBA, 1, &data, GS_DYNAMIC);
		f->hud_w = W;
		f->hud_h = H;
	} else {
		gs_texture_set_image(f->hud_tex, b, (uint32_t)(W * 4), false);
	}
	if (f->hud_tex) {
		f->panel = next;
		hud_draw(f, W, H);
	}
}

static void hud_marker(fractisynth_console_data_t *f, uint8_t *b, int W, int H)
{
	if (f->marker_age <= 0.0f || f->marker_age > FCV_MARKER_LIFETIME)
		return;
	float fade = 1.0f - f->marker_age / FCV_MARKER_LIFETIME;
	if (fade < 0.0f)
		fade = 0.0f;
	int x = (int)(f->marker_x * (float)W);
	int y = (int)(f->marker_y * (float)H);
	int r = W < H ? W / 42 : H / 42;
	if (r < 6)
		r = 6;
	uint8_t a = (uint8_t)(255.0f * fade);
	hud_line(b, W, H, x - r, y, x + r, y, 232, 163, 61, a);
	hud_line(b, W, H, x, y - r, x, y + r, 232, 163, 61, a);
	t8_putpx(b, W, H, x, y, 58, 175, 169, 255);
}

/* Visible provenance fallback: 32 high-contrast cells mirror the first four
 * digest bytes used by the short signature. This survives ordinary screenshots
 * even when compositor resampling destroys the row-0 blue LSB payload. */
static void hud_signature_strip(uint8_t *b, int W, int H, const uint8_t digest4[4])
{
	const int bits = 32;
	int cell_w = W / 160;
	int cell_h = H / 160;
	if (cell_w < 3)
		cell_w = 3;
	if (cell_h < 4)
		cell_h = 4;
	if (cell_w > 10)
		cell_w = 10;
	if (cell_h > 10)
		cell_h = 10;

	int margin = 8;
	int total_w = bits * cell_w;
	if (total_w > W - margin * 2) {
		cell_w = (W - margin * 2) / bits;
		if (cell_w < 1)
			return;
		total_w = bits * cell_w;
	}
	int x0 = W - margin - total_w;
	int y0 = H - cell_h - 3;
	if (x0 < 0 || y0 < 0)
		return;

	for (int i = 0; i < bits; i++) {
		int bit = (digest4[i >> 3] >> (7 - (i & 7))) & 1;
		if (bit)
			t8_fill_rect(b, W, H, x0 + i * cell_w, y0, cell_w, cell_h,
				     58, 175, 169, 255);
		else
			t8_fill_rect(b, W, H, x0 + i * cell_w, y0, cell_w, cell_h,
				     239, 233, 220, 255);
	}
}

static void fcv_render_hud(fractisynth_console_data_t *f)
{
	int W = (int)f->width, H = (int)f->height;
	if (W < 64 || H < 64)
		return;
	struct fractisynth_dock_state st;
	uint32_t acquired = 0;
	uint32_t wind_utc = 0, flux_utc = 0;
	bool wind_current = false;
	bool current = fractisynth_read_telemetry(&st, &acquired, &wind_utc, &flux_utc, &wind_current);
	struct synthobs_panel next = {
		.tick = os_gettime_ns(), .feed = 5, .acquired = acquired, .wind = wind_utc,
		.flux = flux_utc, .current = current, .wind_current = wind_current,
		.calibrated = st.swo_calibrated, .locked = st.gateway_locked,
		.audio = st.audio_active, .marker = f->marker_age > 0.0f,
	};
	if (hud_reuse(f, W, H, next))
		return;
	size_t need = (size_t)W * H * 4;
	uint8_t *b = hud_buf_ensure(f, W, H);
	if (!b)
		return;

	t8_fill_rect(b, W, H, 0, 0, W, H, 22, 21, 17, 255);   /* charcoal bg */
	t8_fill_rect(b, W, H, 0, 0, W, 4, 58, 175, 169, 255); /* top accent */

	bool retained = st.swo_calibrated || st.gateway_locked;

	int sc = W >= 1100 ? 3 : (W >= 700 ? 2 : 1);
	int lsc = sc >= 3 ? 2 : 1;
	int lh = 8 * sc + 8;
	int ts = sc + 1;
	int x = 16;
	/* title (full width, top) */
	t8_text(b, W, H, x, 14, "SYNTHOBS  EGS GATEWAY  TELEMETRY", ts, 239, 233, 220, 255);
	int colY = 14 + 8 * ts + 26;       /* both columns begin below the title */
	int y = colY;
	if (current)
		t8_text(b, W, H, x, y, "LIVE - NOAA SWPC VERIFIED", sc, 58, 175, 169, 255);
	else if (wind_current)
		t8_text(b, W, H, x, y, "WIND CURRENT - SWO HOLD", sc, 232, 163, 61, 255);
	else if (retained)
		t8_text(b, W, H, x, y, "HOLD - PARTIAL OR STALE DATA", sc, 232, 163, 61, 255);
	else
		t8_text(b, W, H, x, y, "ACQUIRING TELEMETRY...", sc, 232, 163, 61, 255);
	y += lh + 6;

	char ln[96];
	if (st.swo_calibrated) {
		snprintf(ln, sizeof ln, "FLUX        %.1f SFU", (double)st.flux);
		t8_text(b, W, H, x, y, ln, sc, 210, 205, 193, 255); y += lh;
		snprintf(ln, sizeof ln, "REGIONS     %d", st.sunspots);
		t8_text(b, W, H, x, y, ln, sc, 210, 205, 193, 255); y += lh;
		snprintf(ln, sizeof ln, "PHASE VEC   %.4f", (double)st.phase_vector);
		t8_text(b, W, H, x, y, ln, sc, 232, 163, 61, 255); y += lh;
	} else {
		t8_text(b, W, H, x, y, "SWO  -- HOLD", sc, 232, 49, 58, 255); y += lh;
	}
	if (st.gateway_locked) {
		snprintf(ln, sizeof ln, "WIND        %.1f KM/S", (double)st.solar_wind_kms);
		t8_text(b, W, H, x, y, ln, sc, 210, 205, 193, 255); y += lh;
		snprintf(ln, sizeof ln, "LOCK        %.3f", (double)st.lock_strength);
		t8_text(b, W, H, x, y, ln, sc, 58, 175, 169, 255); y += lh;
		snprintf(ln, sizeof ln, "PHASE BIAS  %.3f RAD", (double)st.wind_phase);
		t8_text(b, W, H, x, y, ln, sc, 210, 205, 193, 255); y += lh;
		const char *v = st.verdict > 0 ? "CONSTRUCTIVE" : st.verdict < 0 ? "DESTRUCTIVE" : "MIXED";
		snprintf(ln, sizeof ln, "GATE        %s", v);
		t8_text(b, W, H, x, y, ln, sc, st.verdict < 0 ? 232 : 58,
			st.verdict < 0 ? 49 : 175, st.verdict < 0 ? 58 : 169, 255); y += lh;
	} else {
		t8_text(b, W, H, x, y, "GATEWAY  -- HOLD", sc, 232, 49, 58, 255); y += lh;
	}
	t8_text(b, W, H, x, y, "K_EGS  2.5394  PHI.LR/LHA", sc, 58, 175, 169, 255); y += lh;
	if (st.audio_active) {
		snprintf(ln, sizeof ln, "AUDIO RMS   %.3f  PEAK %.3f", (double)st.audio_rms,
			 (double)st.audio_peak);
		t8_text(b, W, H, x, y, ln, sc, 58, 175, 169, 255); y += lh;
		snprintf(ln, sizeof ln, "AUDIO REACT %.3f", (double)st.audio_reactivity);
		t8_text(b, W, H, x, y, ln, sc, 232, 163, 61, 255);
	} else {
		t8_text(b, W, H, x, y, "AUDIO  --  ACQUIRING", sc, 232, 163, 61, 255);
	}

	/* UTC refers to NOAA's observations, not our last HTTP request. */
	y += lh + 6;
	if (wind_utc && y + lh < H - 54) {
		snprintf(ln, sizeof ln, "WIND %02u:%02u UTC  %s", wind_utc / 3600 % 24,
			 wind_utc / 60 % 60, wind_current ? "CURRENT" : "HELD");
		t8_text(b, W, H, x, y, ln, sc, 210, 205, 193, 255);
		y += lh;
	}
	if (flux_utc && y + lh < H - 54) {
		time_t wall = time(NULL);
		if (wall >= (time_t)flux_utc) {
			unsigned age_min = (unsigned)(wall - flux_utc) / 60;
			snprintf(ln, sizeof ln, "F10.7 AGE   %uH %02uM", age_min / 60, age_min % 60);
			t8_text(b, W, H, x, y, ln, sc, 210, 205, 193, 255);
		}
	}

	/* waveform sparklines (right column, below the title) */
	int bx = W * 58 / 100, bw = W - bx - 16;
	if (bw > 80) {
		int avail = H - colY - 40;
		int bh = avail / 3 - (8 * lsc + 18);
		if (bh > 16) {
			int wy = colY + 8 * lsc + 6;
			hud_sparkline(b, W, H, bx, wy, bw, bh, SER_WIND, 1, lsc, "SOLAR WIND (KM/S)", 58, 175, 169);
			wy += bh + 8 * lsc + 18;
			hud_sparkline(b, W, H, bx, wy, bw, bh, SER_DENS, 1, lsc, "WIND DENSITY (P/CM3)", 232, 163, 61);
			wy += bh + 8 * lsc + 18;
			hud_sparkline(b, W, H, bx, wy, bw, bh, 2, 0, lsc, "LOCK STRENGTH", 232, 49, 58);
		}
	}

	hud_marker(f, b, W, H);

	/* steganographic provenance: canonical 24B (<f i f f f I>) -> SHA-256 -> payload.
	 * Fail closed via a READINESS gate: a signature is only computed/embedded once the
	 * latest poll is current AND both planes are locked AND flux>0. This is INTENTIONALLY
	 * STRICTER than the Python TelemetryRecord constructor (which would happily sign a
	 * record with zeroed wind/lock as long as flux>0): before a gateway lock the C
	 * snapshot zeroes wind/lock/phase (see fcv snapshot ~line 1131), so signing then
	 * would embed reader-side sentinel zeros, not real telemetry — we refuse instead.
	 * Crucially this does NOT silently drop the element: when not ready we print an
	 * visible HOLD or ACQUIRING marker and embed nothing, so "no data" and
	 * "acquiring" stay visibly distinct (fail visible-but-marked, never invisible). */
	if (current && st.swo_calibrated && st.gateway_locked && st.flux > 0.0f) {
		uint8_t canon[24];
		float ff = st.flux, wf = st.solar_wind_kms, lf = st.lock_strength, pf = st.wind_phase;
		int32_t sp = st.sunspots;
		uint32_t obs = flux_utc; /* F10.7 observation time, never poll completion */
		memcpy(canon + 0, &ff, 4);
		memcpy(canon + 4, &sp, 4);
		memcpy(canon + 8, &wf, 4);
		memcpy(canon + 12, &lf, 4);
		memcpy(canon + 16, &pf, 4);
		memcpy(canon + 20, &obs, 4);
		uint8_t dig[32];
		sha256_hash(canon, 24, dig);
		uint8_t stream[2 + 28];
		stream[0] = 28 & 0xFF;
		stream[1] = (28 >> 8) & 0xFF;
		memcpy(stream + 2, canon, 24);
		memcpy(stream + 26, dig, 4); /* payload checksum = SHA-256[:4] */
		char sig[12];
		snprintf(sig, sizeof sig, "%02x%02x%02x%02x", dig[0], dig[1], dig[2], dig[3]);
		snprintf(ln, sizeof ln, "PROVENANCE  %s  LSB+VISIBLE", sig);
		t8_text(b, W, H, x, H - 8 * sc - 14, ln, sc, 120, 200, 180, 255);
		hud_signature_strip(b, W, H, dig);
		/* embed LAST (MSB-first per byte, one bit per pixel's blue LSB, row 0) */
		int total_bits = (int)sizeof(stream) * 8;
		for (int i = 0; i < total_bits; i++) {
			int bit = (stream[i >> 3] >> (7 - (i & 7))) & 1;
			size_t bp = (size_t)i * 4 + 2;
			if (bp < need)
				b[bp] = (uint8_t)((b[bp] & 0xFE) | bit);
		}
	} else {
		snprintf(ln, sizeof ln, "PROVENANCE  --  %s", retained ? "HOLD" : "ACQUIRING");
		t8_text(b, W, H, x, H - 8 * sc - 14, ln, sc, 232, 163, 61, 255);
	}

	hud_blit(f, W, H, next);
}

/* ---- Solar Graph feed (feed 6): a big realtime graph of one NOAA metric ---- */
static void fcv_render_graph(fractisynth_console_data_t *f)
{
	int W = (int)f->width, H = (int)f->height;
	if (W < 64 || H < 64)
		return;
	int metric = (int)(f->graph_metric + 0.5f);
	struct synthobs_panel next = {
		.tick = os_gettime_ns(), .feed = 6, .metric = metric, .marker = f->marker_age > 0.0f,
	};
	if (hud_reuse(f, W, H, next))
		return;
	uint8_t *b = hud_buf_ensure(f, W, H);
	if (!b)
		return;
	int ser, logscale = 0;
	const char *title, *unit, *sub, *axis_left;
	uint8_t cr, cg, cb;
	switch (metric) {
	case 1: ser = SER_DENS; title = "SOLAR WIND DENSITY"; unit = "P/CM3"; sub = "NOAA SWPC HISTORY - 1-MIN SAMPLES"; axis_left = "FIRST"; cr = 232; cg = 163; cb = 61; break;
	case 2: ser = SER_TEMP; title = "SOLAR WIND TEMPERATURE"; unit = "K"; sub = "NOAA SWPC HISTORY - 1-MIN SAMPLES"; axis_left = "FIRST"; cr = 232; cg = 49; cb = 58; break;
	case 3: ser = SER_XRAY; title = "GOES X-RAY FLUX 0.1-0.8NM"; unit = "W/M2"; sub = "NOAA SWPC HISTORY - 6H 1-MIN - LOG"; axis_left = "-6H"; logscale = 1; cr = 200; cg = 120; cb = 232; break;
	case 4: ser = SER_KP; title = "PLANETARY K-INDEX (KP)"; unit = ""; sub = "NOAA SWPC HISTORY - 1-MIN EST"; axis_left = "-KP MIN"; cr = 120; cg = 200; cb = 120; break;
	default: ser = SER_WIND; title = "SOLAR WIND SPEED"; unit = "KM/S"; sub = "NOAA SWPC HISTORY - 1-MIN SAMPLES"; axis_left = "FIRST"; cr = 58; cg = 175; cb = 169; break;
	}

	t8_fill_rect(b, W, H, 0, 0, W, H, 18, 18, 14, 255);
	t8_fill_rect(b, W, H, 0, 0, W, 4, cr, cg, cb, 255);
	int sc = W >= 1100 ? 3 : (W >= 640 ? 2 : 1);
	int ssc = sc >= 3 ? 2 : 1;
	t8_text(b, W, H, 14, 14, title, sc, 239, 233, 220, 255);
	t8_text(b, W, H, 14, 14 + 8 * sc + 8, sub, ssc, 150, 145, 132, 255);

	float s[SERIES_MAX];
	int n = series_get(ser, s, SERIES_MAX);
	int gx = 70, gy = 14 + 8 * sc + 8 + 8 * ssc + 14;
	int gw = W - gx - 16, gh = H - gy - 40;
	if (gw < 32 || gh < 24)
		return;
	t8_fill_rect(b, W, H, gx, gy, gw, gh, 10, 10, 8, 255);
	for (int i = 0; i <= 3; i++)
		t8_hline(b, W, H, gx, gy + gh * i / 3, gw, 44, 43, 37, 255);
	t8_vline(b, W, H, gx, gy, gh, 60, 58, 50, 255);

	if (n >= 2) {
		float mn = s[0], mx = s[0];
		for (int i = 1; i < n; i++) {
			if (s[i] < mn) mn = s[i];
			if (s[i] > mx) mx = s[i];
		}
		/* value transform: log10 for X-ray (orders-of-magnitude flux) */
		float tmn = logscale ? log10f(mn > 0 ? mn : 1e-12f) : mn;
		float tmx = logscale ? log10f(mx > 0 ? mx : 1e-12f) : mx;
		float trange = tmx - tmn;
		int px = -1, py = 0;
		for (int i = 0; i < n; i++) {
			float tv = logscale ? log10f(s[i] > 0 ? s[i] : 1e-12f) : s[i];
			float nrm = trange > 1e-9f ? (tv - tmn) / trange : 0.5f;
			int cx = gx + (gw - 1) * i / (n - 1);
			int cy = gy + gh - 1 - (int)(nrm * (float)(gh - 1));
			if (px >= 0)
				hud_line(b, W, H, px, py, cx, cy, cr, cg, cb, 255);
			px = cx;
			py = cy;
		}
		char ln[64], left_axis[24];
		/* Last sample in this series, whose endpoint can lag behind wall time. */
		if (logscale)
			snprintf(ln, sizeof ln, "%.2e %s", (double)s[n - 1], unit);
		else if (metric == 4)
			snprintf(ln, sizeof ln, "KP %.2f", (double)s[n - 1]);
		else
			snprintf(ln, sizeof ln, "%.1f %s", (double)s[n - 1], unit);
		t8_text(b, W, H, gx + 8, gy + 6, ln, sc, cr, cg, cb, 255);
		/* y-axis max/min */
		if (logscale) snprintf(ln, sizeof ln, "%.0e", (double)mx);
		else snprintf(ln, sizeof ln, "%.0f", (double)mx);
		t8_text(b, W, H, 4, gy - 4, ln, 1, 150, 145, 132, 255);
		if (logscale) snprintf(ln, sizeof ln, "%.0e", (double)mn);
		else snprintf(ln, sizeof ln, "%.0f", (double)mn);
		t8_text(b, W, H, 4, gy + gh - 10, ln, 1, 150, 145, 132, 255);
		/* time axis: metric-aware horizon (left) -> last sample (right) + sample count */
		if (metric == 4)
			snprintf(left_axis, sizeof left_axis, "-%d MIN", n > 1 ? n - 1 : n);
		else
			snprintf(left_axis, sizeof left_axis, "%s", axis_left);
		t8_text(b, W, H, gx, gy + gh + 6, left_axis, ssc, 110, 106, 96, 255);
		t8_text(b, W, H, gx + gw - t8_text_w("LAST", ssc), gy + gh + 6, "LAST", ssc, cr, cg, cb, 255);
		snprintf(ln, sizeof ln, "%d SAMPLES", n);
		t8_text(b, W, H, gx + (gw - t8_text_w(ln, 1)) / 2, gy + gh + 6, ln, 1, 110, 106, 96, 255);
	} else {
		t8_text(b, W, H, gx + 12, gy + gh / 2 - 4, "ACQUIRING SERIES...", ssc, 232, 163, 61, 255);
	}

	hud_marker(f, b, W, H);
	hud_blit(f, W, H, next);
}

static void fcv_video_render(void *data, gs_effect_t *effect)
{
	UNUSED_PARAMETER(effect);
	fractisynth_console_data_t *f = data;
	if (f->feed > 5.5f) { /* feed 6 = Solar Graph (realtime NOAA time-series) */
		fcv_render_graph(f);
		return;
	}
	if (f->feed > 4.5f) { /* feed 5 = Telemetry HUD (CPU-rendered data panel) */
		fcv_render_hud(f);
		return;
	}
	if (!f->effect)
		return;

	/* Live transducer state (fail-closed: zero until locked). */
	float phase = 0.0f;
	if (!swo_read(&phase))
		phase = 0.0f;
	float lock = 0.0f, wind_phase = 0.0f;
	gateway_read(&lock, &wind_phase);
	float audio_rms = 0.0f, audio_peak = 0.0f, audio_reactivity = 0.0f;
	bool audio_active = false;
	audio_envelope_read(&audio_rms, &audio_peak, &audio_reactivity, &audio_active);
	UNUSED_PARAMETER(audio_active);

	if (f->p_swo_phase)
		gs_effect_set_float(f->p_swo_phase, phase);
	if (f->p_lock_strength)
		gs_effect_set_float(f->p_lock_strength, lock);
	if (f->p_wind_phase)
		gs_effect_set_float(f->p_wind_phase, wind_phase);
	if (f->p_egs_key)
		gs_effect_set_float(f->p_egs_key, EGS_GATEWAY_KEY);
	if (f->p_audio_rms)
		gs_effect_set_float(f->p_audio_rms, audio_rms);
	if (f->p_audio_peak)
		gs_effect_set_float(f->p_audio_peak, audio_peak);
	if (f->p_audio_reactivity)
		gs_effect_set_float(f->p_audio_reactivity, audio_reactivity);
	if (f->p_elapsed)
		gs_effect_set_float(f->p_elapsed, f->elapsed);
	if (f->p_uv_size) {
		struct vec2 sz;
		vec2_set(&sz, (float)f->width, (float)f->height);
		gs_effect_set_vec2(f->p_uv_size, &sz);
	}
	/* user configuration → shader */
	if (f->p_feed)
		gs_effect_set_float(f->p_feed, f->feed);
	if (f->p_chroma)
		gs_effect_set_float(f->p_chroma, f->chroma);
	if (f->p_hue_cycle)
		gs_effect_set_float(f->p_hue_cycle, f->hue_cycle);
	if (f->p_theme)
		gs_effect_set_float(f->p_theme, f->theme);
	if (f->p_anim_speed)
		gs_effect_set_float(f->p_anim_speed, f->anim_speed);
	if (f->p_intensity)
		gs_effect_set_float(f->p_intensity, f->intensity);
	if (f->p_fringe_density)
		gs_effect_set_float(f->p_fringe_density, f->fringe_density);
	if (f->p_show_ring)
		gs_effect_set_float(f->p_show_ring, f->show_ring);
	if (f->p_show_spiral)
		gs_effect_set_float(f->p_show_spiral, f->show_spiral);
	if (f->p_show_fringes)
		gs_effect_set_float(f->p_show_fringes, f->show_fringes);
	if (f->p_show_grid)
		gs_effect_set_float(f->p_show_grid, f->show_grid);
	if (f->p_show_hex)
		gs_effect_set_float(f->p_show_hex, f->show_hex);
	if (f->p_show_dot)
		gs_effect_set_float(f->p_show_dot, f->show_dot);
	if (f->p_show_tabs)
		gs_effect_set_float(f->p_show_tabs, f->show_tabs);
	if (f->p_layer_visible_mask)
		gs_effect_set_float(f->p_layer_visible_mask, f->layer_visible_mask);
	if (f->p_marker_x)
		gs_effect_set_float(f->p_marker_x, f->marker_x);
	if (f->p_marker_y)
		gs_effect_set_float(f->p_marker_y, f->marker_y);
	if (f->p_marker_age)
		gs_effect_set_float(f->p_marker_age, f->marker_age);

	/* Draw the procedural console via the custom effect (OBS color_source
	 * technique pattern). Guard the technique lookup and keep render state balanced. */
	gs_technique_t *tech = gs_effect_get_technique(f->effect, "Draw");
	if (!tech)
		return;

	const bool prev_srgb = gs_framebuffer_srgb_enabled();
	gs_enable_framebuffer_srgb(true);
	gs_blend_state_push();
	gs_reset_blend_state();

	gs_technique_begin(tech);
	gs_technique_begin_pass(tech, 0);
	gs_draw_sprite(NULL, 0, f->width, f->height);
	gs_technique_end_pass(tech);
	gs_technique_end(tech);

	gs_blend_state_pop();
	gs_enable_framebuffer_srgb(prev_srgb);
}

/*
 * Interactive target selection: when targets are shown, a left-click in the top
 * ~9% maps to one of seven feeds, the left rail toggles feed-layer visibility,
 * and the remaining canvas drops a transient marker. Interaction is delivered via
 * OBS's Interact window / interactive projector. Fail-safe: invalid clicks or
 * hidden targets are ignored.
 */
static void fcv_mouse_click(void *data, const struct obs_mouse_event *event, int32_t type,
			    bool mouse_up, uint32_t click_count)
{
	UNUSED_PARAMETER(click_count);
	fractisynth_console_data_t *f = data;
	if (!event || type != MOUSE_LEFT || !mouse_up || f->show_tabs < 0.5f)
		return;
	if (f->width == 0 || f->height == 0)
		return;
	float x = (float)event->x, y = (float)event->y;
	if (!isfinite(x) || !isfinite(y))
		return;
	if (x < 0.0f || y < 0.0f || x >= (float)f->width || y >= (float)f->height)
		return;

	obs_data_t *s = obs_source_get_settings(f->context);
	if (y < (float)f->height * FCV_TAB_HEIGHT_FRAC) {
		enum fcv_target_action action = TargetActionFeed;
		UNUSED_PARAMETER(action);
		int cell = (int)(x / (float)f->width * FCV_TAB_CELLS);
		if (cell < 0)
			cell = 0;
		if (cell >= FCV_FEED_COUNT)
			cell = FCV_FEED_COUNT - 1;
		obs_data_set_int(s, "feed", cell);
		obs_source_update(f->context, s);
	} else if (x < (float)f->width * FCV_LAYER_RAIL_WIDTH_FRAC) {
		enum fcv_target_action action = TargetActionLayerToggle;
		UNUSED_PARAMETER(action);
		float usable = (float)f->height * (1.0f - FCV_TAB_HEIGHT_FRAC);
		int idx = (int)((y - (float)f->height * FCV_TAB_HEIGHT_FRAC) / usable * (float)FCV_FEED_COUNT);
		if (idx < 0)
			idx = 0;
		if (idx >= FCV_FEED_COUNT)
			idx = FCV_FEED_COUNT - 1;
		int mask = (int)(f->layer_visible_mask + 0.5f);
		mask ^= (1 << idx);
		f->layer_visible_mask = (float)mask;
		obs_data_set_double(s, "layer_visible_mask", (double)f->layer_visible_mask);
		obs_source_update(f->context, s);
	} else {
		enum fcv_target_action action = TargetActionMarker;
		UNUSED_PARAMETER(action);
		f->marker_x = x / (float)f->width;
		f->marker_y = y / (float)f->height;
		f->marker_age = 0.001f;
	}
	obs_data_release(s);
}

static struct obs_source_info fractisynth_console_source = {
	.id = "fractisynth_console",
	.type = OBS_SOURCE_TYPE_INPUT,
	.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_CUSTOM_DRAW | OBS_SOURCE_SRGB |
			OBS_SOURCE_INTERACTION,
	.get_name = fcv_get_name,
	.create = fcv_create,
	.destroy = fcv_destroy,
	.update = fcv_update,
	.get_defaults = fcv_defaults,
	.get_properties = fcv_properties,
	.video_render = fcv_video_render,
	.video_tick = fcv_video_tick,
	.get_width = fcv_get_width,
	.get_height = fcv_get_height,
	.mouse_click = fcv_mouse_click,
	.icon_type = OBS_ICON_TYPE_CUSTOM,
};

/* ================================================================== */
/*  Module lifecycle                                                   */
/* ================================================================== */

MODULE_EXPORT const char *obs_module_name(void)
{
	return "FractiSynth";
}

MODULE_EXPORT const char *obs_module_description(void)
{
	return "Golden-ratio (EGS φ) transducer: φ-scaled video calibration + soft-limiter "
	       "audio, calibrated by live solar telemetry.";
}

bool obs_module_load(void)
{
	obs_register_source(&fractisynth_video_filter);
	obs_register_source(&fractisynth_audio_filter);
	obs_register_source(&fractisynth_inspector_filter);
	obs_register_source(&fractisynth_console_source);
#ifdef HAVE_CURL
	/* curl_global_init is NOT thread-safe — call it once here, on the OBS
	 * load thread, before spawning the worker (never from the worker). */
	curl_global_init(CURL_GLOBAL_DEFAULT);
#endif
	telemetry_thread_start();
	blog(LOG_INFO, "[fractisynth] loaded (φ=%.11f)", (double)EGS_PHI);
	return true;
}

void obs_module_unload(void)
{
	telemetry_thread_stop();
#ifdef HAVE_CURL
	/* Worker is joined; tear down process-global curl state exactly once. */
	curl_global_cleanup();
#endif
	blog(LOG_INFO, "[fractisynth] unloaded");
}
