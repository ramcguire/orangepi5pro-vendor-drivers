# shellcheck shell=bash disable=SC2034 # The variables are for the scripts that source it.
# Sourced by the scripts in tools/, tests/ and uboot/. $OUT_DIR overrides out/.

here=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
out=${OUT_DIR:-$here/out}
# The DKMS packages; each one's module is its name with _.
read -r -a packages <<< "$(sed -n 's/^PACKAGES := //p' "$here/Makefile")"

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

die() {
	echo "${0##*/}: $*" >&2
	exit 1
}

# As root (in a container), give files back to the repository's owner.
give_back() {
	[[ $EUID -ne 0 ]] || chown -R --reference="$here" "$@"
}
