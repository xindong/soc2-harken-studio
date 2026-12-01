# Harken Unreal samples

Scripts that author and publish the two sample projects used to verify the Unreal integration. They drive `HarkenStudioCLI`; nothing here is shipped.

| Script | Result |
|---|---|
| `make-placeholder-rain.py <out.wav>` | A seamless 12 s noise loop standing in for rain |
| `make-rain-sample.sh <cli> <rain.wav> <project-dir> <publish-dir>` | `RainLoop` with `PlayRain` and `StopRain` |
| `make-test-tones.py <out-dir>` | The tones the schedule sample is built from |
| `make-schedule-sample.sh <cli> <tones-dir> <project-dir> <publish-dir>` | `PlaySequence`, `PlayDelayed`, `PlayThenStop`, `PlayMusic` |

The Python scripts need `numpy`. Both shell scripts create a new project, so the project directory must not exist; Action identities differ on every run and are printed at the end.

`make-schedule-sample.sh` writes two values straight into the saved project documents because the CLI has no command for them: the Match Container's live response and the Variable label names.
