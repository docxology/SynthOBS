# Solar wind in OBS and FourCast

A host can rehearse the entire 18-minute show offline, then substitute current solar wind in an idle OBS collection. The Python graphics, native FractiSynth sources and FourCast controls are independent. Choose one source for each picture.

## Watch Within the Wind

[Within the Wind](https://youtu.be/8RNEMBwJDHw) is a ten-minute narrated film by Daniel Ari Friedman (CC BY). Try these three moments before rehearsing the show.

| Film time | What to look for |
| --- | --- |
| [03:30](https://youtu.be/8RNEMBwJDHw?t=210) | Turn 396.6 km/s into an angle. Compare the measured speed with the lock score SynthOBS calculates. |
| [06:00](https://youtu.be/8RNEMBwJDHw?t=360) | Watch a simulated missed poll. A held reading keeps its timestamp. A first connection has no previous reading to show. |
| [08:00](https://youtu.be/8RNEMBwJDHw?t=480) | Count the nested Program monitors as the film plays inside the recorded FourCast desk. |

The [FourCast screening guide](https://github.com/docxology/fourcast/tree/main/examples/within-the-wind) includes the transcript, downloadable film and a separate 15-minute agenda for a screening with discussion.

## Monitor render load

In OBS Stats compare the **change** in frames missed due to rendering lag over the same interval with standby and with the telemetry scene. Include a pass with the dashboard visible. A cumulative total alone cannot show whether the current scene is keeping up.

FractiSynth 1.619.2 reuses the last uploaded telemetry and graph textures between updates. Idle charts repaint twice per second, audio text up to ten times per second. Markers and the procedural shader feeds retain the OBS frame cadence. Each HUD draw still checks freshness before using the cache. An expired observation or failed poll removes the signed strip immediately.

## Browser Sources

From this source checkout, run the following command with Python 3.11 or newer. A wheel installation also provides the `synthobs-stream` command directly.

```sh
uv run --locked synthobs-stream --export solar-show
```

Use a new folder. The exporter refuses an existing destination. Keep the six HTML files together with `eclipse.png`. Open `wind.html` in a browser to check the data and layout. In OBS add a [Browser Source](https://obsproject.com/kb/browser-source) with **Local file** enabled, select a page and set the size to 1920 × 1080. Keep source control permissions disabled. The pages need no OBS password, no native filter and no remote fonts.

| OBS scene role | Offline file | Current service path | What the audience sees |
| --- | --- | --- | --- |
| Solar title | opening.html | /opening | Title and observation time |
| Solar wind | wind.html | /wind | Speed, one hour of samples and two derived values |
| Gateway | phase.html | /phase | Lock as the primary readout, speed trace below |
| Discussion | lower.html | /lower | Transparent strip above the camera |
| Solar standby | standby.html | /standby | A number-free break slate |
| Closing | closing.html | /closing | Script-free credits for NOAA SWPC, SynthOBS and FourCast |

Make a separate Browser Source per view. Changing a shared source URL also changes its other uses. Keep a local standby source independent of the polling process.

The offline closing slate is independent of the data reader. It only loads the adjacent eclipse illustration. In FourCast bind **Solar wind** twice to the same scene, at minutes 1 and 13. Cue the closing slate at minute 16. To compare replay with current wind, create a separate manual scene for the current view and keep the replay role intact.

## Check the Browser Source

For a running reader on the default port, inspect one small report with `curl --fail http://127.0.0.1:8766/health.json`. It uses the same immutable sample as the audience view. Two requests can straddle a poll. Compare their observation stamps.

| Status | Reason | Operator decision |
| --- | --- | --- |
| waiting | starting or poll_failed | Use the opening or standby still until a first measurement arrives. |
| current | fresh | Read the observation time and check the picture in Preview. |
| hold | poll_failed, clock, observation_expired or poll_expired | Keep the last sample labeled as held. Cue the local standby if presenting current conditions. |

Version 1 reports `observed` and `checked` in UTC, `samples`, and `observationAge`, `pollAge` and `expiresIn` in seconds. A missing clock or observation has a null age. A current response requires a valid poll within 90 seconds and an observation younger than 600 seconds. The reported poll age uses the larger of elapsed monotonic time and UTC delay, so the same limit also covers a machine that slept between polls. The native FractiSynth dock independently checks wind, flux and active regions. A disagreement calls for comparing inputs and timestamps before taking the scene. The health report cannot establish broadcast or ingest state.

### Using current measurements throughout a rundown

With SynthOBS 1.619.2 and FourCast 0.7.1 installed in the same environment, use
`fourcast --mode test --example synthobs-current --solar-reader`. This starts
one loopback reader, supplies the Browser Sources and shows its observation
time in the desk. Closing the bridge releases its listener. Stop any standalone
reader first. A port conflict aborts startup. The embedded Python API is
`with synthobs_stream.reader() as server:` and exposes the same immutable
`server.sample` as the HTTP routes.

Keep the original replay scenes. Make separate scenes using the local
`/opening`, `/wind`, `/phase` and `/lower` views. Bind a second copy of the
rundown to those scenes, reusing the current wind scene for both wind cues.
Keep standby and credits local. Check the observation time on each screen.
In the FractiSynth telemetry HUD, compare the wind UTC minute and speed to
the Browser Source. Independent requests can straddle a sample boundary.
Compare equal timestamps before comparing values. A current wind reading can
coexist with an SWO hold when the calibration feed is missing.
[Native observation limits](telemetry.md#how-long-each-measurement-stays-current)

## Current readings

```sh
uv run --locked synthobs-stream --live --port 8766
```

Run this on the OBS host and keep the terminal open. Disable **Local file** on the current-data sources and use the printed URLs, for example `http://127.0.0.1:8766/wind`. The service binds only to loopback. It contacts the [NOAA SWPC real-time wind feed](https://services.swpc.noaa.gov/json/rtsw/rtsw_wind_1m.json) at startup, then waits 60 seconds between fetches. Neither this service nor FourCast starts a broadcast. Press Ctrl-C to shut down the service.

| Label | Meaning | Operator action |
| --- | --- | --- |
| REPLAY | Packaged observations from 15 December 2026 | Identify the recording and retain its timestamp. |
| WAITING | No verified current sample | Stay on the standby slate. |
| CURRENT | The displayed observation is under ten minutes old and the latest check succeeded within 90 seconds | Compare UTC and the observation time in Preview. |
| HOLD | A poll failed, the data expired, the service disconnected or the timestamp moved backwards | Keep the prior numbers labeled, or cut to local standby. Wait for CURRENT before returning. |

The browser asks the local service for state every five seconds. It removes the current label on a failed request or after twelve seconds without a fresh response. The client timer requires an executing browser. A completely frozen renderer needs an independent operator check. The read-only `/state.json` response contains the status, observation, speed, model outputs and dated points when available. This is a separate stream adapter. The native plugin also processes F10.7 flux and active regions and has its own freshness rules.

## The demonstration

Use [FourCast](https://github.com/docxology/fourcast) 0.4.0 from the corresponding source checkout. Run `fourcast --example synthobs` for a simulated desk. The media kit is available under **Bundles → Download media kit**. It includes the v1 agenda, replay images and selected measurements. The simulation needs neither the server nor an OBS installation.

1. **00:00 through 05:00**. Start on Solar title. At one minute cue Solar wind, inspect the UTC label and take it. Explain how to read the curve.
2. **05:00 through 08:00**. Take Gateway. The instrument dot marks modeled phase, clockwise from the top. The trace remains speed in km/s. Compare measurements with model outputs.
3. **08:00 through 12:00**. Switch to Discussion. Show the transparent lower third above the camera. Collect questions on the operator desk.
4. **12:00 through 16:00**. Take Solar standby for a one-minute interruption drill. Return to Solar wind after checking the label. Keep standby if a required current reading is unavailable.
5. **16:00 through 18:00**. Close with source credits. Export chapters and private notes separately.

For real scene binding, start with FourCast Monitor and choose a scene for each role. Use Test only in a dedicated idle collection. Confirm Preview and Program in OBS. Leave outputs locked. The optional [native console](usage.md) can supply additional shots, including feed 0 for Wavefield, 5 for Telemetry HUD and 6 for Solar Graph with metric 0 for speed. The Python deck buttons do not take scenes.

## Reproducibility

[The replay](../src/synthobs_stream/replay.json) retains time, active flag and speed from 61 active one-minute rows in NOAA SWPC `rtsw_wind_1m.json`, 18:43–19:43 UTC on 15 December 2026. The full source response had SHA-256 `4aa662e8e46f74f65bfc39cc379f70739da0600182db62ce234a73c76f051730`. The moving endpoint will change. The stored subset reproduces the graphic independently.

The final 416.7 km/s observation gives phase 4.06 radians and lock 0.611 through [the SynthOBS gateway model](egs-gateway.md). Only speed and observation time come from NOAA. The eclipse artwork was AI-generated for this project. It is an illustration. Missing intervals over 90 seconds break the plotted line. Acquisition never substitutes this replay for unavailable current data.
