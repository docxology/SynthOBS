"""Offline operator behavior and source contracts for the OBS-only callbacks."""

import ast
from pathlib import Path

from plugin.synthobs import synthobs_console as console
from synthobs import Mode


def calls(fn):
    """Inspect actual callback call sites without substituting an OBS runtime."""
    return {
        ast.unparse(node.func)
        for node in ast.walk(fn)
        if isinstance(node, ast.Call)
    }


def functions():
    tree = ast.parse(Path(console.__file__).read_text(encoding="utf-8"))
    return {node.name: node for node in tree.body if isinstance(node, ast.FunctionDef)}


def test_only_run_button_submits_draft():
    functions_by_name = functions()
    submitters = {key for key, node in functions_by_name.items() if "apply_command" in calls(node)}
    assert submitters == {"_run_command"}
    assert calls(functions_by_name["script_update"]) == {"obs.obs_data_get_string"}
    assert calls(functions_by_name["script_load"]) == {"script_update"}
    assert calls(functions_by_name["_edit_command"]) == {"script_update"}
    properties = ast.unparse(functions_by_name["script_properties"])
    assert "obs.obs_properties_add_button(props, 'run', 'Run command', _run_command)" in properties
    assert "obs.OBS_TEXT_INFO" in properties


def test_mode_and_bind_leave_obs_to_the_operator():
    for flag, target in (("ship", Mode.EXPEDITION), ("lab", Mode.LABORATORY),
                         ("observatory", Mode.OBSERVATORY)):
        assert console.apply_command("/mode --" + flag) == f"Local mode → {target.value}"
        assert console.ENGINE.mode is target
    before = console.ENGINE.state()
    result = console.apply_command('/transducer bind "Camera A" --ratio=1.618034')
    assert "Validated Camera A" in result
    assert "No OBS filter was bound" in result
    assert before == console.ENGINE.state()
    for node in functions().values():
        assert not any(name.startswith("obs.obs_frontend_set_") for name in calls(node))


def test_plan_is_repeatable_and_build_without_obs_is_refused():
    before = console.ENGINE.state()
    plan = '/dashboard plan --name="Morning wind"'
    result = console.apply_command(plan)
    assert "Morning wind" in result and "7 layers" in result
    assert console.apply_command(plan) == result
    assert console.apply_command('/dashboard build --name="Morning wind"').startswith("ERROR")
    assert console.ENGINE.state() == before
    assert console._DASHBOARD is None


def test_scene_and_input_checks_precede_construction():
    bridge = functions()
    build = ast.unparse(bridge["_build_dashboard"])
    creation = build.index("obs.obs_scene_create")
    for check in ("_require_idle()", "obs.obs_source_get_display_name", "obs.obs_get_source_by_name",
                  "_new_layer(layer, refs)"):
        assert build.index(check) < creation
    assert "refs.callback(obs.obs_scene_release, scene)" in build
    assert "rollback.callback(obs.obs_source_remove, owner)" in build
    assert "obs.obs_scene_add" in build
    assert "obs.obs_source_release(owner)" not in build
    assert "obs.obs_source_get_id" in calls(bridge["_new_layer"])


def test_hotkeys_resolve_owned_scene_and_layers_before_visibility_writes():
    bridge = functions()
    cycle = ast.unparse(bridge["_cycle_dashboard_layer"])
    write = cycle.index("obs.obs_sceneitem_set_visible")
    for check in ("obs.obs_source_get_uuid(owner)", "obs.obs_scene_find_sceneitem_by_id",
                  "obs.obs_source_get_uuid(source)", "obs.obs_sceneitem_locked",
                  "obs.obs_sceneitem_addref", "obs.obs_sceneitem_release"):
        assert cycle.index(check) < write
    assert "obs.obs_hotkey_unregister" in calls(bridge["script_unload"])
    assert "_DASHBOARD_HOTKEYS.clear" in calls(bridge["script_unload"])
