/*
 * rtsw_parser.h — dependency-free NOAA RTSW object-feed parser.
 *
 * The functions are static so the native plugin can include this small mirror
 * without adding a JSON runtime dependency. A standalone C harness can include
 * the same header for behavioral parity tests; the production call sites pass
 * the exact freshness bound used by the telemetry thread.
 */
#ifndef SYNTHOBS_RTSW_PARSER_H
#define SYNTHOBS_RTSW_PARSER_H

#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdbool.h>
#include <string.h>
#include <time.h>

static bool synthobs_read_digits(const char **text, int count, int *out)
{
	int value = 0;
	const char *cursor = *text;
	for (int i = 0; i < count; i++) {
		if (*cursor < '0' || *cursor > '9')
			return false;
		value = 10 * value + (*cursor++ - '0');
	}
	*text = cursor;
	*out = value;
	return true;
}

static bool synthobs_consume(const char **text, char expected)
{
	if (**text != expected)
		return false;
	(*text)++;
	return true;
}

/* Accept a UTC calendar date or an extended ISO timestamp with optional fraction and offset. */
static bool synthobs_parse_timestamp(const char *raw, double *out)
{
	int year, month, day;
	if (!raw || !synthobs_read_digits(&raw, 4, &year) || !synthobs_consume(&raw, '-') ||
	    !synthobs_read_digits(&raw, 2, &month) || !synthobs_consume(&raw, '-') ||
	    !synthobs_read_digits(&raw, 2, &day) || year < 1970 || month < 1 || month > 12 ||
	    day < 1)
		return false;
	static const int month_days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
	bool leap = year % 4 == 0 && (year % 100 != 0 || year % 400 == 0);
	if (day > month_days[month - 1] + (month == 2 && leap))
		return false;

	int hour = 0, minute = 0, second = 0, offset = 0;
	double fraction = 0.0;
	if (*raw != '\0') {
		if ((!synthobs_consume(&raw, 'T') && !synthobs_consume(&raw, ' ')) ||
		    !synthobs_read_digits(&raw, 2, &hour) || !synthobs_consume(&raw, ':') ||
		    !synthobs_read_digits(&raw, 2, &minute) || !synthobs_consume(&raw, ':') ||
		    !synthobs_read_digits(&raw, 2, &second) || hour > 23 || minute > 59 || second > 59)
			return false;
		if (synthobs_consume(&raw, '.')) {
			if (*raw < '0' || *raw > '9')
				return false;
			for (double place = 0.1; *raw >= '0' && *raw <= '9'; place *= 0.1)
				fraction += (*raw++ - '0') * place;
		}
		if (*raw == '+' || *raw == '-') {
			int sign = *raw++ == '+' ? 1 : -1;
			int offset_hour, offset_minute = 0;
			if (!synthobs_read_digits(&raw, 2, &offset_hour))
				return false;
			if ((synthobs_consume(&raw, ':') || (*raw >= '0' && *raw <= '9')) &&
			    !synthobs_read_digits(&raw, 2, &offset_minute))
				return false;
			if (offset_hour > 23 || offset_minute > 59)
				return false;
			offset = sign * (3600 * offset_hour + 60 * offset_minute);
		} else {
			synthobs_consume(&raw, 'Z');
		}
		if (*raw != '\0')
			return false;
	}

	struct tm parsed = {0};
	parsed.tm_year = year - 1900;
	parsed.tm_mon = month - 1;
	parsed.tm_mday = day;
	parsed.tm_hour = hour;
	parsed.tm_min = minute;
	parsed.tm_sec = second;
#if defined(_WIN32)
	time_t observed = _mkgmtime(&parsed);
#else
	time_t observed = timegm(&parsed);
#endif
	if (observed == (time_t)-1)
		return false;
	*out = (double)observed - offset + fraction;
	return true;
}

static bool synthobs_observation_is_fresh(double observed, double max_age_seconds)
{
	if (!isfinite(max_age_seconds) || max_age_seconds < 0.0)
		return false;
	double age = (double)time(NULL) - observed;
	return age <= max_age_seconds && age >= -max_age_seconds;
}

static inline bool synthobs_timestamp_is_fresh(const char *raw, double max_age_seconds)
{
	double observed;
	return synthobs_parse_timestamp(raw, &observed) &&
	       synthobs_observation_is_fresh(observed, max_age_seconds);
}

/* NOAA supplies a flat array of records. A partial download must not
 * promote an old prefix to a current measurement. */
static bool synthobs_record_array(const char *json)
{
	if (!json)
		return false;
	const char *p = json + strspn(json, " \r\n\t");
	if (*p++ != '[')
		return false;
	for (;;) {
		p += strspn(p, " \r\n\t");
		if (*p != '{')
			return false;
		const char *end = strpbrk(p + 1, "{}");
		if (!end || *end != '}')
			return false;
		p = end + 1;
		p += strspn(p, " \r\n\t");
		if (*p == ']') {
			p++;
			return p[strspn(p, " \r\n\t")] == '\0';
		}
		if (*p++ != ',')
			return false;
	}
}

static const char *synthobs_json_object_end(const char *obj)
{
	return obj ? strchr(obj, '}') : NULL;
}

/* Flat NOAA records only. Require exactly one colon and a complete value. */
static const char *synthobs_json_value(const char *obj, const char *oend, const char *key)
{
	if (!obj || !oend || !key)
		return NULL;
	char needle[64];
	int len = snprintf(needle, sizeof(needle), "\"%s\"", key);
	if (len <= 0 || (size_t)len >= sizeof(needle))
		return NULL;
	const char *p = strstr(obj, needle);
	if (!p || p >= oend || oend - p < len)
		return NULL;
	p += len;
	p += strspn(p, " \r\n\t");
	if (p >= oend || *p++ != ':')
		return NULL;
	p += strspn(p, " \r\n\t");
	return p < oend ? p : NULL;
}

static bool synthobs_json_value_end(const char *p, const char *oend)
{
	p += strspn(p, " \r\n\t");
	return p == oend || (p < oend && *p == ',');
}

static int synthobs_json_string_field(const char *obj, const char *oend, const char *key,
					     char *out, size_t outsz)
{
	const char *p = synthobs_json_value(obj, oend, key);
	if (!p || !out || outsz == 0 || *p++ != '"')
		return 0;
	size_t n = 0;
	while (p < oend && *p && *p != '"' && n + 1 < outsz)
		out[n++] = *p++;
	out[n] = '\0';
	return n > 0 && p < oend && *p == '"' && synthobs_json_value_end(p + 1, oend);
}

static int synthobs_json_number_field(const char *obj, const char *oend, const char *key,
					      float *out)
{
	const char *p = synthobs_json_value(obj, oend, key);
	if (!p || !out)
		return 0;
	bool quoted = *p == '"';
	if (quoted)
		p++;
	char *end = NULL;
	float value = strtof(p, &end);
	if (end == p || end > oend || !isfinite(value))
		return 0;
	if (quoted && (end >= oend || *end++ != '"'))
		return 0;
	if (!synthobs_json_value_end(end, oend))
		return 0;
	*out = value;
	return 1;
}

static int synthobs_json_bool_field_is_true(const char *obj, const char *oend,
						 const char *key)
{
	const char *p = synthobs_json_value(obj, oend, key);
	return p && oend - p >= 4 && strncmp(p, "true", 4) == 0 &&
	       synthobs_json_value_end(p + 4, oend);
}

static float synthobs_extract_rtsw_wind_observation(const char *json, double max_age_seconds,
						    double *observed_at)
{
	if (!synthobs_record_array(json) || !isfinite(max_age_seconds) || max_age_seconds < 0.0)
		return -1.0f;
	float latest_speed = -1.0f;
	double latest_time = 0.0;
	bool have_latest = false;
	const char *p = json;
	while ((p = strchr(p, '{')) != NULL) {
		const char *oend = synthobs_json_object_end(p);
		if (!oend)
			break;
		char time_tag[64] = {0};
		double observed;
		if (synthobs_json_bool_field_is_true(p, oend, "active") &&
		    synthobs_json_string_field(p, oend, "time_tag", time_tag, sizeof(time_tag)) &&
		    synthobs_parse_timestamp(time_tag, &observed) &&
		    (!have_latest || observed >= latest_time)) {
			float speed;
			bool valid = synthobs_json_number_field(p, oend, "proton_speed", &speed) &&
				     speed > 0.0f;
			if (!valid || (have_latest && observed == latest_time && speed != latest_speed))
				latest_speed = -1.0f;
			else
				latest_speed = speed;
			have_latest = true;
			latest_time = observed;
		}
		p = oend + 1;
	}
	if (!have_latest || !synthobs_observation_is_fresh(latest_time, max_age_seconds))
		return -1.0f;
	if (observed_at && latest_speed > 0.0f)
		*observed_at = latest_time;
	return latest_speed;
}

static inline float synthobs_extract_rtsw_wind_speed(const char *json, double max_age_seconds)
{
	return synthobs_extract_rtsw_wind_observation(json, max_age_seconds, NULL);
}

static int synthobs_parse_rtsw_plasma_series(const char *json, float *density, float *speed,
						      float *temp, int max, double max_age_seconds)
{
	if (!synthobs_record_array(json) || !density || !speed || !temp || max <= 0 || !isfinite(max_age_seconds) ||
	    max_age_seconds < 0.0)
		return 0;
	int n = 0;
	const double now = (double)time(NULL);
	double times[256];
	if (max > (int)(sizeof(times) / sizeof(times[0])))
		max = (int)(sizeof(times) / sizeof(times[0]));
	const char *p = json;
	while (n < max && (p = strchr(p, '{')) != NULL) {
		const char *oend = synthobs_json_object_end(p);
		if (!oend)
			break;
		char time_tag[64] = {0};
		double observed;
		float d = 0.0f, s = 0.0f, t = 0.0f;
		if (synthobs_json_bool_field_is_true(p, oend, "active") &&
		    synthobs_json_string_field(p, oend, "time_tag", time_tag, sizeof(time_tag)) &&
		    synthobs_json_number_field(p, oend, "proton_density", &d) &&
		    synthobs_json_number_field(p, oend, "proton_speed", &s) &&
		    synthobs_json_number_field(p, oend, "proton_temperature", &t) && s > 0.0f &&
		    isfinite(d) && isfinite(s) && isfinite(t) &&
		    synthobs_parse_timestamp(time_tag, &observed) &&
		    observed <= now && now - observed <= max_age_seconds) {
			int insert_at = n;
			while (insert_at > 0 && times[insert_at - 1] > observed) {
				times[insert_at] = times[insert_at - 1];
				density[insert_at] = density[insert_at - 1];
				speed[insert_at] = speed[insert_at - 1];
				temp[insert_at] = temp[insert_at - 1];
				insert_at--;
			}
			times[insert_at] = observed;
			density[insert_at] = d;
			speed[insert_at] = s;
			temp[insert_at] = t;
			n++;
		}
		p = oend + 1;
	}
	return n;
}

#endif /* SYNTHOBS_RTSW_PARSER_H */
