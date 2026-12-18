#!/usr/bin/env bash
# Build what the compatibility tests need and pack it into out/compat.tar (mise run compat,
# in the builder image):
#
#   stacks/<name>/   each FFmpeg, as a static arm64 binary
#   media/           the test videos, with the MD5 of their frames decoded in software
#   immich/          Immich's compose files
#
# Versions are in tests/compat/versions. Builds are kept in <dir> (default work/compat) and
# reused until their versions change.
set -euo pipefail
# shellcheck source=tools/lib.sh
source "$(dirname "${BASH_SOURCE[0]}")/../../tools/lib.sh"
# shellcheck source=tests/compat/versions
source "$here/tests/compat/versions"
dir=${1:-$here/work/compat}
mkdir -p "$dir"
export CCACHE_DIR=$dir/ccache

echo "installing the build tools"
apt-get update -qq
DEBIAN_FRONTEND=noninteractive apt-get install -qq -y --no-install-recommends \
	cmake meson ninja-build nasm ffmpeg > /dev/null

host=aarch64-linux-gnu
cat > "$tmp/cross.ini" << END
[binaries]
c = ['ccache', '$host-gcc']
cpp = ['ccache', '$host-g++']
ar = '$host-ar'
strip = '$host-strip'
pkg-config = 'pkg-config'
[host_machine]
system = 'linux'
cpu_family = 'aarch64'
cpu = 'aarch64'
endian = 'little'
END

# fetch <url> <commit, tag or branch> <dir>
fetch() {
	git init -q "$3"
	git -C "$3" fetch -q --depth 1 "$1" "$2"
	git -C "$3" checkout -q FETCH_HEAD
}
# once <name> <function> <versions...>: runs it in an empty $dir/<name>, unless it already
# ran for these versions with the same function.
once() {
	local name=$1 fn=$2 stamp
	shift 2
	stamp="$* $(declare -f "$fn" | sha256sum)"
	[[ $(cat "$dir/$name/.done" 2> /dev/null) != "$stamp" ]] || return 0
	echo "building $name ($*)"
	rm -rf "${dir:?}/$name"
	mkdir -p "$dir/$name"
	# A subshell, so errexit holds in it.
	(cd "$dir/$name" && "$fn" "$@") > "$dir/$name.log" 2>&1 < /dev/null || {
		tail -n 30 "$dir/$name.log" >&2
		die "$name didn't build: $dir/$name.log"
	}
	echo "$stamp" > "$dir/$name/.done"
}

build_drm() {
	fetch https://gitlab.freedesktop.org/mesa/drm.git "$1" src
	meson setup src build --cross-file "$tmp/cross.ini" --prefix "$PWD/usr" --libdir lib \
		--buildtype release --default-library static -Dauto_features=disabled -Dtests=false
	ninja -C build install
}
# build_mpp <url> <ref>
build_mpp() {
	fetch "$1" "$2" src
	cmake -S src -B build -G Ninja -DCMAKE_SYSTEM_NAME=Linux -DCMAKE_SYSTEM_PROCESSOR=aarch64 \
		-DCMAKE_C_COMPILER=$host-gcc -DCMAKE_CXX_COMPILER=$host-g++ \
		-DCMAKE_C_COMPILER_LAUNCHER=ccache -DCMAKE_CXX_COMPILER_LAUNCHER=ccache \
		-DCMAKE_INSTALL_PREFIX="$PWD/usr" -DCMAKE_BUILD_TYPE=Release \
		-DBUILD_SHARED_LIBS=OFF -DBUILD_TEST=OFF
	ninja -C build install
}
build_rga() {
	fetch https://github.com/nyanmisaka/rk-mirrors "$1" src
	meson setup src build --cross-file "$tmp/cross.ini" --prefix "$PWD/usr" --libdir lib \
		--buildtype release -Dcpp_args=-fpermissive -Dlibdrm=false -Dlibrga_demo=false
	ninja -C build install
	# It only builds a shared one.
	rm usr/lib/librga.so*
	find build -name '*.o' -exec $host-ar crs usr/lib/librga.a {} +
}
# build_ffmpeg <url> <ref> <mpp build> [configure option...]
build_ffmpeg() {
	local url=$1 ref=$2 mpp=$3
	shift 3
	fetch "$url" "$ref" src
	export PKG_CONFIG_LIBDIR=$dir/drm/usr/lib/pkgconfig:$dir/$mpp/usr/lib/pkgconfig:$dir/rga/usr/lib/pkgconfig
	mkdir build
	cd build
	../src/configure --arch=aarch64 --target-os=linux --enable-cross-compile --cross-prefix=$host- \
		--cc="ccache $host-gcc" --cxx="ccache $host-g++" \
		--pkg-config=pkg-config --pkg-config-flags=--static --extra-ldflags=-static \
		--extra-libs="-lstdc++ -lm -lpthread" --disable-autodetect --disable-doc --disable-debug \
		--disable-ffplay --disable-ffprobe --disable-network \
		--enable-version3 --enable-libdrm --enable-rkmpp "$@" || {
		tail -n 40 ffbuild/config.log
		return 1
	}
	make -j"$(nproc)" ffmpeg
	$host-strip -o ../ffmpeg ffmpeg
}
# unpack_jellyfin <release> <sha256>
unpack_jellyfin() {
	curl -fsSL --retry 5 -o release.tar.xz \
		"https://github.com/jellyfin/jellyfin-ffmpeg/releases/download/$1/jellyfin-ffmpeg_${1#v}_portable_linuxarm64-gpl.tar.xz"
	echo "$2  release.tar.xz" | sha256sum -c -
	tar -xJf release.tar.xz --wildcards --no-anchored ffmpeg ffprobe
	find . -mindepth 2 -type f \( -name ffmpeg -o -name ffprobe \) -exec mv -t . {} +
	rm release.tar.xz
}

media() {
	local clip="-hide_banner -loglevel error -y -f lavfi -i" name
	local hd=testsrc2=s=1920x1080:r=30:d=5 x265="-c:v libx265 -preset veryfast -x265-params log-level=error"
	# shellcheck disable=SC2086 # $clip and $x265 are lists of options.
	{
		ffmpeg $clip $hd -c:v libx264 -preset veryfast -pix_fmt yuv420p h264.mp4
		ffmpeg $clip $hd -c:v libx264 -preset veryfast -pix_fmt yuv420p10le h264-10.mp4
		ffmpeg $clip $hd $x265 -pix_fmt yuv420p -tag:v hvc1 hevc.mp4
		ffmpeg $clip $hd $x265 -pix_fmt yuv420p10le -tag:v hvc1 hevc-10.mp4
		ffmpeg $clip $hd -c:v libvpx-vp9 -deadline realtime -cpu-used 8 -b:v 6M -pix_fmt yuv420p vp9.webm
		ffmpeg $clip $hd -c:v libvpx-vp9 -deadline realtime -cpu-used 8 -b:v 6M -pix_fmt yuv420p10le vp9-10.webm
		ffmpeg $clip $hd -c:v libsvtav1 -preset 12 -pix_fmt yuv420p av1.mp4
		ffmpeg $clip $hd -c:v libsvtav1 -preset 12 -pix_fmt yuv420p10le av1-10.mp4
		ffmpeg $clip $hd -c:v libvpx -deadline realtime -cpu-used 8 -b:v 6M -pix_fmt yuv420p vp8.webm
		ffmpeg $clip $hd -c:v mpeg2video -q:v 4 -pix_fmt yuv420p mpeg2.ts
		ffmpeg $clip $hd -c:v mpeg4 -q:v 4 -pix_fmt yuv420p mpeg4.mov
		ffmpeg $clip testsrc2=s=3840x2160:r=60:d=2 -c:v libx265 -preset veryfast -pix_fmt yuv420p10le -tag:v hvc1 \
			-color_primaries bt2020 -color_trc smpte2084 -colorspace bt2020nc -color_range tv \
			-x265-params "log-level=error:hdr10=1:colorprim=bt2020:transfer=smpte2084:colormatrix=bt2020nc:max-cll=1000,400:master-display=G(13250,34500)B(7500,3000)R(34000,16000)WP(15635,16450)L(10000000,50)" \
			hdr10-4k.mp4
		# Immich doesn't scale these, so the decoder's frames go straight to the encoder.
		ffmpeg $clip ${hd/1920x1080/1280x720} $x265 -pix_fmt yuv420p -tag:v hvc1 hevc-720p.mp4
		ffmpeg $clip ${hd/1920x1080/1280x720} $x265 -pix_fmt yuv420p10le -tag:v hvc1 hevc-10-720p.mp4
		# A phone held upright: landscape frames, with a rotation to apply.
		ffmpeg -hide_banner -loglevel error -y -display_rotation:v:0 90 -i hevc.mp4 -c copy -tag:v hvc1 rotated.mp4
	}
	for name in *.*; do
		case $name in *.md5) continue ;; esac
		# The decoder's own frames: <MD5>=<hash>, and how many.
		ffmpeg -hide_banner -loglevel error -noautorotate -i "$name" -f md5 "$name.md5"
		ffprobe -v error -select_streams v:0 -count_packets -show_entries stream=nb_read_packets \
			-of csv=p=0 "$name" | head -n 1 | tr -dc '0-9' > "$name.frames"
	done
	# Corrupt AV1, which software can't decode either: only noise.ivf is used.
	ffmpeg -hide_banner -loglevel error -i av1.mp4 -c copy av1.ivf
	"$here/tests/av1-corrupt.py" av1.ivf .
	rm av1.ivf half.ivf ff.ivf
}
immich() {
	local f
	for f in docker-compose.yml hwaccel.transcoding.yml example.env; do
		curl -fsSL --retry 5 -O "https://github.com/immich-app/immich/releases/download/$1/$f"
	done
}

upstream=https://github.com/FFmpeg/FFmpeg
once drm build_drm "$LIBDRM"
once mpp-rockchip build_mpp https://github.com/rockchip-linux/mpp "$ROCKCHIP_MPP"
once mpp-jellyfin build_mpp https://github.com/nyanmisaka/rk-mirrors "$JELLYFIN_MPP_COMMIT"
once rga build_rga "$JELLYFIN_RGA_COMMIT"
once ffmpeg-rockchip-mpp build_ffmpeg $upstream "$FFMPEG" mpp-rockchip
once ffmpeg build_ffmpeg $upstream "$FFMPEG" mpp-jellyfin
once ffmpeg-rockchip build_ffmpeg https://github.com/nyanmisaka/ffmpeg-rockchip "$FFMPEG_ROCKCHIP_COMMIT" \
	mpp-jellyfin --enable-rkrga
once jellyfin-immich unpack_jellyfin "$JELLYFIN_IMMICH" "$JELLYFIN_IMMICH_SHA256"
stacks="ffmpeg ffmpeg-rockchip-mpp ffmpeg-rockchip jellyfin-immich"
# Tested once while Immich has Jellyfin's newest.
if [ "$JELLYFIN" != "$JELLYFIN_IMMICH" ]; then
	once jellyfin unpack_jellyfin "$JELLYFIN" "$JELLYFIN_SHA256"
	stacks+=" jellyfin"
fi
once media media "$(sha256sum "$here/tests/av1-corrupt.py")"
once immich immich "$IMMICH"

root=$tmp/root
for s in $stacks; do
	install -D -m 755 "$dir/$s/ffmpeg" "$root/stacks/$s/ffmpeg"
done
# compat.py's own, to check the results with.
install -m 755 "$dir/jellyfin-immich/ffprobe" "$root/stacks/jellyfin-immich/"
mkdir "$root/media" "$root/immich"
cp "$dir"/media/*.* "$root/media/"
cp "$dir"/immich/*.* "$root/immich/"
cp "$here/tests/compat/versions" "$root/"
install -m 755 "$here"/tests/compat/*.py "$root/"
mkdir -p "$out"
tar -C "$root" -cf "$out/compat.tar" .
give_back "$out/compat.tar"
ls -lh "$out/compat.tar"
