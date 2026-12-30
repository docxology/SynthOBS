# Versioning and releases

The Python package and working manuscript use planned CalVer `2026.12.30`.
This identifies unreleased source. Include the exact commit when citing it.
The native FractiSynth bundle still uses `1.619.2`. The
[December standards update](../releases/v1.619.2.md) and the
[July v1.618.0 citation](../releases/v1.618.0/CITATION.cff) retain their
original versions and dates.

## Start a development edition

Use a valid calendar date in `YYYY.MM.DD` form. Set the same version in
`pyproject.toml`, `src/synthobs/__init__.py`, `CITATION.cff`,
`codemeta.json` and `docs/manuscript/config.yaml` under `paper.version`.
Refresh the lock with uv. The editable project uses the PEP 440 spelling
there and in built packages. For example, `2027.01.02` becomes `2027.1.2`.
Keep the padded source version elsewhere and verify that dependency pins
have not moved. Add `## [YYYY.MM.DD] (planned)` as the first
version heading in [the changelog](../../CHANGELOG.md). Update the working
paper date and keep `publication.release_status` set to `unreleased`.

The development cover uses `publication.doi_status` to identify the archive
concept and label this source as unreleased. The deposit DOI, release URL
and publication date in the citation reference describe v1.618.0 only.
Check the [verification steps](../verification.md) before review.

## Before publishing

Follow the [public release contract](../RELEASE.md) in order. Reserve or
confirm the DOI first. Replace the draft cover status with `publication.doi`
and set the release URL, date and `release_status: released`. Update the paper
title and cover date. Restore a dated changelog heading and fill in the public
CFF fields at release. Add
release notes under `docs/releases/`. Regenerate the documentation and
verify the printed DOI, figures, tests and package. Tag only with maintainer
authorization. Never move or delete existing tags or minted DOIs.
