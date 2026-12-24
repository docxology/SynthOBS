"""Fail-closed scholarship ledger validation contracts."""

from __future__ import annotations

import json
from pathlib import Path

import pytest

from scripts.audit_scholarship import main as audit_main
from synthobs.scholarship import LEDGER_SCHEMA, validate_scholarship_ledger

BIB_TEXT = "@article{k,\n  url = {https://example.test/source}\n}\n"


def _valid_ledger() -> dict:
    return {
        "schema": LEDGER_SCHEMA,
        "sources": [
            {
                "key": "S",
                "bib_key": "k",
                "url": "https://example.test/source",
                "supports": ["C"],
            }
        ],
        "claims": [
            {
                "id": "C",
                "sources": ["S"],
                "source_of_truth": ["README.md"],
                "tests": ["tests/test_scholarship.py"],
                "artifacts": ["README.md"],
            }
        ],
    }


def test_valid_scholarship_ledger_passes() -> None:
    result = validate_scholarship_ledger(_valid_ledger(), BIB_TEXT, lambda path: True)
    assert result["passed"] is True
    assert result["errors"] == []
    assert result["source_count"] == 1
    assert result["claim_count"] == 1


def _mutated(mutator) -> object:
    ledger = _valid_ledger()
    mutator(ledger)
    return ledger


@pytest.mark.parametrize(
    ("data", "expected_error"),
    [
        ([], "scholarship ledger must be a JSON object"),
        ("not a ledger", "scholarship ledger must be a JSON object"),
        (_mutated(lambda ledger: ledger["sources"].__setitem__(0, "bad")), "source is not an object"),
        (
            _mutated(lambda ledger: ledger["sources"][0].update({"supports": "C"})),
            "source 'S' has no claim mapping",
        ),
        (
            _mutated(lambda ledger: ledger["claims"][0].update({"sources": None})),
            "claim 'C' sources must be a list",
        ),
        (_mutated(lambda ledger: ledger["claims"].__setitem__(0, "bad")), "claim is not an object"),
    ],
)
def test_malformed_scholarship_shapes_fail_closed(data: object, expected_error: str) -> None:
    result = validate_scholarship_ledger(data, BIB_TEXT, lambda path: True)
    assert result["passed"] is False
    assert any(expected_error in error for error in result["errors"])


def test_audit_script_reports_structured_failure_for_malformed_ledger(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, capsys: pytest.CaptureFixture[str]
) -> None:
    import scripts.audit_scholarship as audit

    ledger = tmp_path / "ledger.json"
    ledger.write_text(json.dumps(_mutated(lambda data: data["sources"].__setitem__(0, "bad"))), encoding="utf-8")
    monkeypatch.setattr(audit, "LEDGER", ledger)
    monkeypatch.setattr(audit, "BIB", tmp_path / "references.bib")
    (tmp_path / "references.bib").write_text(BIB_TEXT, encoding="utf-8")

    assert audit_main() == 1
    report = json.loads(capsys.readouterr().out)
    assert report["passed"] is False
    assert report["errors"]
