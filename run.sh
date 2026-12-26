#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")"
uv sync --locked --extra dev
uv run --locked python -m pytest tests --cov=synthobs --cov-fail-under=90
