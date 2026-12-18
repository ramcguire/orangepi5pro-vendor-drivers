"""The FFmpeg tests: each stack decodes, scales and encodes the test videos through the
drivers, and the output is compared with software's. Run by compat.py."""

import re
import resource
import subprocess
import tempfile
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
MEDIA = HERE / "media"
# Compares the outputs: it decodes everything in software.
JUDGE = HERE / "stacks/jellyfin-immich/ffmpeg"
PROBE = HERE / "stacks/jellyfin-immich/ffprobe"
MIN_PSNR = 30  # dB; scalers differ, so RGA's output is only near software's

# family: which options a build has. FFmpeg's own rkmpp code has no RGA filters and no
# -hwaccel; ffmpeg-rockchip and Jellyfin's FFmpeg share theirs.
STACKS = {
    "ffmpeg-rockchip-mpp": "upstream",
    "ffmpeg": "upstream",
    "ffmpeg-rockchip": "rockchip",
    "jellyfin-immich": "jellyfin",
    "jellyfin": "jellyfin",
}

VDPU = "needs the VDPU121 decoder, which has no driver here"
SPINS = ("MPP's AV1 parser spins forever on an OBU it can't parse, before the hardware sees it: "
         "worked around in userspace/mpp/, not yet in MPP, and the reason AV1 is off by default")
NO_DECODER = "FFmpeg has no rkmpp decoder for it"
NO_10BIT = "FFmpeg's rkmpp decoders have no 10-bit format"
NO_RGA = "FFmpeg has no RGA filters"
NO_TONEMAPX = "only Jellyfin's FFmpeg has tonemapx"


class Failed(Exception):
    pass


def errors(text):
    """The first errors, nearest the cause, and the last."""
    lines = [line.strip() for line in text.strip().splitlines()]
    return " / ".join(lines if len(lines) < 4 else [*lines[:2], lines[-1]])[:400]


def call(ffmpeg, *args, timeout=180):
    """ffmpeg's stdout and stderr."""
    command = [str(ffmpeg), "-nostdin", "-hide_banner", "-loglevel", "error", "-y", *map(str, args)]
    try:
        result = subprocess.run(command, stdin=subprocess.DEVNULL, capture_output=True, text=True,
                                errors="replace", timeout=timeout)
    except subprocess.TimeoutExpired:
        raise Failed(f"no end after {timeout} s") from None
    if result.returncode:
        raise Failed(errors(result.stderr) or f"exit {result.returncode}")
    return result.stdout, result.stderr


def frames_in(path):
    out = subprocess.run([str(PROBE), "-v", "error", "-select_streams", "v:0", "-count_packets",
                          "-show_entries", "stream=nb_read_packets", "-of", "csv=p=0", str(path)],
                         capture_output=True, text=True).stdout
    return int(re.sub(r"\D", "", out) or 0)


def source_frames(source):
    return int((MEDIA / f"{source}.frames").read_text())


def compare(output, source, reference="null", loops=1):
    """The output's PSNR against the source put through the software filters in reference."""
    want = source_frames(source) * loops
    if (have := frames_in(output)) != want:
        raise Failed(f"{have} frames, want {want}")
    # psnr pairs frames by time, and the files' time bases differ: number them instead.
    number = "format=yuv420p,settb=1/25,setpts=N"
    result = subprocess.run(
        [str(JUDGE), "-nostdin", "-hide_banner", "-i", str(output), "-noautorotate", "-i", str(MEDIA / source),
         "-lavfi", f"[0:v]{number}[have];[1:v]{reference},{number}[want];[have][want]psnr=shortest=1",
         "-f", "null", "-"], stdin=subprocess.DEVNULL, capture_output=True, text=True, errors="replace", timeout=600)
    found = re.search(r"PSNR.* average:([\d.]+|inf)", result.stderr)
    if not found:
        raise Failed(f"can't compare it: {errors(result.stderr)}")
    if float(found[1]) < MIN_PSNR:
        raise Failed(f"the picture is wrong: {found[1]} dB, want {MIN_PSNR}")
    return f"{found[1]} dB"


def hardware(family, codec, afbc=False):
    """The input options that decode in hardware, by name: software can't stand in."""
    options = [] if family == "upstream" else ["-hwaccel", "rkmpp", "-hwaccel_output_format", "drm_prime"]
    return [*options, *(["-afbc", "rga"] if afbc else []), "-c:v", f"{codec}_rkmpp"]


def decode(codec, source, depth=8):
    """Hardware's frames must be software's, bit for bit."""
    def test(ffmpeg, family, tmp):
        download = "hwdownload,format=nv12,format=yuv420p" if depth == 8 else "hwdownload,format=nv15,format=yuv420p10le"
        out, _ = call(ffmpeg, *hardware(family, codec), "-noautorotate", "-i", MEDIA / source, "-map", "0:v:0",
                      "-vf", download, "-fps_mode", "passthrough", "-f", "md5", "-")
        if out.strip() != (MEDIA / f"{source}.md5").read_text().strip():
            raise Failed("the frames differ from software's")
        return "bit-exact"
    return test


def ends(codec, source, timeout=60):
    """A corrupt stream must end, however it ends: a hang would stall a transcode forever."""
    def test(ffmpeg, family, tmp):
        command = [str(ffmpeg), "-nostdin", "-hide_banner", "-loglevel", "error", *hardware(family, codec),
                   "-i", str(MEDIA / source), "-f", "null", "-"]
        try:
            result = subprocess.run(command, stdin=subprocess.DEVNULL, capture_output=True, text=True,
                                    errors="replace", timeout=timeout)
        except subprocess.TimeoutExpired:
            raise Failed(f"no end after {timeout} s") from None
        if "Decoder not found" in result.stderr:
            raise Failed(errors(result.stderr))
        return f"ends, exit {result.returncode}"
    return test


def encode(codec):
    def test(ffmpeg, family, tmp):
        call(ffmpeg, "-i", MEDIA / "h264.mp4", "-pix_fmt", "nv12", "-c:v", f"{codec}_rkmpp", "-b:v", "12M", tmp / "out.mp4")
        return compare(tmp / "out.mp4", "h264.mp4")
    return test


def filtered(source, codec, hw, sw, download="nv12", afbc=False):
    """An RGA filter's output, against the same in software."""
    def test(ffmpeg, family, tmp):
        call(ffmpeg, *hardware(family, codec, afbc), "-i", MEDIA / source, "-filter_complex",
             f"[0:v]{hw},hwdownload,format={download}[v]", "-map", "[v]", "-c:v", "ffv1", tmp / "out.mkv")
        return compare(tmp / "out.mkv", source, sw)
    return test


def transcode(source, codec, to, hw=None, sw="null", afbc=False, check=True, loops=1):
    """Decode, filter and encode without copying the frames to the CPU, and how fast."""
    def test(ffmpeg, family, tmp):
        before, start = resource.getrusage(resource.RUSAGE_CHILDREN), time.monotonic()
        call(ffmpeg, "-stream_loop", loops - 1, *hardware(family, codec, afbc), "-i", MEDIA / source,
             *(["-vf", hw] if hw else []), "-c:v", f"{to}_rkmpp", "-b:v", "12M", tmp / "out.mp4")
        seconds, after = time.monotonic() - start, resource.getrusage(resource.RUSAGE_CHILDREN)
        cpu = after.ru_utime + after.ru_stime - before.ru_utime - before.ru_stime
        speed = f"{source_frames(source) * loops / seconds:.0f} fps, {100 * cpu / seconds:.0f}% of a CPU core"
        if not check:
            if frames_in(tmp / "out.mp4") != source_frames(source) * loops:
                raise Failed("frames are missing")
            return speed
        # Looped, the comparison is of the first pass.
        return f"{compare(tmp / 'out.mp4', source, sw, loops)}, {speed}"
    return test


SCALE = "scale_rkrga=w=1280:h=720:format=nv12"
TONEMAP = ("scale_rkrga=-2:1080:format=p010:afbc=1:async_depth=4,hwdownload,format=p010,"
           "tonemapx=tonemap=hable:desat=0:p=bt709:t=bt709:m=bt709:r=pc:peak=100:format=yuv420p,hwupload")

# As subtitles are drawn: a BGRA picture, partly transparent (overlay_rkrga takes only RGB).
SUBTITLE = "testsrc=s=640x360:d=0.04,format=bgra,colorkey=black:0.1:0"
# overlay_rkrga converts to RGB and back by the video's tags, and the test videos have none.
TAG = "setparams=range=tv:colorspace=bt709"

# (group, name, test, {family or "*": why it isn't supported})
TESTS = [
    ("Decode", "H.264", decode("h264", "h264.mp4"), {}),
    ("Decode", "H.264, 10-bit", decode("h264", "h264-10.mp4", 10), {"upstream": NO_10BIT}),
    ("Decode", "HEVC", decode("hevc", "hevc.mp4"), {}),
    ("Decode", "HEVC, 10-bit", decode("hevc", "hevc-10.mp4", 10), {"upstream": NO_10BIT}),
    ("Decode", "VP9", decode("vp9", "vp9.webm"), {}),
    ("Decode", "VP9, 10-bit", decode("vp9", "vp9-10.webm", 10), {"upstream": NO_10BIT}),
    ("Decode", "AV1", decode("av1", "av1.mp4"), {"upstream": NO_DECODER}),
    ("Decode", "AV1, 10-bit", decode("av1", "av1-10.mp4", 10), {"upstream": NO_DECODER}),
    ("Decode", "AV1, corrupt: ends", ends("av1", "noise.ivf"), {"upstream": NO_DECODER, "*": SPINS}),
    ("Decode", "VP8", decode("vp8", "vp8.webm"), {"*": VDPU}),
    ("Decode", "MPEG-2", decode("mpeg2", "mpeg2.ts"), {"upstream": NO_DECODER, "*": VDPU}),
    ("Decode", "MPEG-4", decode("mpeg4", "mpeg4.mov"), {"upstream": NO_DECODER, "*": VDPU}),
    ("Encode", "H.264", encode("h264"), {}),
    ("Encode", "HEVC", encode("hevc"), {}),
    ("RGA", "Scale", filtered("h264.mp4", "h264", SCALE, "scale=1280:720"), {"upstream": NO_RGA}),
    ("RGA", "Scale 10-bit to P010, from AFBC",
     filtered("hevc-10.mp4", "hevc", "scale_rkrga=w=1280:h=720:format=p010:afbc=1", "scale=1280:720", "p010", True),
     {"upstream": NO_RGA}),
    ("RGA", "Crop and rotate",
     filtered("h264.mp4", "h264", "vpp_rkrga=cw=1280:ch=720:cx=320:cy=180:transpose=clock:format=nv12",
              "crop=1280:720:320:180,transpose=clock"), {"upstream": NO_RGA}),
    ("RGA", "Overlay",
     filtered("h264.mp4", "h264", f"{TAG}[a];{SUBTITLE},hwupload[b];[a][b]overlay_rkrga=x=64:y=64:format=nv12",
              f"{TAG}[a];{SUBTITLE}[b];[a][b]overlay=64:64"), {"upstream": NO_RGA}),
    ("Transcode on the hardware", "H.264 to HEVC", transcode("h264.mp4", "h264", "hevc"), {}),
    ("Transcode on the hardware", "H.264 to HEVC, 720p", transcode("h264.mp4", "h264", "hevc", SCALE, "scale=1280:720"),
     {"upstream": NO_RGA}),
    ("Transcode on the hardware", "AV1 to H.264, 720p", transcode("av1.mp4", "av1", "h264", SCALE, "scale=1280:720"),
     {"upstream": NO_DECODER}),
    ("Transcode on the hardware", "4K HEVC 10-bit to 1080p H.264, AFBC",
     transcode("hdr10-4k.mp4", "hevc", "h264", "scale_rkrga=-2:1080:format=nv12:afbc=1:async_depth=4", afbc=True,
               check=False, loops=5), {"upstream": NO_RGA}),
    ("Transcode on the hardware", "4K HDR10 to 1080p SDR H.264, tone mapped on the CPU",
     transcode("hdr10-4k.mp4", "hevc", "h264", TONEMAP, afbc=True, check=False, loops=2),
     {"upstream": NO_RGA, "rockchip": NO_TONEMAPX}),
]


def run(versions):
    """One result per stack and test; compat.py prints and saves them."""
    for stack, family in STACKS.items():
        if stack == "jellyfin" and versions["JELLYFIN"] == versions["JELLYFIN_IMMICH"]:
            continue  # Immich's, tested as jellyfin-immich
        ffmpeg = HERE / "stacks" / stack / "ffmpeg"
        for group, name, test, limits in TESTS:
            why = limits.get(family) or limits.get("*")
            with tempfile.TemporaryDirectory(prefix="compat-", dir="/var/tmp") as tmp:
                try:
                    works, detail = "yes", test(ffmpeg, family, Path(tmp))
                except (Failed, OSError, subprocess.SubprocessError) as error:
                    works, detail = "no", str(error)
            yield {"stack": stack, "group": group, "test": name, "works": works, "detail": detail,
                   "expect": "no" if why else "yes", "why": why}
