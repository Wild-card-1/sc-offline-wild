#!/usr/bin/env bash
# Commit the current change with a Conventional Commits message and archive the commit as a
# patch file outside the tree, so every session change is reviewable one commit at a time.
#
# Usage:
#   tools/git-save.sh <type> <scope> "<subject>" ["<body>"]
#
# Examples:
#   tools/git-save.sh fix atc "re-assert a live pad token instead of dropping it" "why it matters"
#   SC_PATCH_DIR=/d/patches tools/git-save.sh docs docs "explain the pad token guard"
#
# Staged changes are committed as they are. With nothing staged, tracked modifications are staged
# with `git add -u`; new files must be staged explicitly first, this script does not guess them.
set -euo pipefail

usage() {
    echo "usage: tools/git-save.sh <type> <scope> \"<subject>\" [\"<body>\"]" >&2
    echo "  type: feat|fix|refactor|docs|style|chore|perf|test" >&2
    exit 2
}

[ $# -ge 3 ] || usage
type=$1
scope=$2
subject=$3
body=${4:-}

case "$type" in
    feat|fix|refactor|docs|style|chore|perf|test) ;;
    *) echo "unknown type: $type" >&2; usage ;;
esac

root=$(git rev-parse --show-toplevel)
cd "$root"

if git diff --cached --quiet; then
    if git diff --quiet; then
        echo "nothing staged and no tracked modification; stage new files first" >&2
        exit 1
    fi
    git add -u
    echo "staged tracked modifications (git add -u)"
fi

# Whitespace errors are a warning, not a blocker: the change may predate this commit.
git diff --cached --check || echo "warning: whitespace errors above" >&2

msg="$type($scope): $subject"
if [ -n "$body" ]; then
    git commit -q -m "$msg" -m "$body"
else
    git commit -q -m "$msg"
fi

sha=$(git rev-parse --short HEAD)
dir=${SC_PATCH_DIR:-C:/Users/0963/WorkBuddy/spaces/2026_11_29_19-17-04/git-archive}
mkdir -p "$dir"
out="$dir/$(date +%Y-%m-%d)-$sha-$scope.patch"
git format-patch -1 --stdout HEAD > "$out"

echo "$sha $msg"
echo "patch: $out"
