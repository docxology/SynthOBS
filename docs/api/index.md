# API index — SynthOBS & FractiSynth

The Python package `synthobs` under `src/synthobs/` is the verified source of truth for portable layout, DSP, telemetry, interaction, and command contracts; `src/synthobs_stream/` supports stream-facing helpers. The full engine API reference is [`../engine.md`](../engine.md).

| Module | Surface |
| --- | --- |
| `synthobs.constants` | Pinned golden-ratio layout and DSP constants. |
| `synthobs.layout`, `synthobs.console`, `synthobs.interaction` | Golden-ratio layout matrix, 3-mode console, and interaction targets. |
| `synthobs.dsp`, `synthobs.gateway`, `synthobs.interference` | Soft limiter, EGS gateway phase lock, and interference contracts. |
| `synthobs.swo`, `synthobs.telemetry` | Fail-closed Solar Wavefield Oscillator and NOAA SWPC telemetry adapters. |
| `synthobs.commands`, `synthobs.history` | Terminal command grammar and command history. |
| `synthobs.artifacts`, `synthobs.provenance`, `synthobs.verification` | Artifact records, provenance, and live-gate verification. |
| `synthobs.broadcast`, `synthobs.layers`, `synthobs.scholarship` | Broadcast model, layer contracts, and source notes. |
| `synthobs.engine` | End-to-end engine orchestration. |

CLI/console commands are documented in [`../command-grammar.md`](../command-grammar.md); the native C plugin boundary is documented in [`../native-plugin.md`](../native-plugin.md).
