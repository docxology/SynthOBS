"""Use UTC for observation age and elapsed monotonic time to bound a stalled poll."""
from __future__ import annotations

from dataclasses import dataclass
from datetime import datetime

from synthobs.broadcast import WindFeed, POLL_LIMIT, MAX_AGE


@dataclass(frozen=True)
class Sample:
    feed: WindFeed = WindFeed()
    tick: float | None = None

    def accept(self, raw, now: datetime, tick: float) -> Sample:
        return Sample(self.feed.poll(raw, now), tick)

    def snapshot(self, now: datetime, tick: float) -> tuple[dict, dict]:
        feed = self.feed
        state = feed.display(now)
        elapsed = tick - self.tick if self.tick is not None else None
        delay = (now - feed.checked).total_seconds() if feed.checked else None
        age = (now - feed.last.observed).total_seconds() if feed.last else None
        if feed.checked is None:
            reason = "starting"
        elif not feed.valid or age is None:
            reason = "poll_failed"
        elif elapsed is None or elapsed < 0 or age < 0 or delay < 0:
            reason = "clock"
        elif age >= MAX_AGE:
            reason = "observation_expired"
        elif max(elapsed, delay) >= POLL_LIMIT:
            reason = "poll_expired"
        else:
            reason = "fresh"
        if state["status"] == "current":
            if reason != "fresh":
                state.update(status="hold", expiresIn=0)
            else:
                state["expiresIn"] = min(state["expiresIn"], POLL_LIMIT - elapsed)
        health = dict(version=1, source="synthobs-stream", status=state["status"], reason=reason,
                      observed=state.get("observed"), checked=feed.checked.isoformat() if feed.checked else None,
                      observationAge=age, pollAge=max(delay, elapsed) if delay is not None and elapsed is not None else None,
                      samples=len(state.get("series", ())),
                      expiresIn=state.get("expiresIn", 0))
        return state, health
