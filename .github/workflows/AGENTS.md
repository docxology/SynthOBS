# AGENTS.md — `SynthOBS/.github/workflows`

> Repo-wide policy for template projects is maintained in the template repository, not restated here.

## What this is

The single CI workflow of the public SynthOBS repo: `verify.yml` ("SynthOBS
verification"; triggers: push, pull_request, workflow_dispatch). All three jobs
pin `astral-sh/setup-uv` to uv `0.14.0` and sync with `uv sync --locked --extra dev`:

- **engine** (`ubuntu-latest`): `python scripts/generate_figures.py` → `pytest
  tests --cov=synthobs --cov-fail-under=90` → `uv build` → `python
  scripts/package_smoke.py`.
- **native-parser** ("Native parser behavioral parity"): `pytest
  tests/test_c_parity_behavioral.py -q` — the C/Python parser parity gate, kept
  separate so a libobs-free runner can still validate it.
- **native-build** ("Native FractiSynth plugin compile"): fetches OBS `32.1.2`
  and SIMDe `v0.8.4` headers, then syntax-compiles `fractisynth.c` and the
  optional Qt dock.

## Layout (verified by direct listing, 2026-08-29)

```
verify.yml
```

## Gotchas

- Any new required gate belongs in this one workflow; there is no second
  workflow to drift against.
- Never `git add` anything under `projects/ongoing/`.
