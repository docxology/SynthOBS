# Verification — SynthOBS / FractiSynth

Run from a clean checkout with uv:

```bash
uv sync --locked --extra dev
uv run --locked python scripts/generate_figures.py
uv run --locked python -m pytest tests --cov=synthobs --cov-fail-under=90
uv build
uv run --locked python scripts/package_smoke.py
```

Native jobs in `.github/workflows/verify.yml` additionally run the C parser behavioral parity test and compile the native FractiSynth plugin against pinned OBS/SIMDe headers.

| Surface | Verified by |
| --- | --- |
| Python engine | `pytest tests --cov=synthobs --cov-fail-under=90` (90% floor) |
| Figures/package | `scripts/generate_figures.py`, `uv build`, `scripts/package_smoke.py` |
| Native plugin | `verify.yml` native-parser and native-build jobs |
| Manuscript | `docs/manuscript/config.yaml` lists the 12 section sources, all placeholder-free; manuscript evidence lives under `docs/manuscript/` |
| Versioning | Planned `2026.12.30` across `pyproject.toml`, `uv.lock`, `synthobs.__version__`, `CITATION.cff`, `codemeta.json`, the manuscript config and `CHANGELOG.md` |

## Expected results

Require at least 90% engine coverage and a passing package smoke test.
Also run the manuscript source check and the required public Template
checks. For a release, verify the [pinned reader workflow](rendering.md)
and follow the [release contract](RELEASE.md). Record the renderer commit
for each PDF and HTML pair. A development build with a newer renderer
does not validate the release pin.
