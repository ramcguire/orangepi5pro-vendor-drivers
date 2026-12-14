#!/usr/bin/env bash
# Build the package, the abuse tests and rga2-planes.c, and pack them with board-test.sh into
# out/board-test.tar (mise run board-test, in the builder image).
set -euo pipefail
# shellcheck source=tools/lib.sh
source "$(dirname "${BASH_SOURCE[0]}")/../../tools/lib.sh"

make -C "$here" deb
make -C "$here/tests/abuse"
aarch64-linux-gnu-gcc -O2 -Wall -Wextra -Werror -static -pthread -o "$out/tests/rga2-planes" "$here/tests/board/rga2-planes.c"
install -m 755 "$here/tests/board/board-test.sh" "$tmp/"
install -m 644 "$out/orangepi5pro-vendor-drivers_$("$here/tools/version.sh")_all.deb" "$tmp/"
install -D -m 755 -t "$tmp/tests" "$out"/tests/*-abuse "$out/tests/rga2-planes"
tar -C "$tmp" -cf "$out/board-test.tar" .
give_back "$out"
