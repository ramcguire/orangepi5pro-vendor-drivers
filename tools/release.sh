#!/usr/bin/env bash
# Releases, tagged v<kernel>-<n> (n counts from 1 for each kernel):
#
#   tools/release.sh plan          # for release.yml: tag=<tag>, or tag= for none; why on stderr
#   tools/release.sh check <tag>   # fails unless the tag matches the pinned kernel
#   tools/release.sh notes <tag>   # the release notes, in Markdown (git-cliff with cliff.toml)
#
# A release is due when what the packages are built from changed since the last one:
# userpatches/, drivers/, build.sh (Armbian's pin), the DKMS package's own files and
# scripts, or mise.toml's builder image (the compiler).
set -euo pipefail
# shellcheck source=tools/lib.sh
source "$(dirname "${BASH_SOURCE[0]}")/lib.sh"
cd "$here"
[[ -n $kernel ]] || die "no kernel tag in ${conf#"$here"/}"

plan() {
	local last why max tag
	last=$(git describe --tags --abbrev=0 --match 'v[0-9]*-[0-9]*' HEAD 2> /dev/null || true)
	if [[ -z $last ]]; then
		why="no release yet"
	elif ! git diff --quiet "$last" HEAD -- userpatches drivers build.sh Makefile dkms udev overlays tools/dkms.sh tools/lib.sh; then
		why="userpatches/, drivers/, build.sh or the DKMS package changed since $last"
	elif git diff "$last" HEAD -- mise.toml | grep -q '^[-+]builder = '; then
		why="the builder image changed since $last"
	else
		echo "no release: nothing the packages are built from changed since $last" >&2
		echo "tag="
		return
	fi
	# Every tag counts, merged or not, so a number is never reused.
	max=$(git tag --list "v$kernel-*" | sed -n "s/^v${kernel//./\\.}-\([0-9][0-9]*\)$/\1/p" | sort -n | tail -n 1)
	tag=v$kernel-$((${max:-0} + 1))
	echo "release $tag: $why" >&2
	echo "tag=$tag"
}

check() {
	local tag=${1:?usage: release.sh check <tag>}
	[[ $tag == "v$kernel-"* && ${tag#"v$kernel-"} =~ ^[1-9][0-9]*$ ]] ||
		die "tag $tag doesn't match the pinned kernel: expected v$kernel-<n>"
}

# A pushed tag is on HEAD already; release.yml's isn't yet.
notes() {
	local tag=${1:?usage: release.sh notes <tag>}
	local -a range=(--unreleased --tag "$tag")
	if git rev-parse -q --verify "refs/tags/$tag" > /dev/null; then range=(--current); fi
	KERNEL=$kernel ARMBIAN_TAG=$armbian_tag git cliff --config cliff.toml "${range[@]}"
}

cmd=${1:-}
shift || true
case $cmd in
plan) plan ;;
check) check "$@" ;;
notes) notes "$@" ;;
*) sed -n '2,6p' "$0" >&2; exit 2 ;;
esac
