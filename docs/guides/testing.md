# Testing

Tests live under `tests/` and run with:

```bash
uv run --locked python -m pytest tests --cov=synthobs --cov-fail-under=90
```

CI in `.github/workflows/` invokes the test suite. Keep tests deterministic,
offline, and based on real files or crafted temporary fixtures.
