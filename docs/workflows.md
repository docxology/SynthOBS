# workflows/

`verify.yml` — the SynthOBS CI workflow ("SynthOBS verification"). Three jobs:
engine (figures, full pytest suite with 90% coverage gate, package build +
smoke), native-parser (C/Python behavioral parity via
`tests/test_c_parity_behavioral.py`), and native-build (compiles the full
`fractisynth.c` with `HAVE_CURL` plus the optional Qt dock against pinned OBS,
SIMDe, libcurl, and Qt 6 headers). Runs on push, PR, and manual dispatch. CI
pins `uv` to a fixed release and syncs with `--locked` so a stale `uv.lock`
fails instead of resolving fresh.

Part of the Fracti lane. Parent: `../GITHUB.md`.
