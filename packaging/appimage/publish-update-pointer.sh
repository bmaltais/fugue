#!/usr/bin/env bash
# publish-update-pointer.sh ZSYNC TAG: commit the tag's .zsync as Fugue-x86_64.AppImage.zsync on the `appimage-zsync` branch.
# That file is the address in the AppImage's update information (docs/appimage.md, "Updates"). The branch is an orphan,
# created on first use, never a pull request's head, so nothing else writes or deletes it. Appends one commit per tag; a
# run that changes nothing (a re-run of the same tag) commits nothing. Auth: GH_TOKEN over https.
# Env: GITHUB_REPOSITORY (owner/name) or POINTER_REMOTE (a git URL, the tests' bare repo), POINTER_BRANCH, POINTER_NAME.
set -euo pipefail
[[ $# == 2 ]] || { echo "usage: ${0##*/} ZSYNC TAG" >&2; exit 2; }
zsync=$(realpath "$1"); tag=$2
[[ -s $zsync ]] || { echo "${0##*/}: $1 is missing or empty" >&2; exit 1; }
branch=${POINTER_BRANCH:-appimage-zsync}
name=${POINTER_NAME:-Fugue-x86_64.AppImage.zsync}
remote=${POINTER_REMOTE:-https://github.com/${GITHUB_REPOSITORY:?no POINTER_REMOTE or GITHUB_REPOSITORY}.git}
if [[ -n ${GH_TOKEN:-} && $remote == https://* ]]; then # the token stays out of argv and of the remote URL
  export GIT_CONFIG_COUNT=1 GIT_CONFIG_KEY_0="http.extraheader"
  GIT_CONFIG_VALUE_0="Authorization: basic $(printf 'x-access-token:%s' "$GH_TOKEN" | base64 -w0)"; export GIT_CONFIG_VALUE_0
fi
work=$(mktemp -d); trap 'rm -rf "$work"' EXIT
cd "$work"
git init -q . && git remote add origin "$remote"
for attempt in 1 2 3 4 5; do
  rc=0; git ls-remote --exit-code --heads origin "$branch" >/dev/null || rc=$?
  case $rc in
    0) git fetch -q --depth=1 origin "$branch" && git checkout -q -B "$branch" FETCH_HEAD ;;
    2) git checkout -q --orphan "$branch" ;; # no such branch yet
    *) echo "${0##*/}: cannot reach $remote (git ls-remote exit $rc)" >&2; exit 1 ;;
  esac
  cp "$zsync" "$name"; git add -- "$name"
  if [[ -z $(git status --porcelain) ]]; then echo "$branch already holds this $name: nothing to commit"; exit 0; fi
  git -c user.name="github-actions[bot]" -c user.email="41898282+github-actions[bot]@users.noreply.github.com" \
    commit -q -m "AppImage updates now point at $tag"
  # Not forced: a push that lost a race to another tag's job is refetched and committed again on top of the winner.
  if git push -q origin "$branch"; then echo "$branch: $name now points at $tag"; exit 0; fi
  echo "push of $branch rejected (attempt $attempt), retrying" >&2; sleep $((attempt * 3))
done
echo "${0##*/}: could not push $branch" >&2; exit 1
