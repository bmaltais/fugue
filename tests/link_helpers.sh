#!/bin/bash
# bin/link-helpers (CTest `link_helpers`): a worktree gets the main checkout's helper builds as links, so its fugue finds a helper on this
# computer; a second run changes nothing, a folder already there is kept, and the main checkout itself is left alone. A scratch repository.
set -euo pipefail
root="${1:-$(cd "$(dirname "$0")/.." && pwd)}"
# A hook's git variables would point the scratch repository's commands at the real one.
unset GIT_DIR GIT_WORK_TREE GIT_INDEX_FILE GIT_OBJECT_DIRECTORY GIT_COMMON_DIR
scratch="$(mktemp -d)"
trap 'rm -rf "$scratch"' EXIT
fail() { echo "link_helpers: $*"; exit 1; }

main="$scratch/fugue"
git init -q "$main"
git -C "$main" -c user.name=t -c user.email=t@t commit -q --allow-empty -m first
mkdir -p "$main/build-helper-cuda" "$main/build-helper-vulkan"
install -m 755 /dev/null "$main/build-helper-cuda/fugue-helper-cuda"
git -C "$main" worktree add -q "$scratch/fugue-slug" -b slug
mkdir "$scratch/fugue-slug/build-helper-vulkan" # one of its own: kept

"$root/bin/link-helpers" "$scratch/fugue-slug"
"$root/bin/link-helpers" "$scratch/fugue-slug" # again: nothing changes, nothing fails
[[ -x $scratch/fugue-slug/build-helper-cuda/fugue-helper-cuda ]] || fail "the CUDA helper is not reachable from the worktree"
[[ $(readlink "$scratch/fugue-slug/build-helper-cuda") == "$main/build-helper-cuda" ]] || fail "build-helper-cuda is not a link to the main checkout's"
[[ -d $scratch/fugue-slug/build-helper-vulkan && ! -L $scratch/fugue-slug/build-helper-vulkan ]] || fail "the worktree's own build-helper-vulkan was replaced"
[[ ! -e $scratch/fugue-slug/build-helper-cpu ]] || fail "a helper the main checkout has not was linked"

"$root/bin/link-helpers" "$main"
[[ ! -L $main/build-helper-cuda && ! -e $main/build-helper-cuda/build-helper-cuda ]] || fail "the main checkout was changed"
echo "link_helpers: ok"
