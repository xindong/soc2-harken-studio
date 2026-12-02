#!/bin/zsh
# usage: make-schedule-sample.sh <HarkenStudioCLI> <tones-dir> <project-dir> <publish-dir>
set -euo pipefail
CLI="$1"; TONES="$2"; PROJECT_DIR="$3"; PUBLISH_DIR="$4"
NAME="$(basename "$PROJECT_DIR")"
PROJECT="$PROJECT_DIR/$NAME.hsp"

"$CLI" init "$PROJECT_DIR" --json >/dev/null
"$CLI" exec import_audio_files --project "$PROJECT" --save --json --args \
    "{\"files\":[\"$TONES/SegA.wav\",\"$TONES/SegB.wav\",\"$TONES/SegC.wav\",\"$TONES/LongX.wav\",\"$TONES/LongY.wav\"]}" >/dev/null
STEPS="$(mktemp)"
cat > "$STEPS" <<JSON
[
  {"cmd":"create_item","args":{"name":"Sequence","type":"Container"}},
  {"cmd":"set_item_property","args":{"path":"Layers/Sequence","property":"mode","value":2}},
  {"cmd":"set_item_property","args":{"path":"Layers/Sequence","property":"playType","value":1}},
  {"cmd":"add_child_to_container","args":{"container_path":"Layers/Sequence","child_path":"Layers/SegA"}},
  {"cmd":"add_child_to_container","args":{"container_path":"Layers/Sequence","child_path":"Layers/SegB"}},
  {"cmd":"add_child_to_container","args":{"container_path":"Layers/Sequence","child_path":"Layers/SegC"}},
  {"cmd":"create_action","args":{"name":"PlaySequence"}},
  {"cmd":"set_item_property","args":{"path":"PlaySequence","property":"steps","value":[{"type":"Play","targetName":"Sequence"}]}},
  {"cmd":"create_action","args":{"name":"PlayDelayed"}},
  {"cmd":"set_item_property","args":{"path":"PlayDelayed","property":"steps","value":[{"type":"Play","targetName":"LongX"},{"type":"Play","targetName":"LongY","delay":1000}]}},
  {"cmd":"create_action","args":{"name":"PlayThenStop"}},
  {"cmd":"set_item_property","args":{"path":"PlayThenStop","property":"steps","value":[{"type":"Play","targetName":"LongX"},{"type":"Stop","targetName":"LongX","delay":2000}]}}
]
JSON
"$CLI" run --project "$PROJECT" --input "$STEPS" --save --json >/dev/null
rm -f "$STEPS"

# Transition: a Match Container that follows the Variable MusicState while playing.
"$CLI" exec import_audio_files --project "$PROJECT" --save --json --args \
    "{\"files\":[\"$TONES/StateCalm.wav\",\"$TONES/StateTense.wav\"]}" >/dev/null
cat > "$STEPS" <<JSON
[
  {"cmd":"set_item_property","args":{"path":"Layers/StateCalm","property":"loopCount","value":0}},
  {"cmd":"set_item_property","args":{"path":"Layers/StateTense","property":"loopCount","value":0}},
  {"cmd":"create_item","args":{"name":"MusicState","type":"Variable","kind":"Step"}},
  {"cmd":"create_item","args":{"name":"Music","type":"Container"}},
  {"cmd":"set_item_property","args":{"path":"Layers/Music","property":"mode","value":4}},
  {"cmd":"add_child_to_container","args":{"container_path":"Layers/Music","child_path":"Layers/StateCalm"}},
  {"cmd":"add_child_to_container","args":{"container_path":"Layers/Music","child_path":"Layers/StateTense"}},
  {"cmd":"get_item_info","args":{"path":"Variables/MusicState"}},
  {"cmd":"get_item_info","args":{"path":"Layers/Music"}}
]
JSON
"$CLI" run --project "$PROJECT" --input "$STEPS" --save --json | python3 -c "
import json, sys
results = json.load(sys.stdin)['results']
variable, music = results[7]['result'], results[8]['result']
labels = variable['components']['variable']['labels']
selection = music['components']['selection']
table = selection['selections']
axis = variable['runtime_stable_id']
table['matchAxes'] = [axis]
match = table['match']
match['ruleOrdinalHighWater'] = 2
match['occurrenceOrdinalHighWater'] = 2
match['shared']['entries'] = json.loads(json.dumps(table['sequence']['shared']['entries']))
children = [entry['childGuid'] for entry in table['sequence']['shared']['entries']]
match['shared']['matchRows'] = [
    {'stableRuleOrdinal': ordinal, 'target': child,
     'cells': {axis: {'labelId': labels[ordinal]['id']}}}
    for ordinal, child in enumerate(children)]
transitions = selection['transitions']
rule = transitions['rules'][0]
# The source fade-out must stay within 8192 frames at the mix rate.
rule['sourceFadeOut']['durationSeconds'] = 0.15
rule['targetFadeIn']['durationSeconds'] = 0.5
json.dump([
    {'cmd': 'set_item_property', 'args': {'path': 'Layers/Music', 'property': 'selections', 'value': table}},
    {'cmd': 'set_item_property', 'args': {'path': 'Layers/Music', 'property': 'transitions', 'value': transitions}},
    {'cmd': 'create_action', 'args': {'name': 'PlayMusic'}},
    {'cmd': 'set_item_property', 'args': {'path': 'PlayMusic', 'property': 'steps',
                                          'value': [{'type': 'Play', 'targetName': 'Music'}]}}], sys.stdout)
" > "$STEPS.next"
"$CLI" run --project "$PROJECT" --input "$STEPS.next" --save --json >/dev/null
rm -f "$STEPS" "$STEPS.next"
# HarkenStudioCLI exposes neither matchResponse nor Variable label names; both are
# written to the saved project documents directly.
python3 - "$PROJECT_DIR" <<'PY'
import glob, json, sys
root = sys.argv[1]
(music,) = glob.glob(f"{root}/Layers/Music__*.vp")
document = json.load(open(music, encoding="utf-8"))
document["content"]["components"]["selection"]["matchResponse"] = 1
json.dump(document, open(music, "w", encoding="utf-8"), indent=4, ensure_ascii=False)
(variable,) = glob.glob(f"{root}/Variables/MusicState__*.vp")
document = json.load(open(variable, encoding="utf-8"))
labels = document["content"]["components"]["variable"]["labels"]
labels[0]["name"], labels[1]["name"] = "Calm", "Tense"
json.dump(document, open(variable, "w", encoding="utf-8"), indent=4, ensure_ascii=False)
PY
PLATFORMS=($("$CLI" list-targets --project "$PROJECT" --json | python3 -c "
import json,sys
for p in json.load(sys.stdin)['result']['platforms']: print('--platform-id'); print(p['id'])"))
"$CLI" build --project "$PROJECT" --all "${PLATFORMS[@]}" --self-clean off --output "$PUBLISH_DIR" --json >/dev/null
"$CLI" list-targets --project "$PROJECT" --json
