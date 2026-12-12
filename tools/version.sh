#!/usr/bin/env bash
# The package's version, from git: v1.2.3 gives 1.2.3, then 1.2.3+<n>.g<commit>[.dirty];
# untagged 0+g<commit>[.dirty]; without git 0. $GIT_DESCRIBE stands in for git describe.
set -euo pipefail
here=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
# The tree can be another user's, in a container or under sudo.
git=(git -C "$here" -c "safe.directory=$here")

# vX.Y.Z tags only.
describe=${GIT_DESCRIBE:-$("${git[@]}" describe --tags --match 'v[0-9]*.[0-9]*.[0-9]*' --exclude 'v*-*' --dirty 2> /dev/null || true)}
re='^v([0-9]+\.[0-9]+\.[0-9]+)(-([0-9]+)-g([0-9a-f]+))?(-dirty)?$'
if [[ $describe =~ $re ]]; then
	version=${BASH_REMATCH[1]}
	extra=${BASH_REMATCH[2]:+${BASH_REMATCH[3]}.g${BASH_REMATCH[4]}}
	[[ -z ${BASH_REMATCH[5]} ]] || extra+=${extra:+.}dirty
	version+=${extra:++$extra}
elif commit=$("${git[@]}" rev-parse --short=12 HEAD 2> /dev/null); then
	version=0+g$commit
	"${git[@]}" diff --quiet HEAD 2> /dev/null || version+=.dirty
else
	version=0
fi
echo "$version"
