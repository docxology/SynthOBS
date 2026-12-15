"""Pure presentation model for the solar-wind Browser Source.

The transport supplies the clock. A replay is always a separate, explicit path.
"""
from __future__ import annotations

from dataclasses import dataclass
from datetime import datetime
from typing import Any

from .gateway import gateway_filter
from .telemetry import (
    TelemetryUnavailable, _decode, _plasma_record_float, _plasma_record_time,
    _validated_now, parse_noaa_solar_wind,
)

MAX_AGE = 600
POLL_LIMIT = 90


@dataclass(frozen=True)
class Reading:
    observed: datetime
    speed: float
    # UTC epoch seconds and km/s. Missing samples are gaps, never interpolated.
    series: tuple[tuple[float, float], ...]

    def display(self, status: str) -> dict:
        model = gateway_filter(self.speed)
        return dict(status=status, observed=self.observed.isoformat(), speed=self.speed,
                    phase=model.phase_bias_rad, lock=model.lock_strength, series=self.series)


def wind_reading(raw: Any, now: datetime) -> Reading:
    """Use only active, dated measurements from the most recent hour."""
    rows = _decode(raw, "solar-wind payload")
    if not isinstance(rows, list) or not all(isinstance(row, dict) for row in rows):
        raise TelemetryUnavailable("Expected a solar-wind array")
    active = [r for r in rows if r.get("active") is True]
    wind = parse_noaa_solar_wind(active, now=now, max_age_s=MAX_AGE)
    if wind.observed_at > _validated_now(now):
        raise TelemetryUnavailable("Future solar-wind observation")
    values = {}
    for row in active:
        when = _plasma_record_time(row)
        if when is None or not 0 <= (wind.observed_at - when).total_seconds() <= 3600:
            continue
        speed = _plasma_record_float(row, "proton_speed")
        # Display range, not a physical inference. Keep missing history as gaps.
        if speed is None or not 0.1 <= speed < 10_000:
            if when == wind.observed_at:
                raise TelemetryUnavailable("Latest speed outside display range")
            continue
        stamp = when.timestamp()
        if stamp in values and values[stamp] != speed:
            raise TelemetryUnavailable("Conflicting speeds at the same instant")
        values[stamp] = speed
    return Reading(wind.observed_at, wind.speed_kms, tuple(sorted(values.items())))


@dataclass(frozen=True)
class WindFeed:
    """One immutable snapshot, swapped atomically by the polling adapter."""
    last: Reading | None = None
    checked: datetime | None = None
    valid: bool = False

    def poll(self, raw: Any, now: datetime) -> WindFeed:
        now = _validated_now(now)
        try:
            reading = wind_reading(raw, now)
        except TelemetryUnavailable:
            return WindFeed(self.last, now, False)
        if self.last and reading.observed < self.last.observed:
            return WindFeed(self.last, now, False)
        return WindFeed(reading, now, True)

    def display(self, now: datetime) -> dict:
        if self.last is None or self.checked is None:
            return {"status": "waiting"}
        now = _validated_now(now)
        age = (now - self.last.observed).total_seconds()
        delay = (now - self.checked).total_seconds()
        fresh = self.valid and 0 <= age < MAX_AGE and 0 <= delay < POLL_LIMIT
        data = self.last.display("current" if fresh else "hold")
        data["expiresIn"] = min(MAX_AGE - age, POLL_LIMIT - delay) if fresh else 0
        return data
