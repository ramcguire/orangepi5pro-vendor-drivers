#!/bin/sh
# Drop executable bits that patches give to non-scripts.
#
#   tools/patch-modes.sh [--check] x.patch...
#
# A file copied in from Windows or a bind mount can come out 755, and git format-patch
# records that as a mode change. Only scripts (.sh, .py, .pl, .awk, scripts/) stay
# executable. --check lists the patches it would change and fails instead of writing them.
set -eu

check=
if [ "${1-}" = --check ]; then
	check=1
	shift
fi

status=0
tmp=$(mktemp)
trap 'rm -f "$tmp"' EXIT
for patch; do
	awk '
		function script(p) { return p ~ /(^|\/)scripts\// || p ~ /\.(sh|py|pl|awk)$/ }
		# A block that only changed the mode goes entirely.
		function flush() { if (n > 1) for (i = 1; i <= n; i++) print buf[i]; n = 0 }
		/^diff --git / { flush(); path = $4; sub(/^b\//, "", path); inblock = 1; n = 0 }
		/^-- $/ { flush(); inblock = 0 }
		!inblock {
			# The diffstat summary, before the first diff.
			if ($0 ~ /^ mode change 100644 => 100755 / && !script($NF)) next
			if ($0 ~ /^ create mode 100755 / && !script($NF)) sub(/100755/, "100644")
			print
			next
		}
		!script(path) && (/^old mode 100644/ || /^new mode 100755/) { next }
		!script(path) && /^new file mode 100755/ { sub(/100755/, "100644") }
		{ buf[++n] = $0 }
		END { flush() }
	' "$patch" >"$tmp"
	cmp -s "$patch" "$tmp" && continue
	if [ -n "$check" ]; then
		echo "$patch: makes non-scripts executable" >&2
		status=1
	else
		cat "$tmp" >"$patch"
	fi
done
exit "$status"
