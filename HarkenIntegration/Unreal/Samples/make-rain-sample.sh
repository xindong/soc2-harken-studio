#!/bin/zsh
# usage: make-rain-sample.sh <HarkenStudioCLI> <rain.wav> <project-dir> <publish-dir>
set -euo pipefail
CLI="$1"; WAV="$2"; PROJECT_DIR="$3"; PUBLISH_DIR="$4"
NAME="$(basename "$PROJECT_DIR")"
PROJECT="$PROJECT_DIR/$NAME.hsp"
SOUND="$(basename "$WAV" .wav)"

"$CLI" init "$PROJECT_DIR" --json >/dev/null
"$CLI" exec import_audio_files --project "$PROJECT" --save --json \
    --args "{\"files\":[\"$WAV\"]}" >/dev/null
STEPS="$(mktemp)"
cat > "$STEPS" <<JSON
[
  {"cmd":"rename_item","args":{"path":"Layers/$SOUND","new_name":"RainLoop"}},
  {"cmd":"set_item_property","args":{"path":"Layers/RainLoop","property":"loopCount","value":0}},
  {"cmd":"create_action","args":{"name":"PlayRain"}},
  {"cmd":"set_item_property","args":{"path":"PlayRain","property":"steps","value":[{"type":"Play","targetName":"RainLoop"}]}},
  {"cmd":"create_action","args":{"name":"StopRain"}},
  {"cmd":"set_item_property","args":{"path":"StopRain","property":"steps","value":[{"type":"Stop","targetName":"RainLoop"}]}}
]
JSON
"$CLI" run --project "$PROJECT" --input "$STEPS" --save --json >/dev/null
rm -f "$STEPS"
PLATFORMS=($("$CLI" list-targets --project "$PROJECT" --json | python3 -c "
import json,sys
for p in json.load(sys.stdin)['result']['platforms']: print('--platform-id'); print(p['id'])"))
"$CLI" build --project "$PROJECT" --all "${PLATFORMS[@]}" --self-clean off --output "$PUBLISH_DIR" --json >/dev/null
"$CLI" list-targets --project "$PROJECT" --json
