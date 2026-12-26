"""Scenario harness contract tests."""

from __future__ import annotations

import json
from pathlib import Path

from scripts.obs_scenario_probe import (
    SCHEMA,
    initial_manifest,
    manifest_exit_code,
    set_gate,
    write_manifest,
)
from synthobs.verification import GateResult


def test_initial_manifest_schema_and_required_sections() -> None:
    manifest = initial_manifest(
        scene="SynthOBSVerify",
        url="ws://localhost:4455",
        width=1280,
        height=720,
        created_at="2026-06-13T00:00:00+00:00",
    )

    assert manifest["schema"] == SCHEMA
    assert manifest["scene"] == "SynthOBSVerify"
    assert manifest["capture_size"] == {"width": 1280, "height": 720}
    assert manifest["obs"] == {"connected": False}
    assert manifest["gates"] == {}
    assert manifest["captures"] == {}
    assert manifest["required_gates"] == [
        "connection",
        "dashboard_fit_to_canvas",
        "interaction_model",
        "render_content",
    ]


def test_manifest_skip_semantics_are_non_fatal_unless_live_required(tmp_path: Path) -> None:
    manifest = initial_manifest(
        scene="SynthOBSVerify",
        url="ws://localhost:4455",
        width=1280,
        height=720,
    )
    set_gate(manifest, "connection", GateResult.skipped("OBS websocket unavailable"))

    path = write_manifest(tmp_path, manifest)
    loaded = json.loads(path.read_text(encoding="utf-8"))

    assert loaded["gates"]["connection"]["status"] == "skip"
    assert manifest_exit_code(loaded, require_live=False) == 0
    assert manifest_exit_code(loaded, require_live=True) == 1


def test_manifest_requires_all_gates_to_pass_when_live_required() -> None:
    manifest = initial_manifest(
        scene="SynthOBSVerify",
        url="ws://localhost:4455",
        width=1280,
        height=720,
    )
    set_gate(manifest, "connection", GateResult.passed("identified"))
    set_gate(manifest, "dashboard_fit_to_canvas", GateResult.passed("fit"))
    set_gate(manifest, "interaction_model", GateResult.passed("targets"))
    set_gate(manifest, "render_content", GateResult.passed("nonblank"))
    set_gate(manifest, "audio_reactivity", GateResult.failed("delta below threshold"))

    assert manifest_exit_code(manifest, require_live=True) == 1

    set_gate(manifest, "audio_reactivity", GateResult.passed("delta passed"))
    assert manifest_exit_code(manifest, require_live=True) == 0


def test_manifest_require_live_rejects_empty_or_missing_required_gates() -> None:
    manifest = initial_manifest(
        scene="SynthOBSVerify",
        url="ws://localhost:4455",
        width=1280,
        height=720,
    )

    assert manifest_exit_code(manifest, require_live=True) == 1

    manifest["required_gates"] = []
    assert manifest_exit_code(manifest, require_live=True) == 1


def test_failed_audio_restart_is_an_explicit_skip_without_audio_capture(
    tmp_path: Path, monkeypatch
) -> None:
    from scripts import obs_scenario_probe as probe

    class RestartFailsClient:
        def __init__(self) -> None:
            self.requests: list[str] = []

        def request(self, req_type: str, data=None):
            self.requests.append(req_type)
            if req_type == "TriggerMediaInputAction":
                raise probe.ObsScenarioError("restart rejected")
            return {}

    monkeypatch.setattr(probe, "_capture_png", lambda *args, **kwargs: None)
    client = RestartFailsClient()
    manifest = initial_manifest(scene="S", url="ws://localhost:4455", width=64, height=64)
    probe._verify_audio(
        client,
        manifest=manifest,
        scene="S",
        console_source="console",
        out_dir=tmp_path,
        width=64,
        height=64,
        audio_input_kind="ffmpeg_source",
        settle_s=0.0,
    )

    assert "TriggerMediaInputAction" in client.requests
    assert "audio_tone" not in manifest["captures"]
    gate = manifest["gates"]["audio_reactivity"]
    assert gate["status"] == "skip"
    assert "restart rejected" in gate["metrics"]["error"]


def test_successful_audio_restart_records_audio_tone_capture(
    tmp_path: Path, monkeypatch
) -> None:
    import numpy as np

    from scripts import obs_scenario_probe as probe

    class RestartWorksClient:
        def __init__(self) -> None:
            self.requests: list[str] = []

        def request(self, req_type: str, data=None):
            self.requests.append(req_type)
            return {}

    def fake_capture(client, *, source_name, out_path, width, height):
        arr = np.zeros((8, 8, 4), dtype=np.uint8)
        if out_path.name == "audio_tone.png":
            arr[:] = 200
        mpimg_imsave(out_path, arr)

    from matplotlib.image import imsave as mpimg_imsave

    monkeypatch.setattr(probe, "_capture_png", fake_capture)
    client = RestartWorksClient()
    manifest = initial_manifest(scene="S", url="ws://localhost:4455", width=64, height=64)
    probe._verify_audio(
        client,
        manifest=manifest,
        scene="S",
        console_source="console",
        out_dir=tmp_path,
        width=64,
        height=64,
        audio_input_kind="ffmpeg_source",
        settle_s=0.0,
    )

    assert client.requests.count("TriggerMediaInputAction") == 1
    assert manifest["captures"]["audio_tone"] == str(tmp_path / "audio_tone.png")
    assert manifest["gates"]["audio_reactivity"]["status"] != "skip"
