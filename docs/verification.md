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
| Versioning | `1.619.2` across `pyproject.toml`, `synthobs.__version__`, `CITATION.cff`, and `CHANGELOG.md` |

## Expected results

Engine tests pass at the 90% coverage floor, package smoke passes, and `check_compliance.py --root .` reports all required checks passed.
