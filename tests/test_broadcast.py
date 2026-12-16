"""Audience graphics use measured inputs, a real loopback source and deterministic clocks."""
from datetime import timedelta
from http.client import HTTPConnection
import json
import random
from threading import Thread

import pytest

from synthobs import telemetry as t
from synthobs.broadcast import WindFeed, wind_reading
from synthobs.engine import SynthEngine
from synthobs.gateway import gateway_filter
from synthobs.swo import SolarWavefieldOscillator
from synthobs_stream.health import Sample
from synthobs_stream.__main__ import ASSETS, CAPTURE, VIEWS, local_server, main, page

ROWS = json.loads(ASSETS.joinpath("replay.json").read_bytes())


def test_replay_is_a_measurement_and_model_pair():
    reading = wind_reading(list(reversed(ROWS)), CAPTURE)
    assert reading.observed == CAPTURE
    assert reading.speed == 416.7
    assert len(reading.series) == 61
    assert reading.series[0][1] == 412.9
    model = gateway_filter(reading.speed)
    assert reading.display("replay")["lock"] == model.lock_strength
    assert reading.display("replay")["phase"] == model.phase_bias_rad


def test_dropout_watchdog_and_recovery():
    blank = WindFeed()
    assert blank.poll(None, CAPTURE).display(CAPTURE) == {"status": "waiting"}
    feed = blank.poll(ROWS, CAPTURE)
    assert feed.display(CAPTURE)["status"] == "current"
    assert feed.display(CAPTURE + timedelta(seconds=89))["expiresIn"] == 1
    for seconds in (-1, 90, 600):
        assert feed.display(CAPTURE + timedelta(seconds=seconds))["status"] == "hold"
    for bad in (None, b"bad", ROWS[:-1], [dict(ROWS[-1], active="true")]):
        held = feed.poll(bad, CAPTURE)
        assert held.display(CAPTURE)["status"] == "hold"
        assert held.last is feed.last
        assert held.poll(ROWS, CAPTURE).display(CAPTURE)["status"] == "current"
    late = CAPTURE + timedelta(seconds=588)
    assert feed.poll(ROWS, late).display(late)["expiresIn"] == 12


@pytest.mark.parametrize("payload", [
    None, [], {}, ["wrong"], [dict(ROWS[-1], proton_speed=0.01)],
    [dict(ROWS[-1], active=1)], [dict(ROWS[-1], proton_speed=float("inf"))],
    [dict(ROWS[-1], proton_speed=None)], [*ROWS, dict(ROWS[-1], proton_speed=420)],
])
def test_rejected_wind(payload):
    with pytest.raises(t.TelemetryUnavailable):
        wind_reading(payload, CAPTURE)


def test_series_preserves_gaps_and_disallows_future_and_stale_samples():
    for seconds in (-1, 601):
        with pytest.raises(t.TelemetryUnavailable):
            wind_reading(ROWS, CAPTURE + timedelta(seconds=seconds))
    rows = [*ROWS, dict(ROWS[-1], time_tag=None)]
    rows[3] = dict(rows[3], proton_speed=None)
    assert len(wind_reading(rows, CAPTURE).series) == 60
    before = dict(ROWS[0], time_tag="2026-12-15T18:42:00")
    assert len(wind_reading(rows+[before], CAPTURE).series) == 60


def test_seeded_updates_never_replace_valid_data_with_invalid_speed():
    rng = random.Random(0x501A)
    feed = WindFeed().poll(ROWS, CAPTURE)
    for _ in range(512):
        speed = rng.choice([None, True, {}, 10**401, "NaN", -1, 0, 10000, "incorrect"])
        attempt = feed.poll([dict(ROWS[-1], proton_speed=speed)], CAPTURE)
        assert attempt.last is feed.last and not attempt.valid
        assert attempt.display(CAPTURE)["speed"] == 416.7


@pytest.mark.parametrize("parse", [
    t.parse_noaa_solar_regions, t.parse_noaa_f107_flux, t.telemetry_from_payload,
    t.parse_noaa_solar_wind, t.parse_noaa_plasma_series, t.parse_noaa_xray_flux, t.parse_noaa_kp_index,
])
def test_bad_json_uses_the_telemetry_failure_path(parse):
    for raw in (b"\xff", "[" * 5000 + "]" * 5000):
        with pytest.raises(t.TelemetryUnavailable):
            parse(raw)


def test_utc_overflow_and_bad_encoding_retain_calibration():
    engine = SynthEngine()
    for raw in (b"\xff", {"time_tag": "0001-01-01T00:00:00+01:00", "flux": 10, "sunspots": 1}):
        assert engine.update(t.SolarTelemetry(93, 5, "manual", CAPTURE))
        prior = engine.phase_vector
        assert not engine.update_from_fetch(lambda: t.telemetry_from_payload(raw))
        assert engine.state().holding and engine.phase_vector == prior


def test_oscillator_overflow_and_underflow_retain_last_good_vector():
    swo = SolarWavefieldOscillator()
    assert swo.calibrate(93, 5) and swo.lock_gateway(416.7)
    vector, lock = swo.hold_vector(), swo.gateway
    for flux, spots in ((93, 10**400), (10**400, 2), (5e-324, 3)):
        assert not swo.calibrate(flux, spots)
        assert swo.hold_vector() == vector
    assert not swo.lock_gateway(10**400)
    assert swo.gateway == lock


def test_export_is_local_and_never_replaces_a_directory(tmp_path):
    dest = tmp_path / "show"
    main(["--export", str(dest)])
    assert {p.name for p in dest.iterdir()} == {"eclipse.png", *(v+".html" for v in VIEWS)}
    for name in VIEWS:
        raw = (dest / (name + ".html")).read_bytes()
        if name in ("standby","closing"):
            assert b"416.7" not in raw and raw == page(name, replay=False)
            if name == "closing":
                assert b"NOAA SWPC" in raw and b"<script" not in raw
            continue
        assert b'"status":"replay"' in raw and b'__INITIAL__' not in raw
        assert b"https://" not in raw and b"416.7" in raw
        assert b"416.7" not in page(name, replay=False)
    with pytest.raises(SystemExit):
        main(["--export", str(dest)])
    with pytest.raises(ValueError):
        page("state", replay=True)


def test_loopback_is_read_only_with_no_archived_fallback(monkeypatch, httpserver):
    from threading import Event
    from time import monotonic, sleep
    from werkzeug.wrappers import Response
    from synthobs_stream import reader
    from synthobs_stream.__main__ import poll, utcnow

    stop = Event()

    def late_response(request):
        stop.set()
        return Response(json.dumps(ROWS), mimetype="application/json")

    # Exercise real HTTP even when shutdown occurs before the response arrives.
    httpserver.expect_oneshot_request("/late").respond_with_handler(late_response)
    monkeypatch.setattr("synthobs_stream.__main__.NOAA_SOLAR_WIND_URL", httpserver.url_for("/late"))
    with local_server(0) as closing:
        initial = closing.sample
        worker = Thread(target=poll, args=(closing, stop), daemon=True)
        worker.start()
        try:
            assert stop.wait(4)
        finally:
            stop.set()
            worker.join(9)
        assert not worker.is_alive() and closing.sample is initial

    offset = utcnow() - CAPTURE
    current = [{**row, "time_tag": (t._plasma_record_time(row) + offset).isoformat()}
               for row in ROWS]
    httpserver.expect_oneshot_request("/wind").respond_with_json(current)
    monkeypatch.setattr("synthobs_stream.__main__.NOAA_SOLAR_WIND_URL", httpserver.url_for("/wind"))
    with reader(0) as owned:
        port = owned.server_port
        with pytest.raises(OSError), reader(port):
            pytest.fail("A second reader took the same address")
        deadline = monotonic() + 4
        while owned.sample.tick is None and monotonic() < deadline:
            sleep(0.01)
        assert owned.sample.feed.last.speed == 416.7
        client = HTTPConnection(*owned.server_address, timeout=3)
        try:
            client.request("GET", "/health.json")
            assert json.loads(client.getresponse().read())["reason"] == "fresh"
            client.request("GET", "/state.json")
            assert json.loads(client.getresponse().read())["speed"] == 416.7
        finally:
            client.close()
    with local_server(port) as reopened:
        assert reopened.server_port == port

    with local_server(0) as server:
        thread = Thread(target=server.serve_forever, args=(0.01,), daemon=True)
        thread.start()
        try:
            def request(path, status, method="GET", **headers):
                conn = HTTPConnection(*server.server_address, timeout=3)
                try:
                    conn.request(method, path, headers=headers)
                    response = conn.getresponse()
                    assert response.status == status
                    return response.read()
                finally:
                    conn.close()

            assert json.loads(request("/state.json", 200)) == {"status": "waiting"}
            assert json.loads(request("/health.json", 200))["reason"] == "starting"
            request("/health.json", 403, Host="other.example")
            request("/health.json", 501, method="POST")
            assert request("/closing", 200) == page("closing", replay=True)
            sample = Sample().accept(ROWS, CAPTURE, 100)
            state, health = sample.snapshot(CAPTURE, 150)
            assert state["expiresIn"] == health["expiresIn"] == 40
            assert health["samples"] == 61 and health["status"] == "current"
            for delta, tick, reason in [(0,190,"poll_expired"),(600,101,"observation_expired"),
                                        (-1,101,"clock"),(0,99,"clock")]:
                state, health = sample.snapshot(CAPTURE+timedelta(seconds=delta),tick)
                assert state["status"] == health["status"] == "hold"
                assert health["reason"] == reason and health["expiresIn"] == 0
            _, suspended = sample.snapshot(CAPTURE+timedelta(seconds=100),102)
            assert suspended["reason"] == "poll_expired" and suspended["pollAge"] == 100
            server.sample = sample.accept(None, CAPTURE, 120)
            info = json.loads(request("/health.json",200))
            assert info["reason"] == "poll_failed" and info["samples"] == 61
            assert json.loads(request("/state.json",200))["status"] == info["status"] == "hold"
            assert request("/wind", 200) == request("/", 200)
            assert request("/eclipse.png", 200).startswith(b"\x89PNG")
            request("/replay.json", 404)
            request("/wind", 403, Host="other.example")
            request("/wind", 501, method="POST")
        finally:
            server.shutdown()
            thread.join(2)
