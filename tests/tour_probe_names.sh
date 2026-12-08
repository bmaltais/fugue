#!/bin/bash
# tours/lib.sh's probe_wait reads "objectName x y width height": a name with a space in it ("widgetMenuChip-host:SSH host")
# still gives its four numbers, so `dev press` can press it (#848). CTest `tour_probe_names`.
set -euo pipefail
root="${1:-$(cd "$(dirname "$0")/.." && pwd)}"
# shellcheck source=/dev/null
source "$root/tours/lib.sh"
# shellcheck disable=SC2329 # called by probe_wait
probe_all() { printf '%s\n' "widgetMenuChip-host:SSH host 10 20 30 40" "plain 1 2 3 4"; }
status=0
got=$(probe_wait 'widgetMenuChip-*' 1 1)
[[ $got == "10 20 30 40" ]] || { echo "a name with a space: got '$got'"; status=1; }
got=$(probe_wait 'plain' 1 2)
[[ $got == "1 2 3 4" ]] || { echo "a plain name: got '$got'"; status=1; }
exit $status
