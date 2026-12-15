"""Compile the exact primary poll writer and clock checks without loading OBS."""

from pathlib import Path
import re
import shutil
import subprocess

import pytest


NATIVE = Path(__file__).resolve().parents[1] / "plugin" / "fractisynth" / "src"


def test_native_poll_dropout_recovery_and_expiry(tmp_path: Path) -> None:
    cc = shutil.which("cc") or shutil.which("clang") or shutil.which("gcc")
    if not cc:
        pytest.skip("native poll checks need a C compiler")
    src = (NATIVE / "fractisynth.c").read_text(encoding="utf-8")
    names = (
        "EGS_PHI|EGS_GATEWAY_KEY|REFERENCE_SOLAR_WIND_KMS|M_TWO_PI|"
        "TELEMETRY_POLL_SECONDS|POLL_TIMEOUT_SECONDS|"
        "TELEMETRY_MAX_AGE_SECONDS|REGIONS_MAX_AGE_SECONDS"
    )
    constants = re.findall(rf"^#define (?:{names}) .+$", src, re.MULTILINE)
    state = src[src.index("typedef struct fractisynth_swo {"):src.index("static fractisynth_swo_t g_swo")]
    writer = src[src.index("static bool synchronize_swo_calibration"):src.index("/* Thread-safe read of the current phase vector")]
    harness = tmp_path / "poll.c"
    harness.write_text(
        '#include <assert.h>\n#include "telemetry_health.h"\n'
        + "\n".join(constants) + "\n" + state + writer
        + r"""
int main(void) {
    fractisynth_swo_t state = {0};
    struct synthobs_poll stamp = {0};
    const time_t now = 1800000000;
    const uint64_t start = 100;
    assert(!synthobs_poll_current(stamp, start, now, POLL_TIMEOUT_SECONDS));
    stamp = update_primary_poll(&state, 125, 10, 400, now, now, now, start, now);
    assert(synthobs_poll_current(stamp, start, now, POLL_TIMEOUT_SECONDS));
    float initial = state.system_phase_vector;
    assert(initial > 0 && state.gateway_locked && state.is_calibrated);
    stamp = update_primary_poll(&state, NAN, 10, 420, now, now, now, start, now);
    assert(!synthobs_poll_current(stamp, start, now, POLL_TIMEOUT_SECONDS));
    assert(state.system_phase_vector == initial && state.is_calibrated && state.solar_wind_kms == 420);
    stamp = update_primary_poll(&state, 131, 10, -1, now, now, now, start, now);
    assert(!synthobs_poll_current(stamp, start, now, POLL_TIMEOUT_SECONDS));
    assert(state.system_phase_vector > initial && state.gateway_locked && state.solar_wind_kms == 420);
    float retained = state.system_phase_vector;
    stamp = update_primary_poll(&state, -1, 0, NAN, now, now, now, start, now);
    assert(!synthobs_poll_current(stamp, start, now, POLL_TIMEOUT_SECONDS));
    assert(state.system_phase_vector == retained && state.solar_wind_kms == 420);
    stamp = update_primary_poll(&state, 130, 9, 450, now, now, now, start, now);
    assert(synthobs_poll_current(stamp, start, now, POLL_TIMEOUT_SECONDS));
    assert(!synthobs_poll_current(stamp, start + 120000000000ULL, now, POLL_TIMEOUT_SECONDS));
    assert(!synthobs_poll_current(stamp, start, now + 120, POLL_TIMEOUT_SECONDS));
    assert(!synthobs_poll_current(stamp, start - 1, now, POLL_TIMEOUT_SECONDS));
    assert(!synthobs_poll_current(stamp, start, now - 1, POLL_TIMEOUT_SECONDS));
    stamp = update_primary_poll(&state, 130, 9, 450, now, now, now - TELEMETRY_MAX_AGE_SECONDS, start, now);
    assert(synthobs_poll_current(stamp, start, now, POLL_TIMEOUT_SECONDS));
    assert(!synthobs_poll_current(stamp, start, now + 1, POLL_TIMEOUT_SECONDS));
    retained = state.system_phase_vector;
    stamp = update_primary_poll(&state, 170, 8, 465, now - TELEMETRY_MAX_AGE_SECONDS - 1,
                                now, now, start, now);
    assert(!stamp.received_utc && state.system_phase_vector == retained && state.solar_wind_kms == 465);
    stamp = update_primary_poll(&state, 180, 8, 470, now, now, now - TELEMETRY_MAX_AGE_SECONDS - 1,
                                start, now);
    assert(!stamp.received_utc && state.system_phase_vector != retained && state.solar_wind_kms == 465);
    return 0;
}
""",
        encoding="utf-8",
    )
    executable = tmp_path / "poll"
    subprocess.run(
        [cc, "-std=c11", "-Wall", "-Werror", "-I", str(NATIVE), str(harness), "-o", str(executable), "-lm"],
        check=True, timeout=30,
    )
    subprocess.run([str(executable)], check=True, timeout=10)


def test_held_and_frozen_snapshots_cannot_claim_live_status() -> None:
    c = (NATIVE / "fractisynth.c").read_text(encoding="utf-8")
    dock = (NATIVE / "fractisynth_dock.cpp").read_text(encoding="utf-8")
    assert "bool current = fractisynth_read_snapshot(&st, &acquired)" in c
    assert "if (current && st.swo_calibrated && st.gateway_locked && st.flux > 0.0f)" in c
    assert "uint32_t obs = acquired;" in c
    assert "HOLD - PARTIAL OR STALE DATA" in c
    assert "LIVE NOAA SWPC" not in c
    assert "bool live = !m_freeze && current;" in dock
    assert "HOLD - frozen snapshot" in dock
    assert "m_wind_count = fractisynth_get_series" in dock
