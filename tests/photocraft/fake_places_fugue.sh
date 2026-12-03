#!/bin/sh
# A stand-in `fugue` for the panel's Run on (tests/photocraft/test_photocraft_places.cpp): `canvas places ACTION --json` prints $FAKE_PC_DIR/places.json,
# or Fugue's own refusal when there is none; every call is kept in $FAKE_PC_DIR/places-calls.
dir=${FAKE_PC_DIR:?FAKE_PC_DIR names the folder the scene is in}
printf '%s\n' "$*" >>"$dir/places-calls"
if [ "$1" = canvas ] && [ "$2" = places ]; then
    [ -f "$dir/places.delay" ] && sleep "$(cat "$dir/places.delay")"
    if [ -f "$dir/places.json" ]; then
        cat "$dir/places.json"
        exit 0
    fi
    printf '%s\n' '{"ok": false, "errors": [{"code": "file_not_found", "message": "There is no action nowhere."}]}'
    exit 1
fi
echo "unexpected: $*" >&2
exit 2
