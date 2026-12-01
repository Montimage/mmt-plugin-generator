#!/usr/bin/env bash
# Check that a tag may release this version (plan task T5.3, #30).
#
# Usage: bash tests/check_release_tag.sh TAG VERSION [COMMIT]
#
# Run in a git checkout whose refs/remotes/origin/main is fetched (the
# release workflow's build job checks out the whole history). COMMIT
# defaults to HEAD. It passes when:
# - TAG is v<VERSION>, VERSION being the package's version;
# - COMMIT is on origin/main: every release, final or pre-release, is
#   tagged on main, and no release comes from an unmerged branch.
# It prints `prerelease=true` for a PEP 440 pre-release (a, b, rc or .dev)
# and `prerelease=false` otherwise on stdout (for $GITHUB_OUTPUT), and
# exits 1 with a FAIL: line otherwise.
#
# This check runs from the tagged commit's own workflow, so it only guards
# against mistakes: the v* tag ruleset of docs/releasing.md is what keeps
# others from releasing.
set -euo pipefail

fail() { echo "FAIL: $*" >&2; exit 1; }

case "$#" in 2 | 3) ;; *) fail "usage: $0 TAG VERSION [COMMIT]" ;; esac
tag="$1"
version="$2"
commit="${3:-HEAD}"

[ -n "$version" ] || fail "empty version"
[ "$tag" = "v$version" ] || fail "the tag $tag is not v$version, the version in pyproject.toml"

if [[ "$version" =~ (a|b|rc|\.dev)[0-9]+ ]]; then
    prerelease=true
else
    prerelease=false
fi

sha="$(git rev-parse --verify --quiet "$commit^{commit}")" || fail "no commit $commit"
ref=refs/remotes/origin/main
if git rev-parse --verify --quiet "$ref" > /dev/null && git merge-base --is-ancestor "$sha" "$ref"; then
    echo "PASS: $tag releases $version from origin/main ($sha)" >&2
    echo "prerelease=$prerelease"
    exit 0
fi
fail "$sha is not on origin/main: a release is tagged on main"
