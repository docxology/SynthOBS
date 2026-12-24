"""Telemetry ingestion tests (ISC-11..18) — real HTTP via pytest-httpserver."""

from __future__ import annotations

import json
import math
from datetime import datetime, timedelta, timezone

import pytest
from synthobs.telemetry import (
    DEFAULT_MAX_AGE_S,
    SolarTelemetry,
    TelemetryUnavailable,
    fetch_live_telemetry,
    parse_noaa_f107_flux,
    parse_noaa_plasma_series,
    parse_noaa_solar_wind,
    telemetry_from_payload,
)

pytest_httpserver = pytest.importorskip("pytest_httpserver")


def _now() -> datetime:
    return datetime(2026, 6, 10, 12, 0, 0, tzinfo=timezone.utc)


def _fresh_payload(**over) -> dict:
    base = {
        "flux": 130.4,
        "sunspots": 3,
        "time_tag": "2026-06-10T11:30:00Z",
        "regions": ["AR4465", "AR4464", "AR4456"],
    }
    base.update(over)
    return base


# --- dataclass / payload parsing ----------------------------------------
def test_telemetry_dataclass_fields() -> None:  # ISC-11
    t = telemetry_from_payload(_fresh_payload(), now=_now())
    assert isinstance(t, SolarTelemetry)
    assert t.flux == 130.4
    assert t.sunspots == 3
    assert t.regions == ("AR4465", "AR4464", "AR4456")
    assert t.observed_at.tzinfo is not None
    assert t.age_seconds(_now()) == pytest.approx(1800.0)


def test_payload_well_formed(httpserver) -> None:  # ISC-12, ISC-17
    httpserver.expect_request("/swo").respond_with_json(_fresh_payload())
    t = fetch_live_telemetry(httpserver.url_for("/swo"), now=_now())
    assert t.flux == 130.4 and t.sunspots == 3


def test_non_200_fails_closed(httpserver) -> None:  # ISC-13
    httpserver.expect_request("/swo").respond_with_data("nope", status=503)
    with pytest.raises(TelemetryUnavailable):
        fetch_live_telemetry(httpserver.url_for("/swo"), now=_now())


def test_malformed_json_fails_closed(httpserver) -> None:  # ISC-14
    httpserver.expect_request("/swo").respond_with_data("{not json", status=200)
    with pytest.raises(TelemetryUnavailable):
        fetch_live_telemetry(httpserver.url_for("/swo"), now=_now())


def test_empty_body_fails_closed(httpserver) -> None:  # ISC-14
    httpserver.expect_request("/swo").respond_with_data("", status=200)
    with pytest.raises(TelemetryUnavailable):
        fetch_live_telemetry(httpserver.url_for("/swo"), now=_now())


@pytest.mark.parametrize("flux", [0, -1, -130.4])
def test_nonpositive_flux_fails_closed(flux) -> None:  # ISC-15
    with pytest.raises(TelemetryUnavailable):
        telemetry_from_payload(_fresh_payload(flux=flux), now=_now())


@pytest.mark.parametrize("spots", [0, -1, -5])
def test_nonpositive_spots_fails_closed(spots) -> None:  # ISC-16
    with pytest.raises(TelemetryUnavailable):
        telemetry_from_payload(_fresh_payload(sunspots=spots), now=_now())


def test_missing_keys_fail_closed() -> None:
    with pytest.raises(TelemetryUnavailable):
        telemetry_from_payload({"flux": 100.0}, now=_now())
    with pytest.raises(TelemetryUnavailable):
        telemetry_from_payload("[]", now=_now())  # list, not dict


def test_stale_timestamp_fails_closed() -> None:  # ISC-18
    old = (_now() - timedelta(seconds=DEFAULT_MAX_AGE_S + 60)).isoformat()
    with pytest.raises(TelemetryUnavailable):
        telemetry_from_payload(_fresh_payload(time_tag=old), now=_now())


def test_future_timestamp_fails_closed() -> None:
    future = (_now() + timedelta(seconds=DEFAULT_MAX_AGE_S + 600)).isoformat()
    with pytest.raises(TelemetryUnavailable):
        telemetry_from_payload(_fresh_payload(time_tag=future), now=_now())


@pytest.mark.parametrize(
    "payload",
    [
        _fresh_payload(flux=True),
        _fresh_payload(sunspots=True),
        _fresh_payload(sunspots=3.9),
    ],
)
def test_boolean_and_fractional_counts_fail_closed(payload: dict) -> None:
    """JSON booleans are not measurements and counts must not be truncated."""
    with pytest.raises(TelemetryUnavailable):
        telemetry_from_payload(payload, now=_now())


@pytest.mark.parametrize("window", [math.nan, math.inf, -1.0, True])
def test_invalid_freshness_window_fails_closed(window) -> None:
    with pytest.raises(TelemetryUnavailable):
        telemetry_from_payload(_fresh_payload(), now=_now(), max_age_s=window)


@pytest.mark.parametrize("timeout", [math.nan, math.inf, 0.0, -1.0, True])
def test_invalid_http_timeout_fails_closed(timeout) -> None:
    with pytest.raises(TelemetryUnavailable):
        fetch_live_telemetry("https://example.invalid/swo", timeout=timeout, now=_now())


def test_malformed_time_tag_fails_closed() -> None:
    with pytest.raises(TelemetryUnavailable):
        telemetry_from_payload(_fresh_payload(time_tag="not-a-date"), now=_now())
    with pytest.raises(TelemetryUnavailable):
        telemetry_from_payload(_fresh_payload(time_tag=None), now=_now())


def test_connection_failure_fails_closed() -> None:
    # Nothing listening on this port → URLError → TelemetryUnavailable.
    with pytest.raises(TelemetryUnavailable):
        fetch_live_telemetry("http://127.0.0.1:1/swo", timeout=0.5, now=_now())


# --- NOAA F10.7 array parser --------------------------------------------
def test_parse_noaa_f107_latest() -> None:
    data = [
        {"time_tag": "2026-06-08T00:00:00", "flux": 120.0},
        {"time_tag": "2026-06-10T00:00:00", "flux": 131.7},
    ]
    flux, observed = parse_noaa_f107_flux(data)
    assert flux == 131.7
    assert observed.year == 2026 and observed.day == 10


def test_parse_noaa_f107_selects_latest_by_timestamp_not_position() -> None:
    # Records are shuffled (newest is NOT last) and include a duplicate time_tag.
    # Selecting by array position (data[-1]) would return the stale 118.0 reading;
    # parsing time_tags must return the 2026-06-10 value (135.9).
    data = [
        {"time_tag": "2026-06-10T00:00:00", "flux": 135.9},  # newest, mid-array
        {"time_tag": "2026-06-08T00:00:00", "flux": 120.0},  # duplicate day below
        {"time_tag": "2026-06-08T00:00:00", "flux": 121.0},
        {"time_tag": "2026-06-07T00:00:00", "flux": 118.0},  # oldest, but LAST
    ]
    flux, observed = parse_noaa_f107_flux(data)
    assert flux == 135.9
    assert observed.year == 2026 and observed.month == 6 and observed.day == 10


def test_parse_noaa_f107_as_text() -> None:
    text = json.dumps([{"time_tag": "2026-06-10T00:00:00Z", "flux": 99.5}])
    flux, _ = parse_noaa_f107_flux(text)
    assert flux == 99.5


@pytest.mark.parametrize("bad", ["[]", "not json", json.dumps([{"time_tag": "2026-06-10T00:00:00", "flux": 0}])])
def test_parse_noaa_f107_fails_closed(bad: str) -> None:
    with pytest.raises(TelemetryUnavailable):
        parse_noaa_f107_flux(bad)


@pytest.mark.parametrize(
    "data",
    [
        [{"time_tag": "2026-06-10T00:00:00"}],
        [{"time_tag": "2026-06-10T00:00:00", "flux": "x"}],
    ],
)
def test_parse_noaa_f107_missing_or_nonnumeric_flux_fails_closed(data: list[dict]) -> None:
    with pytest.raises(TelemetryUnavailable):
        parse_noaa_f107_flux(data)


def test_parse_noaa_f107_rejects_boolean_flux() -> None:
    with pytest.raises(TelemetryUnavailable):
        parse_noaa_f107_flux([{"time_tag": "2026-06-10T00:00:00", "flux": True}])


# --- non-finite (NaN/Inf) fail-closed regression (boundary leak the bare `<= 0.0`
#     guards missed; NaN/Inf are JSON-legal and slip past `x <= 0.0`) --------------
_NONFINITE = ["NaN", "Infinity", "-Infinity"]


@pytest.mark.parametrize("tok", _NONFINITE)
def test_telemetry_from_payload_rejects_nonfinite_flux(tok: str) -> None:
    # Build the JSON by hand so the literal NaN/Infinity reaches json.loads, which
    # accepts them by default — the exact path a malformed NOAA feed would take.
    raw = '{"flux": %s, "sunspots": 3, "time_tag": "2026-06-10T11:30:00Z"}' % tok
    with pytest.raises(TelemetryUnavailable):
        telemetry_from_payload(raw, now=_now())


@pytest.mark.parametrize("tok", _NONFINITE)
def test_parse_noaa_f107_rejects_nonfinite_flux(tok: str) -> None:
    raw = '[{"time_tag": "2026-06-10T00:00:00", "flux": %s}]' % tok
    with pytest.raises(TelemetryUnavailable):
        parse_noaa_f107_flux(raw)


@pytest.mark.parametrize("tok", _NONFINITE)
def test_parse_noaa_solar_wind_rejects_nonfinite_speed(tok: str) -> None:
    raw = (
        '[{"time_tag":"2026-06-10T11:59:00Z","active":true,'
        '"proton_density":5.0,"proton_speed":%s,"proton_temperature":1.0e5}]' % tok
    )
    with pytest.raises(TelemetryUnavailable):
        parse_noaa_solar_wind(raw, now=_now())


def test_parse_noaa_solar_wind_accepts_current_rtsw_object_schema() -> None:
    feed = [
        {
            "time_tag": "2026-06-10T11:59:00",
            "active": False,
            "proton_speed": 999.0,
            "proton_density": 99.0,
            "proton_temperature": 1.0,
        },
        {
            "time_tag": "2026-06-10T11:58:00",
            "active": True,
            "proton_speed": 420.0,
            "proton_density": 5.5,
            "proton_temperature": 100000,
        },
    ]

    wind = parse_noaa_solar_wind(feed, now=_now())

    assert wind.speed_kms == 420.0
    assert wind.density == 5.5
    assert wind.observed_at.isoformat() == "2026-06-10T11:58:00+00:00"


@pytest.mark.parametrize("flag", [None, False, 0, 1, "true", "false"])
def test_rtsw_parsers_require_explicit_json_true_active(flag) -> None:
    row = {
        "time_tag": "2026-06-10T11:59:00Z",
        "active": flag,
        "proton_density": 5.0,
        "proton_speed": 420.0,
        "proton_temperature": 1.0e5,
    }
    with pytest.raises(TelemetryUnavailable):
        parse_noaa_solar_wind([row], now=_now())
    with pytest.raises(TelemetryUnavailable):
        parse_noaa_plasma_series([row], now=_now())


def test_rtsw_parsers_reject_row_without_active_field() -> None:
    row = {
        "time_tag": "2026-06-10T11:59:00Z",
        "proton_density": 5.0,
        "proton_speed": 420.0,
        "proton_temperature": 1.0e5,
    }
    with pytest.raises(TelemetryUnavailable):
        parse_noaa_solar_wind([row], now=_now())
    with pytest.raises(TelemetryUnavailable):
        parse_noaa_plasma_series([row], now=_now())


@pytest.mark.parametrize("tok", _NONFINITE)
def test_parse_noaa_solar_wind_nonfinite_density_held_to_none(tok: str) -> None:
    raw = (
        '[{"time_tag":"2026-06-10T11:59:00Z","active":true,'
        '"proton_density":%s,"proton_speed":420.0,"proton_temperature":1.0e5}]' % tok
    )
    wind = parse_noaa_solar_wind(raw, now=_now())
    assert wind.speed_kms == 420.0
    assert wind.density is None  # non-finite optional field fails closed to held/None
