# Working on SynthOBS component guides

- Use the [component index](README.md) to route readers to the Python engine,
  OBS bridge, native plugin, or Lean scaffold. Check module names against
  [the engine source](../../src/synthobs) and the [engine API](../engine.md).
- Check console examples against the [command grammar](../command-grammar.md)
  and the [interaction and dashboard tests](../../tests/test_interaction_and_layers.py).
  Describe a dry run using the behavior it verifies.
- Confirm the native command's working directory and prerequisites in the
  [build guide](../build-and-install.md). Tie native and Lean claims to the
  corresponding checks in [testing](../testing.md).
