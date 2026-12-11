#!/usr/bin/env bash
# Releases, tagged vX.Y.Z (semver, from the commits since the last: feat bumps the minor,
# a breaking change the major, or the minor in 0.x, anything else the patch):
#
#   tools/release.sh plan          # for release.yml: tag=<tag>, or tag= for none; why on stderr
#   tools/release.sh check <tag>   # fails unless the tag is vX.Y.Z
#   tools/release.sh notes <tag>   # the release notes, in Markdown (git-cliff with cliff.toml)
#
# A release is due when what the packages are built from changed since the last one: the
# DKMS package (drivers/, dkms/, its overlays, udev rule and scripts), or U-Boot (userpatches/,
# build.sh's Armbian pin, mise.toml's builder image).
set -euo pipefail
# shellcheck source=tools/lib.sh
source "$(dirname "${BASH_SOURCE[0]}")/lib.sh"
cd "$here"
semver='^v(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)\.(0|[1-9][0-9]*)$'

plan() {
	local last why tag
	last=$(git tag --merged HEAD --list 'v*' --sort=-v:refname | grep -E -m1 "$semver" || true)
	if [[ -z $last ]]; then
		why="no release yet"
	elif ! git diff --quiet "$last" HEAD -- drivers dkms udev overlays Makefile tools/dkms.sh tools/lib.sh userpatches build.sh; then
		why="the DKMS package or U-Boot changed since $last"
	elif git diff "$last" HEAD -- mise.toml | grep -q '^[-+]builder = '; then
		why="the builder image changed since $last"
	else
		echo "no release: nothing the packages are built from changed since $last" >&2
		echo "tag="
		return
	fi
	tag=$(git cliff --config cliff.toml --bumped-version 2> /dev/null)
	[[ $tag =~ $semver ]] || die "git cliff gave no version: $tag"
	# Commits the notes leave out (refactor, build) don't bump it.
	if [[ $tag == "$last" ]]; then
		tag=v${BASH_REMATCH[1]}.${BASH_REMATCH[2]}.$((BASH_REMATCH[3] + 1))
	fi
	echo "release $tag: $why" >&2
	echo "tag=$tag"
}

check() {
	local tag=${1:?usage: release.sh check <tag>}
	[[ $tag =~ $semver ]] || die "tag $tag isn't vX.Y.Z"
}

# A pushed tag is on HEAD already; release.yml's isn't yet.
notes() {
	local tag=${1:?usage: release.sh notes <tag>}
	local -a range=(--unreleased --tag "$tag")
	if git rev-parse -q --verify "refs/tags/$tag" > /dev/null; then range=(--current); fi
	ARMBIAN_TAG=$armbian_tag git cliff --config cliff.toml "${range[@]}"
}

cmd=${1:-}
shift || true
case $cmd in
plan) plan ;;
check) check "$@" ;;
notes) notes "$@" ;;
*) sed -n '2,8p' "$0" >&2; exit 2 ;;
esac
