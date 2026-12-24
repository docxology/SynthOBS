# .github/

GitHub Actions configuration for the public SynthOBS repo: one workflow,
`workflows/verify.yml`, running the engine suite (figures + pytest at 90%
coverage + package smoke), the native-parser behavioral parity test, and a
native plugin compile check on every push/PR. See AGENTS.md for the job
details.

Part of the Fracti lane. Parent: `../README.md`.
