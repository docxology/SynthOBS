"""SynthOBS Console — the Vessel Console as an OBS Python script.

Load this from OBS via Tools → Scripts. It wraps standard OBS operations in the
Goldilocks layout matrix and the 3-mode console (Observatory / Laboratory /
Expedition), driving everything from the tested SynthOBS engine. The persistent
command line is exposed as a script text property that accepts the grammar:

    /mode --observatory | --lab | --ship
    /transducer bind <source> --ratio=1.618034
    /swo calibrate --flux=130 --spots=3 --target=AR4465
    /dashboard plan --name=Awareness
    /dashboard build --name=Awareness

The engine (../../src/synthobs) is the source of truth; this script is a thin
obspython adapter. ``obspython`` is only available inside OBS, so it is imported
behind a guard and the file stays importable / py_compile-valid anywhere.
"""

from __future__ import annotations

from contextlib import ExitStack
from html import escape
import os
import sys

# --- make the tested engine importable inside OBS's embedded interpreter -----
_HERE = os.path.dirname(os.path.abspath(__file__))
_SRC = os.path.normpath(os.path.join(_HERE, "..", "..", "src"))
if _SRC not in sys.path:
    sys.path.insert(0, _SRC)

from synthobs import (  # noqa: E402  (path set above)
    CommandError,
    DashboardCommand,
    Mode,
    SynthEngine,
    assemble_viewport,
    dashboard_plan,
    parse,
)
from synthobs.commands import BindCommand, CalibrateCommand, ModeCommand  # noqa: E402

try:  # obspython exists only inside OBS
    import obspython as obs  # type: ignore
    _IN_OBS = True
except ImportError:  # importable everywhere else (tests, py_compile)
    obs = None  # type: ignore
    _IN_OBS = False


# Single engine instance for the broadcast environment.
ENGINE = SynthEngine(mode=Mode.OBSERVATORY)
_DASHBOARD_HOTKEYS = []
_DASHBOARD = None  # name, scene UUID and (item ID, source UUID) pairs only
_DRAFT = ""
_STATUS = "Edit a command and choose Run command. Deck changes stay local."
_DASHBOARD_ACTIVE = 0
_DEFAULT_SOURCE = (1280, 720)


def apply_command(line: str) -> str:
    """Parse and apply one command line; return a human-readable status string.

    Only an explicit dashboard build writes to OBS. Modes and calibration
    belong to this Python engine. Bind validates the requested parameters.
    """
    try:
        cmd = parse(line)
    except CommandError as exc:
        return f"ERROR: {exc}"

    if isinstance(cmd, ModeCommand):
        ENGINE.switch_mode(cmd.target)
        return f"Local mode → {cmd.target.value}"
    if isinstance(cmd, BindCommand):
        return f"Validated {cmd.source} at ratio {cmd.ratio:.6g}. No OBS filter was bound."
    if isinstance(cmd, CalibrateCommand):
        from synthobs.telemetry import SolarTelemetry
        from datetime import datetime, timezone

        telemetry = SolarTelemetry(
            flux=cmd.flux,
            sunspots=cmd.spots,
            source=f"manual:{cmd.target or 'override'}",
            observed_at=datetime.now(timezone.utc),
        )
        # Honor the engine's authoritative fail-closed bool. A finite-but-extreme
        # flux (e.g. flux·φ overflowing to inf) passes the grammar parser but is
        # correctly REFUSED by the SWO (update→False, phase_vector stays None);
        # formatting None as :.4f would crash the OBS command handler.
        ok = ENGINE.update(telemetry)
        vector = ENGINE.phase_vector
        if ok and vector is not None:
            return f"SWO calibrated: phase_vector={vector:.4f} (Python engine only)"
        return "SWO held: telemetry refused. Python calibration unchanged."
    if isinstance(cmd, DashboardCommand):
        plan = dashboard_plan(cmd.name)
        if cmd.action == "plan":
            return _dashboard_summary(plan, "plan")
        if not _IN_OBS:
            return "ERROR: Dashboard building requires OBS and FractiSynth."
        try:
            _build_dashboard(plan)
        except RuntimeError as exc:
            return f"ERROR: {exc}"
        return _dashboard_summary(plan, "built")
    return "ok"  # pragma: no cover - exhaustive above


def viewport_for_canvas(width: int, height: int):
    """Goldilocks viewport for the current OBS canvas (primary 61.8%)."""
    return assemble_viewport(width, height)


def dashboard_layer_transform(
    bounds,
    canvas_width: int,
    canvas_height: int,
    source_width: int = _DEFAULT_SOURCE[0],
    source_height: int = _DEFAULT_SOURCE[1],
):
    """Map normalized dashboard bounds into OBS position/scale values."""
    if canvas_width <= 0 or canvas_height <= 0:
        raise ValueError(f"canvas dims must be positive, got {canvas_width}x{canvas_height}")
    if source_width <= 0 or source_height <= 0:
        raise ValueError(f"source dims must be positive, got {source_width}x{source_height}")
    x, y, w, h = bounds
    return (
        x * float(canvas_width),
        y * float(canvas_height),
        (w * float(canvas_width)) / float(source_width),
        (h * float(canvas_height)) / float(source_height),
    )


def _dashboard_summary(plan, action: str) -> str:
    labels = ", ".join(layer.name.split(" / ", 1)[-1] for layer in plan.layers)
    return f"dashboard {action} {plan.scene_name}: {len(plan.layers)} layers: {labels}"


# --- obspython adapter layer (only exercised inside OBS) ---------------------
def _cycle_dashboard_layer(delta: int) -> None:  # pragma: no cover - needs OBS
    """Resolve identities again on each press. Scene items are borrowed pointers."""
    global _DASHBOARD_ACTIVE
    if _DASHBOARD is None:
        return
    name, scene_uuid, layers = _DASHBOARD
    changed = "Dashboard changed or locked. Inspect the scene before cycling layers."
    with ExitStack() as refs:
        owner = obs.obs_get_source_by_name(name)
        if not owner:
            raise RuntimeError(changed)
        refs.callback(obs.obs_source_release, owner)
        scene = obs.obs_scene_from_source(owner)
        if not scene or obs.obs_source_get_uuid(owner) != scene_uuid:
            raise RuntimeError(changed)
        items = []
        for item_id, source_uuid in layers:
            item = obs.obs_scene_find_sceneitem_by_id(scene, item_id)
            if not item:
                raise RuntimeError(changed)
            obs.obs_sceneitem_addref(item)
            refs.callback(obs.obs_sceneitem_release, item)
            source = obs.obs_sceneitem_get_source(item)
            if (not source or obs.obs_source_get_uuid(source) != source_uuid
                    or obs.obs_sceneitem_locked(item)):
                raise RuntimeError(changed)
            items.append(item)
        # Position zero restores the complete dashboard after individual overlays.
        target = (_DASHBOARD_ACTIVE + delta) % len(items)
        for idx, item in enumerate(items):
            visible = target == 0 or idx in (0, target)
            if obs.obs_sceneitem_visible(item) != visible:
                if not obs.obs_sceneitem_set_visible(item, visible):
                    raise RuntimeError("Layer change incomplete. Check dashboard visibility.")
        _DASHBOARD_ACTIVE = target


def _register_dashboard_hotkeys() -> None:  # pragma: no cover - needs OBS
    if _DASHBOARD_HOTKEYS:
        return

    def handler(delta):
        def pressed(down):
            if down:
                try:
                    _cycle_dashboard_layer(delta)
                except RuntimeError as exc:
                    obs.script_log(obs.LOG_WARNING, f"[SynthOBS] {exc}")
        return pressed

    for key, title, step in (("prev", "Previous", -1), ("next", "Next", 1)):
        callback = handler(step)
        obs.obs_hotkey_register_frontend(
            f"synthobs.dashboard.{key}_layer", f"SynthOBS Dashboard: {title} Layer", callback
        )
        _DASHBOARD_HOTKEYS.append(callback)


def _obs_canvas_size():  # pragma: no cover - needs OBS
    info = obs.obs_video_info()
    if obs.obs_get_video_info(info) and info.base_width > 0 and info.base_height > 0:
        return int(info.base_width), int(info.base_height)
    raise RuntimeError("Cannot determine the OBS canvas.")


def _require_idle():  # pragma: no cover - needs OBS
    if (obs.obs_frontend_streaming_active() or obs.obs_frontend_recording_active()
            or obs.obs_frontend_replay_buffer_active() or obs.obs_frontend_virtualcam_active()):
        raise RuntimeError("Build dashboards while OBS outputs are idle.")


def _new_layer(layer, refs):  # pragma: no cover - needs OBS
    settings = obs.obs_data_create()
    try:
        obs.obs_data_set_int(settings, "feed", int(layer.feed))
        if layer.graph_metric is not None:
            obs.obs_data_set_int(settings, "graph_metric", int(layer.graph_metric))
        obs.obs_data_set_int(settings, "width", _DEFAULT_SOURCE[0])
        obs.obs_data_set_int(settings, "height", _DEFAULT_SOURCE[1])
        source = obs.obs_source_create("fractisynth_console", layer.name, settings, None)
    finally:
        obs.obs_data_release(settings)
    if not source:
        raise RuntimeError("FractiSynth console could not be created.")
    refs.callback(obs.obs_source_release, source)
    if (obs.obs_source_get_name(source) != layer.name
            or obs.obs_source_get_id(source) != "fractisynth_console"
            or not obs.obs_source_get_uuid(source)
            or (obs.obs_source_get_width(source), obs.obs_source_get_height(source)) != _DEFAULT_SOURCE):
        raise RuntimeError("Unexpected FractiSynth source identity or dimensions.")
    return source


def _build_dashboard(plan) -> None:  # pragma: no cover - needs OBS
    """Create a new dashboard. Never reuse an existing scene or replace its inputs."""
    global _DASHBOARD, _DASHBOARD_ACTIVE
    _require_idle()
    if not obs.obs_source_get_display_name("fractisynth_console"):
        raise RuntimeError("Install and enable FractiSynth before building.")
    canvas = _obs_canvas_size()
    for name in (plan.scene_name, *(layer.name for layer in plan.layers)):
        existing = obs.obs_get_source_by_name(name)
        if existing:
            obs.obs_source_release(existing)
            raise RuntimeError(f"Name already in use: {name}. Choose another dashboard name.")
    with ExitStack() as refs:
        sources = [_new_layer(layer, refs) for layer in plan.layers]
        _require_idle()
        scene = obs.obs_scene_create(plan.scene_name)
        if not scene:
            raise RuntimeError("OBS could not create a dashboard scene.")
        refs.callback(obs.obs_scene_release, scene)
        owner = obs.obs_scene_get_source(scene)
        # On failure remove only this newly created scene. Owner is borrowed.
        with ExitStack() as rollback:
            rollback.callback(obs.obs_source_remove, owner)
            scene_uuid = obs.obs_source_get_uuid(owner)
            if not scene_uuid or obs.obs_source_get_name(owner) != plan.scene_name:
                raise RuntimeError("Dashboard name changed during creation.")
            layers = []
            for layer, source in zip(plan.layers, sources):
                item = obs.obs_scene_add(scene, source)
                if not item:
                    raise RuntimeError("OBS could not add a dashboard layer.")
                pos, scale = obs.vec2(), obs.vec2()
                pos.x, pos.y, scale.x, scale.y = dashboard_layer_transform(layer.bounds, *canvas)
                obs.obs_sceneitem_set_pos(item, pos)
                obs.obs_sceneitem_set_scale(item, scale)
                obs.obs_sceneitem_set_visible(item, layer.visible)
                layers.append((obs.obs_sceneitem_get_id(item), obs.obs_source_get_uuid(source)))
            _register_dashboard_hotkeys()
            _DASHBOARD = plan.scene_name, scene_uuid, tuple(layers)
            _DASHBOARD_ACTIVE = 0
            rollback.pop_all()


def _show_status(props, result):  # pragma: no cover - needs OBS
    global _STATUS
    _STATUS = result
    obs.obs_property_set_description(obs.obs_properties_get(props, "last_result"), escape(result))
    return True


def _run_command(props, prop):  # pragma: no cover - needs OBS
    return _show_status(props, apply_command(_DRAFT))


def _choose_deck(props, prop):  # pragma: no cover - needs OBS
    mode = Mode(obs.obs_property_name(prop))
    ENGINE.switch_mode(mode)
    return _show_status(props, f"Local mode → {mode.value}")


def _edit_command(props, prop, settings):  # pragma: no cover - needs OBS
    # Capture the current edit before a button click, even on deferred refresh.
    script_update(settings)
    return False


def script_description() -> str:
    return (
        "SynthOBS Console v1.619 — Choose a local deck or enter a command. "
        "Run command executes the current draft once. Only /dashboard build creates a scene."
    )


def script_properties():  # pragma: no cover - needs OBS
    props = obs.obs_properties_create()
    for mode in Mode:
        obs.obs_properties_add_button(props, mode.value, mode.value.title(), _choose_deck)
    field = obs.obs_properties_add_text(props, "command_line", "Global Command Line", obs.OBS_TEXT_DEFAULT)
    obs.obs_property_set_modified_callback(field, _edit_command)
    obs.obs_properties_add_button(props, "run", "Run command", _run_command)
    obs.obs_properties_add_text(props, "last_result", escape(_STATUS), obs.OBS_TEXT_INFO)
    return props


def script_update(settings):  # pragma: no cover - needs OBS
    global _DRAFT
    _DRAFT = obs.obs_data_get_string(settings, "command_line")


def script_load(settings):  # pragma: no cover - needs OBS
    script_update(settings)


def script_unload():  # pragma: no cover - needs OBS
    global _DASHBOARD, _DRAFT
    _DASHBOARD = None
    _DRAFT = ""
    for callback in _DASHBOARD_HOTKEYS:
        obs.obs_hotkey_unregister(callback)
    _DASHBOARD_HOTKEYS.clear()
