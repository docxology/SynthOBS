# AGENTS.md — `SynthOBS/.github`

> Repo-wide policy for template projects is maintained in the template repository, not restated here.

## What this is

GitHub configuration for the **public SynthOBS distribution**
(`github.com/docxology/SynthOBS`): a single CI workflow,
`workflows/verify.yml` ("SynthOBS verification"), triggered on every push,
pull request, and manual dispatch. It has three jobs:

1. **engine** ("Engine, figures, and package", ubuntu) — pinned `uv 0.14.0`,
   then `uv sync --locked --extra dev`, `scripts/generate_figures.py`, the full
   pytest suite with `--cov=synthobs --cov-fail-under=90`, `uv build`, and
   `scripts/package_smoke.py`.
2. **native-parser** ("Native parser behavioral parity", ubuntu) — pinned
   `uv 0.14.0`, `uv sync --locked --extra dev`, then
   `tests/test_c_parity_behavioral.py`, the Python-vs-native-parser parity
   gate that does not need libobs.
3. **native-build** ("Native FractiSynth plugin compile", ubuntu) — fetches
   pinned OBS `32.1.2` and SIMDe `v0.8.4` headers, then syntax-compiles
   `fractisynth.c` and the optional Qt dock.

Note this file tree belongs to the standalone public repo, not the template's
root `.github/` — the 16-job template CI is documented in the template root,
not here.

## Layout (verified by direct listing, 2026-08-29)

```
workflows/
```

## Gotchas

- The coverage floor (90) in `verify.yml` and `pyproject.toml` must move
  together.
- Never `git add` anything under `projects/ongoing/`.
