#!/bin/bash
# No QML file opens an address with `Qt.openUrlExternally` unless it is a local path: an address from a template.json, a model catalog
# entry, a provider definition or a note goes through the WebLink singleton (src/canvas/web_link.h), which opens only a plain web
# address and shows the encoded form it opens. A call on a local file path is allowed by saying so on its own line with
# `lint:local-path`. Comment lines are not calls.
set -euo pipefail
root="${1:?usage: qml_web_links.sh <checkout>}"
bad=$(cd "$root" && grep -rnE --include='*.qml' --include='*.js' 'openUrlExternally' src \
      | grep -vE '^[^:]+:[0-9]+:[[:space:]]*(//|\*)' | grep -v 'lint:local-path' || true)
if [ -n "$bad" ]; then
  echo "qml_web_links: Qt.openUrlExternally on something that may not be a local path (use WebLink.open, or mark a local path with lint:local-path):" >&2
  echo "$bad" >&2
  exit 1
fi
