#!/usr/bin/env bash
# A Markdown report of new vendor commits since the pins in drivers/origins.txt, to the files
# we import (check.yml's schedule):
#
#   tools/vendor-report.sh
set -euo pipefail

# shellcheck source=tools/lib.sh
source "$(dirname "${BASH_SOURCE[0]}")/lib.sh"

echo "## Vendor sources since our pins"
echo
# <url> <pin> [(<branch>)], and each file of the package at its path there.
while read -r pkg there origin; do
	[[ -n $pkg && $pkg != \#* ]] || continue
	(cd "$here/drivers/$pkg" && find . -type f | sed 's|^\./||') | while read -r f; do
		if [[ $there != . && $f != include/uapi/* ]]; then f=$there/$f; fi
		printf '%s\t%s\n' "$origin" "$f"
	done
done < "$here/drivers/origins.txt" | LC_ALL=C sort -u > "$tmp/origins"
cut -f1 "$tmp/origins" | LC_ALL=C sort -u | while read -r url pin branch; do
	branch=${branch#(}
	branch=${branch%)}
	name=${url#https://github.com/}
	repo=$tmp/repo-${name//\//-}
	if [[ -n $branch ]]; then
		# A whole kernel: from 90 days before the pin's author date, as its commit dates
		# are out of order.
		since=$(curl -fsSL --retry 3 "https://api.github.com/repos/$name/commits/$pin" |
			grep -oE '"date": *"[^"]+"' | sed -n '1s/.*"\([^"]*\)"$/\1/p') || true
		[[ -n $since ]] || { echo "- $url: no date for \`$pin\`"; continue; }
		args=(--filter=blob:none --single-branch --branch "$branch" --shallow-since="$(date -ud "@$(($(date -ud "$since" +%s) - 90 * 86400))" +%F)")
	else
		args=(--filter=tree:0)
	fi
	if ! git clone -q --bare "${args[@]}" "$url" "$repo" 2> "$tmp/clone.log"; then
		echo "- $url: clone failed: $(tail -n1 "$tmp/clone.log")"
		continue
	fi
	head=$(git -C "$repo" rev-parse --short=12 HEAD)
	if ! git -C "$repo" rev-parse -q --verify "$pin^{commit}" > /dev/null; then
		echo "- $url: pin \`$pin\` not found (head \`$head\`)"
		continue
	fi
	mapfile -t paths < <(awk -F'\t' -v o="$url $pin${branch:+ ($branch)}" '$1 == o { print $2 }' "$tmp/origins" |
		grep -vE '(^|/)(Kconfig|Makefile|Kbuild)$' |
		xargs -r git -C "$repo" ls-tree -r --name-only "$pin" -- || true)
	count=$(git -C "$repo" rev-list --count "$pin..HEAD" -- "${paths[@]}")
	scope="all files"
	[[ ${#paths[@]} -eq 0 ]] || scope="${#paths[@]} of our files"
	echo "- [$name]($url)${branch:+ \`$branch\`}: $count new since \`$pin\` in $scope (head \`$head\`)"
	git -C "$repo" log --format="  - [\`%h\`]($url/commit/%H) %as %s" "$pin..HEAD" -- "${paths[@]}"
done
[[ -s $tmp/origins ]] || echo "No sources in drivers/origins.txt."
echo
echo "Port the ones that matter as commits on drivers/, then move the pin."
