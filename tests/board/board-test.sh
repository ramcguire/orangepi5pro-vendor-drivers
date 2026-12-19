#!/usr/bin/env bash
# Install the package beside this script, and the GPU package beside it if that's installed,
# and test the drivers on the hardware, as root on the board (mise run board-test sends it
# there with the packages and the abuse tests):
#
#   ./board-test.sh [--no-install]    # --no-install: test what's installed, e.g. after a reboot
#
# Never reboots. Reloads the modules, so stop their users first. Exits nonzero if a test
# failed; a skipped one is a missing tool. Logs go in log/, and packages stay in deb/ for
# rolling back. The tools and files it needs are the variables below; media/ has the AV1 clips
# and mpp/ Rockchip's MPP with our fix (pack.sh).
set -uo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")" || exit 1

ffmpeg=${FFMPEG:-/opt/rkmpp-bench/bin/ffmpeg} # with rkmpp and rkrga
classify=${RKNN_CLASSIFY:-rknn-classify}
rknn=${RKNN_DIR:-/usr/local/share/opi5-rknn}
name=orangepi5pro-vendor-drivers
check=/usr/lib/$name/check
npu_power=/sys/bus/platform/devices/fdab0000.npu/power/runtime_status
npu_clock=/sys/kernel/debug/clk/scmi_clk_npu/clk_rate

failures=0 skips=0
pass() { echo "PASS $*"; }
fail() { echo "FAIL $*"; failures=$((failures + 1)); }
skip() { echo "SKIP $*"; skips=$((skips + 1)); }
# run <name> <command...>: passes if it exits 0; its output goes to log/<name>.log.
run() {
	local what=$1
	shift
	if timeout -k 5 600 "$@" < /dev/null > "log/$what.log" 2>&1; then
		pass "$what"
	else
		fail "$what (exit $?):"
		tail -n 5 "log/$what.log" | sed 's/^/     /'
	fi
}
installed() { dpkg-query -W -f '${Version}' "$name" 2> /dev/null || true; }
finish() {
	sync
	echo
	echo "$failures failed, $skips skipped: $(installed) on $(uname -r); logs in $PWD/log"
	if [[ -n ${old:-} && $old != "$(installed)" ]]; then
		if [[ -f deb/${name}_${old}_all.deb ]]; then
			echo "To roll back: apt-get install -y --allow-downgrades $PWD/deb/${name}_${old}_all.deb"
		else
			echo "No package of $old in $PWD/deb to roll back to."
		fi
	fi
	[[ $failures -eq 0 ]]
	exit
}

[[ $EUID -eq 0 ]] || { echo "run it as root" >&2; exit 2; }
rm -rf log
mkdir -p log deb
start=$(date '+%F %T')

if [[ ${1:-} != --no-install ]]; then
	old=$(installed)
	debs=("${name}"_*_all.deb)
	[[ ${#debs[@]} -eq 1 && -f ${debs[0]} ]] || { echo "need one package beside the script" >&2; exit 2; }
	mv "${debs[0]}" "$name"-gpu_*_all.deb deb/ 2> /dev/null
	install=("$PWD/deb/${debs[0]}")
	# The GPU package wants the same version: installed, it's upgraded too, or apt removes it.
	if [[ $(dpkg-query -W -f '${Status}' "$name-gpu" 2> /dev/null) == *installed ]]; then
		install+=("$PWD/deb/$name-gpu_${debs[0]#"$name"_}")
	fi
	overlays=$(cat /boot/overlay-user/*.dtbo 2> /dev/null | md5sum)
	run install env DEBIAN_FRONTEND=noninteractive \
		apt-get install -y --reinstall --allow-downgrades "${install[@]}"
	[[ $failures -eq 0 ]] || finish
	if [[ $(cat /boot/overlay-user/*.dtbo 2> /dev/null | md5sum) != "$overlays" ]]; then
		sync
		echo "Not tested yet: the overlays changed. Reboot, then run this again with --no-install."
		exit 3
	fi
	# An upgrade doesn't swap the loaded modules: the tests below want the new build.
	run reloaded "$check" reload
fi

# The installed build is loaded, with the devices' permissions.
run loaded "$check" boot
[[ $failures -eq 0 ]] || finish

# One inference run: <log name> <core mask> <loops>.
infer() {
	"$classify" "$rknn/mobilenet_v1.rknn" "$rknn/dog_224x224.ppm" "$2" "$3" \
		< /dev/null > "log/$1.log" 2>&1 && grep -q '^top5=156:0\.88' "log/$1.log"
}
have_npu=
if command -v "$classify" > /dev/null && [[ -f $rknn/mobilenet_v1.rknn ]]; then have_npu=1; fi

npu() {
	local mask pids=() ok=1 rate=0 now
	[[ -n $have_npu ]] || { skip "NPU inference: no $classify or $rknn"; return; }
	for mask in 0 1 2 4 3 7; do
		if infer "npu-$mask" $mask 200; then
			pass "inference, core mask $mask: $(sed -n 's/^ips=//p' "log/npu-$mask.log")/s"
		else
			fail "inference, core mask $mask: see log/npu-$mask.log"
		fi
	done
	for mask in 1 2 4; do
		infer "npu-client-$mask" $mask 500 &
		pids+=($!)
	done
	# Its clock while busy: idle, it's parked at 200 MHz.
	while kill -0 "${pids[0]}" 2> /dev/null; do
		now=$(cat $npu_clock) && ((now <= rate)) || rate=$now
		sleep 0.1
	done
	for mask in "${pids[@]}"; do wait "$mask" || ok=; done
	if [[ -n $ok ]]; then pass "3 clients at once"; else fail "3 clients at once: see log/npu-client-*.log"; fi
	if [[ $rate -eq 800000000 ]]; then pass "the NPU runs at 800 MHz"; else fail "the NPU runs at ${rate:-?} Hz, not 800 MHz"; fi
	# Immich's ML image has 2.3.0, which has the driver allocate its buffers.
	if [[ ! -f $rknn/2.3.0/librknnrt.so ]]; then
		skip "inference with librknnrt 2.3.0: no $rknn/2.3.0/librknnrt.so"
	elif LD_LIBRARY_PATH=$rknn/2.3.0 infer npu-2.3.0 7 200 && grep -q '^api=2\.3\.0' log/npu-2.3.0.log; then
		pass "inference with librknnrt 2.3.0: $(sed -n 's/^ips=//p' log/npu-2.3.0.log)/s"
	else
		fail "inference with librknnrt 2.3.0: see log/npu-2.3.0.log"
	fi
}

# The NPU powers off a few seconds after its last job.
npu_idle() {
	local i
	for ((i = 0; i < 15; i++)); do
		[[ $(cat $npu_power) != suspended ]] || { pass "the NPU powers off when idle"; return; }
		sleep 1
	done
	fail "the NPU is still $(cat $npu_power) after 15 s idle"
}

av() { timeout -k 5 120 "$ffmpeg" -nostdin -v error "$@" < /dev/null; }
hw=(-hwaccel rkmpp -hwaccel_output_format drm_prime)
scale=scale_rkrga=w=1280:h=720:format=nv12
up=scale_rkrga=w=1920:h=1080:format=nv12
down=scale_rkrga=w=640:h=360:format=nv12
transcode() { av "${hw[@]}" -i "$media/a.mp4" -vf $scale -c:v hevc_rkmpp -b:v 4M -y "$1"; }
scaled_md5() { av "${hw[@]}" -i "$media/a.mp4" -vf "$scale,hwdownload,format=nv12" -f md5 -; }
# The average PSNR, in dB, of an ffmpeg command with the psnr filter; its output goes to stderr.
psnr() {
	timeout 300 "$ffmpeg" -nostdin -hide_banner "$@" -f null - < /dev/null 2>&1 | tee -a /dev/stderr |
		sed -n 's/.*PSNR.* average:\([0-9.]*\).*/\1/p'
}

codecs() {
	local psnr n pids=() ok=1 first md5
	[[ -x $ffmpeg ]] || { skip "codecs: no $ffmpeg"; return; }
	{
		av -f lavfi -i testsrc2=s=1920x1080:r=30:d=10 -pix_fmt nv12 -c:v h264_rkmpp -b:v 8M -y "$media/a.mp4" &&
			transcode "$media/b.mp4"
	} 2> log/codecs.log || { fail "H.264 encode, decode, RGA scale, HEVC encode: see log/codecs.log"; return; }
	# Decoded and scaled in software, for comparison.
	psnr=$(psnr -i "$media/a.mp4" -i "$media/b.mp4" \
		-lavfi '[0:v]scale=1280:720[r];[1:v][r]psnr' 2>> log/codecs.log)
	if awk -v p="${psnr:-0}" 'BEGIN { exit !(p >= 30) }'; then
		pass "H.264 encode, decode, RGA scale, HEVC encode: $psnr dB"
	else
		fail "the transcode doesn't match its source: ${psnr:-no} dB, want 30"
	fi
	# The encoder's output varies between runs; the decoder's and RGA's doesn't.
	first=$(scaled_md5 2>> log/codecs.log)
	for n in 1 2 3; do scaled_md5 > "$media/$n.md5" 2>> log/codecs.log & pids+=($!); done
	for n in "${pids[@]}"; do wait "$n" || ok=; done
	for n in 1 2 3; do
		md5=$(< "$media/$n.md5")
		[[ -n $first && $md5 == "$first" ]] || ok=
	done
	if [[ -n $ok ]]; then pass "3 decodes and scales at once, identical"; else fail "3 decodes and scales at once differ or failed: see log/codecs.log"; fi
}

# AV1 is opt-in. Off, av1_rkmpp must fail at once, even on a corrupt stream, so Immich decodes
# in software. Then on until the next boot (/run/modprobe.d), for the tests below.
av1_conf=/run/modprobe.d/opi5-board-test-av1.conf
av1_param=/sys/module/rk_vcodec/parameters/av1
av1_switch() {
	local rc
	if [[ $(< "$av1_param") == Y ]]; then
		skip "AV1 off by default: it's turned on in /etc/modprobe.d"
	elif [[ ! -x $ffmpeg || ! -f media/noise.ivf ]]; then
		skip "AV1 off by default: no $ffmpeg or media/"
	else
		timeout -s KILL 30 "$ffmpeg" -nostdin -v error -c:v av1_rkmpp -i media/noise.ivf -f null - \
			< /dev/null > log/av1-off.log 2>&1
		rc=$? # 137: killed, hung
		if [[ $rc -ne 0 && $rc -ne 137 ]] && grep -q 'Failed to init MPP context' log/av1-off.log; then
			pass "AV1 off by default: av1_rkmpp refuses, exit $rc"
		else
			fail "AV1 off by default: av1_rkmpp exit $rc, see log/av1-off.log"
		fi
	fi
	mkdir -p "${av1_conf%/*}"
	echo "options rk_vcodec av1=1" > "$av1_conf"
	if "$check" reload > log/av1-on.log 2>&1 && "$check" boot >> log/av1-on.log 2>&1 &&
		[[ $(< "$av1_param") == Y ]]; then
		pass "AV1 turned on"
	else
		fail "AV1 turned on: see log/av1-on.log"
	fi
}

# The AV1 decoder's frames against software's (media/*.md5), with this MPP: <clip> <8 or 10>.
av1_md5() {
	local download=hwdownload,format=nv12,format=yuv420p
	[[ $2 == 8 ]] || download=hwdownload,format=nv15,format=yuv420p10le
	av "${hw[@]}" -c:v av1_rkmpp -i "media/$1.ivf" -vf $download -fps_mode passthrough -f md5 -
}
av1_exact() { [[ $(av1_md5 "$@" 2>> log/av1.log) == "$(< "media/$1.md5")" ]]; }

av1() {
	local n pids=() ok=1
	[[ -x $ffmpeg && -f media/av1.md5 ]] || { skip "AV1: no $ffmpeg or media/"; return; }
	if av1_exact av1 8 && av1_exact av1-10 10; then
		pass "AV1 decode, 8- and 10-bit, bit-exact"
	else
		fail "AV1 decode differs from software's: see log/av1.log"
	fi
	for n in 1 2 3; do av1_exact av1-10 10 & pids+=($!); done
	for n in "${pids[@]}"; do wait "$n" || ok=; done
	if [[ -n $ok ]]; then pass "3 AV1 decodes at once, bit-exact"; else fail "3 AV1 decodes at once: see log/av1.log"; fi
}

# Corrupt AV1 with the fixed MPP: the decoder hangs on some frames, and each timeout resets it
# (which frames depends on the clip: this one, compat's, hangs it about ten times a stream).
# The reset idles its bus through the PMU first (without that the SoC froze) and turns its
# IOMMU back on; decodes must still be right afterwards.
av1_resets() {
	local f since rc kernel resets ok=1
	[[ -x $ffmpeg && -f mpp/librockchip_mpp.so.1 && -f media/noise.ivf ]] ||
		{ skip "AV1 resets: no $ffmpeg, mpp/ or media/"; return; }
	since=$(date '+%F %T')
	for f in noise half ff; do
		LD_LIBRARY_PATH=$PWD/mpp timeout -s KILL 120 "$ffmpeg" -nostdin -v error -c:v av1_rkmpp \
			-i "media/$f.ivf" -f null - < /dev/null >> log/av1-resets.log 2>&1
		rc=$?
		echo "$f: exit $rc" >> log/av1-resets.log
		[[ $rc -lt 124 ]] || { ok=; echo "$f didn't end" >> log/av1-resets.log; }
	done
	sleep 1
	kernel=$(journalctl -k --since "$since" --no-pager -o cat | grep fdc70000)
	resets=$(grep -c 'resetting' <<< "$kernel")
	grep -q 'PMU bus' <<< "$kernel" && ok=
	grep -q 're-enabling the IOMMU' <<< "$kernel" || ok=
	{ [[ $resets -gt 0 ]] && av1_exact av1 8 && LD_LIBRARY_PATH=$PWD/mpp av1_exact av1 8; } || ok=
	if [[ -n $ok ]]; then
		pass "AV1: 3 corrupt streams end, $resets resets, bit-exact afterwards"
	else
		fail "AV1 resets: $resets resets, see log/av1-resets.log, log/av1.log and the kernel log:"
		grep -E 'resetting|IOMMU|PMU' <<< "$kernel" | sort | uniq -c | head -n 5 | sed 's/^/     /'
	fi
}

# One frame scaled up and down 300 times, up right after down: each output is always the same,
# and right. Flicker differs between frames, and RGA3 can keep state from one to the next.
still() {
	local n psnr ok=1
	[[ -x $ffmpeg ]] || { skip "RGA upscale: no $ffmpeg"; return; }
	{
		av -f lavfi -i testsrc2=s=1280x720 -frames:v 1 -pix_fmt nv12 -c:v h264_rkmpp -b:v 8M -y "$media/still.mp4" &&
			av "${hw[@]}" -stream_loop 299 -i "$media/still.mp4" -filter_complex \
				"[0:v]split[a][b];[a]$up,hwdownload,format=nv12[up];[b]$down,hwdownload,format=nv12[down]" \
				-map '[up]' -f framemd5 -y "$media/up.md5" -map '[down]' -f framemd5 -y "$media/down.md5" &&
			av "${hw[@]}" -i "$media/still.mp4" -vf "$up,hwdownload,format=nv12" -f rawvideo -y "$media/up.nv12"
	} 2> log/upscale.log || { fail "RGA upscale: see log/upscale.log"; return; }
	for n in up down; do
		# <frames> <different ones>
		sed '/^#/d; s/.*, *//' "$media/$n.md5" | sort | uniq -c | sort -rn |
			awk '{ n += $1 } END { print n, NR }' > "$media/$n.count"
		echo "$n: $(< "$media/$n.count") (frames, different ones)" >> log/upscale.log
		[[ $(< "$media/$n.count") == "300 1" ]] || ok=
	done
	# RGA3 upscales one source pixel too far right and down, in hardware: shift the reference too.
	psnr=$(psnr -f rawvideo -pix_fmt nv12 -s 1920x1080 -i "$media/up.nv12" -i "$media/still.mp4" \
		-lavfi '[1:v]geq=lum=p(X-1\,Y-1):cb=p(X-1\,Y-1):cr=p(X-1\,Y-1),scale=1920:1080[r];[0:v][r]psnr' 2>> log/upscale.log)
	awk -v p="${psnr:-0}" 'BEGIN { exit !(p >= 30) }' || ok=
	if [[ -n $ok ]]; then
		pass "RGA upscale and downscale, 300 frames each, identical: $psnr dB"
	else
		fail "RGA upscale and downscale: $(< "$media/up.count") and $(< "$media/down.count") (frames, different ones; want 300 1), ${psnr:-no} dB, want 30"
	fi
}

together() {
	local n pids=() ok=1
	[[ -n $have_npu && -f $media/a.mp4 ]] || { skip "NPU and codecs together"; return; }
	for n in 1 2 3; do transcode "$media/c$n.mp4" 2>> log/codecs.log & pids+=($!); done
	infer npu-together 7 3000 || ok=
	for n in "${pids[@]}"; do wait "$n" || ok=; done
	if [[ -n $ok ]]; then pass "NPU and codecs together"; else fail "NPU and codecs together: see log/npu-together.log, log/codecs.log"; fi
}

reloads() {
	local n
	for n in 1 2 3 4 5; do
		if ! "$check" reload > log/reload.log 2>&1 || grep -qE "in use|didn't load|isn't built|holds a fence" log/reload.log ||
			! "$check" boot >> log/reload.log 2>&1; then
			fail "module reload $n of 5:"
			sed 's/^/     /' log/reload.log
			return
		fi
	done
	pass "5 module reloads"
}

media=$(mktemp -d)
# AV1 stays on until the modules next load.
trap 'rm -rf "$media" "$av1_conf"' EXIT

npu
codecs
av1_switch
av1
av1_resets
still
together
run rga2-planes tests/rga2-planes
run rknpu-abuse tests/rknpu-abuse
run mpp-abuse tests/mpp-abuse
run rga-abuse setpriv --bounding-set=-sys_rawio --inh-caps=-sys_rawio tests/rga-abuse
run rga-cache tests/rga-cache
run rga-kill tests/rga-kill
reloads
# Still right after the resets and reloads.
if [[ -n $have_npu ]]; then
	if infer npu-after 7 200; then pass "inference afterwards"; else fail "inference afterwards: see log/npu-after.log"; fi
	npu_idle
fi

journalctl -k --since "$start" --no-pager -o short-monotonic > log/kernel.log
if bad=$(grep -E 'BUG|WARNING:|Oops|Call trace|refcount_t|Unable to handle' log/kernel.log); then
	fail "kernel log:"
	head -n 10 <<< "$bad" | sed 's/^/     /'
else
	pass "no kernel warnings"
fi
finish
