#!/usr/bin/env bash
# Build the packages, the abuse tests, rga2-planes.c, and for AV1 test clips and Rockchip's MPP
# with our fix (userspace/mpp/), and pack them with board-test.sh into out/board-test.tar
# (mise run board-test, in the builder image). The clips and MPP are kept in <dir> (default
# work/board-test) until their inputs change.
set -euo pipefail
# shellcheck source=tools/lib.sh
source "$(dirname "${BASH_SOURCE[0]}")/../../tools/lib.sh"
# shellcheck source=tests/compat/versions
source "$here/tests/compat/versions"
dir=${1:-$here/work/board-test}
mkdir -p "$dir"

make -C "$here" deb deb-gpu
make -C "$here/tests/abuse"
aarch64-linux-gnu-gcc -O2 -Wall -Wextra -Werror -static -pthread -o "$out/tests/rga2-planes" "$here/tests/board/rga2-planes.c"

# The board's FFmpeg builds have no AV1 encoder, and its MPP hangs on corrupt AV1 before the
# hardware sees it: the fixed one lets the streams reach the decoder, and time it out.
stamp="$ROCKCHIP_MPP $(cat "$here/userspace/mpp/develop.patch" "$here/tests/av1-corrupt.py" "$0" | sha256sum)"
if [[ $(cat "$dir/.done" 2> /dev/null) != "$stamp" ]]; then
	echo "building the AV1 clips and MPP $ROCKCHIP_MPP with the fix"
	rm -rf "${dir:?}"/*
	apt-get update -qq
	DEBIAN_FRONTEND=noninteractive apt-get install -qq -y --no-install-recommends cmake ninja-build ffmpeg > /dev/null
	git init -q "$dir/src"
	git -C "$dir/src" fetch -q --depth 1 https://github.com/rockchip-linux/mpp "$ROCKCHIP_MPP"
	git -C "$dir/src" checkout -q FETCH_HEAD
	git -C "$dir/src" apply "$here/userspace/mpp/develop.patch"
	cmake -S "$dir/src" -B "$dir/build" -G Ninja -DCMAKE_SYSTEM_NAME=Linux -DCMAKE_SYSTEM_PROCESSOR=aarch64 \
		-DCMAKE_C_COMPILER=aarch64-linux-gnu-gcc -DCMAKE_CXX_COMPILER=aarch64-linux-gnu-g++ \
		-DCMAKE_BUILD_TYPE=Release -DBUILD_TEST=OFF > "$dir/mpp.log"
	ninja -C "$dir/build" rockchip_mpp >> "$dir/mpp.log"
	mkdir "$dir/media"
	clip=(-hide_banner -loglevel error -y -f lavfi -i testsrc2=s=1920x1080:r=30:d=5 -c:v libsvtav1 -preset 12)
	ffmpeg "${clip[@]}" -pix_fmt yuv420p "$dir/media/av1.ivf"
	ffmpeg "${clip[@]}" -pix_fmt yuv420p10le "$dir/media/av1-10.ivf"
	# Decoded in software, to compare with.
	for f in av1 av1-10; do
		ffmpeg -hide_banner -loglevel error -i "$dir/media/$f.ivf" -f md5 - > "$dir/media/$f.md5"
	done
	"$here/tests/av1-corrupt.py" "$dir/media/av1.ivf" "$dir/media"
	echo "$stamp" > "$dir/.done"
fi

install -m 755 "$here/tests/board/board-test.sh" "$tmp/"
install -m 644 "$out/orangepi5pro-vendor-drivers_$("$here/tools/version.sh")_all.deb" \
	"$out/orangepi5pro-vendor-drivers-gpu_$("$here/tools/version.sh")_all.deb" "$tmp/"
install -D -m 755 -t "$tmp/tests" "$out"/tests/*-abuse "$out"/tests/rga-kill "$out"/tests/rga-cache "$out/tests/rga2-planes"
install -D -m 644 -t "$tmp/media" "$dir"/media/*
install -D -m 644 "$dir/build/mpp/librockchip_mpp.so.0" "$tmp/mpp/librockchip_mpp.so.1"
tar -C "$tmp" -cf "$out/board-test.tar" .
give_back "$out"
