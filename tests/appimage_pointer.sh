#!/usr/bin/env bash
# packaging/appimage/publish-update-pointer.sh against a local bare repo standing in for GitHub: no network.
set -euo pipefail
root="${1:-$(cd "$(dirname "$0")/.." && pwd)}"
script="$root/packaging/appimage/publish-update-pointer.sh"
work="$(mktemp -d)"; trap 'rm -rf "$work"' EXIT
fail() { echo "FAIL: $*" >&2; exit 1; }
export HOME="$work/home"; mkdir "$HOME"; export GIT_CONFIG_GLOBAL=/dev/null GIT_CONFIG_SYSTEM=/dev/null
git init -q --bare "$work/remote.git"
export POINTER_REMOTE="$work/remote.git"
pub() { "$script" "$@" >"$work/out" 2>&1 || { cat "$work/out" >&2; return 1; }; }
holds() { git --git-dir "$work/remote.git" show "appimage-zsync:Fugue-x86_64.AppImage.zsync" | cmp -s - "$1"; }
printf 'zsync for t1\n' >"$work/t1"; printf 'zsync for t2\n' >"$work/t2"

# 1: the first tag creates the branch as an orphan with the one file
pub "$work/t1" v0.1.0-t1 || fail "first publish failed"
holds "$work/t1" || fail "the branch does not hold the first .zsync"
[[ $(git --git-dir "$work/remote.git" rev-list --count appimage-zsync) == 1 ]] || fail "not one commit"
[[ $(git --git-dir "$work/remote.git" ls-tree -r --name-only appimage-zsync) == Fugue-x86_64.AppImage.zsync ]] || fail "more than the one file"
[[ $(git --git-dir "$work/remote.git" log -1 --format=%s appimage-zsync) == *v0.1.0-t1* ]] || fail "the commit does not name the tag"
[[ $(git --git-dir "$work/remote.git" for-each-ref --format='%(refname)' | grep -vc '^refs/heads/appimage-zsync$' || true) == 0 ]] || fail "another ref was made"

# 2: the next tag is a second commit on top, a re-run of the same tag commits nothing
pub "$work/t2" v0.1.0-t2 || fail "second publish failed"
holds "$work/t2" || fail "the branch does not hold the second .zsync"
[[ $(git --git-dir "$work/remote.git" rev-list --count appimage-zsync) == 2 ]] || fail "not two commits"
pub "$work/t2" v0.1.0-t2 || fail "a re-run failed"
[[ $(git --git-dir "$work/remote.git" rev-list --count appimage-zsync) == 2 ]] || fail "a re-run committed"
grep -q 'nothing to commit' "$work/out" || fail "a re-run did not say it changed nothing"

# 3: a push that loses a race (another tag's job pushes between this one's fetch and push) is retried on top of the winner
git clone -q "$work/remote.git" "$work/rival" 2>/dev/null
real_git=$(command -v git); mkdir "$work/bin"
cat >"$work/bin/git" <<WRAP
#!/bin/sh
# the script's first push is preceded by the rival's own, the way a lost race looks
if [ "\$1" = push ] && [ ! -e "$work/raced" ]; then
  touch "$work/raced"
  (cd "$work/rival" && $real_git checkout -q appimage-zsync && printf 'rival\n' >Fugue-x86_64.AppImage.zsync && $real_git add -A &&
    $real_git -c user.name=r -c user.email=r@x commit -q -m rival && $real_git push -q "$work/remote.git" appimage-zsync)
fi
exec $real_git "\$@"
WRAP
chmod +x "$work/bin/git"
printf 'zsync for t3\n' >"$work/t3"
PATH="$work/bin:$PATH" pub "$work/t3" v0.1.0-t3 || fail "the lost race was not retried"
grep -q 'retrying' "$work/out" || fail "no race happened"
holds "$work/t3" || fail "after the race the branch does not hold the third .zsync"
[[ $(git --git-dir "$work/remote.git" rev-list --count appimage-zsync) == 4 ]] || fail "the rival's commit was lost or the history rewritten"

# 4: errors: an unreachable remote and an empty file fail, no branch is made
rc=0; POINTER_REMOTE="$work/nowhere.git" "$script" "$work/t1" v1 >/dev/null 2>&1 || rc=$?
[[ $rc != 0 ]] || fail "an unreachable remote succeeded"
: >"$work/empty"; rc=0; "$script" "$work/empty" v1 >/dev/null 2>&1 || rc=$?
[[ $rc != 0 ]] || fail "an empty .zsync was published"

# 5: the string in build-appimage.sh names this branch and file (they are one address in two places)
# shellcheck disable=SC2016 # the $arch is the file's own text
grep -q 'update_info="zsync|https://raw.githubusercontent.com/bmaltais/fugue/appimage-zsync/Fugue-$arch.AppImage.zsync"' "$root/packaging/appimage/build-appimage.sh" ||
  fail "build-appimage.sh's update information does not name the appimage-zsync branch and file"
echo OK
