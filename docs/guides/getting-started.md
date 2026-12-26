# Getting started

A golden-ratio broadcast console and native libobs transducer, calibrated by live solar telemetry.

## Run the local checks

```bash
uv run --locked python -m pytest tests --cov=synthobs --cov-fail-under=90
```

Inspect [../verification.md](../verification.md) for what each check proves and
[../repository-standard.md](../repository-standard.md) for the repository
contract.
