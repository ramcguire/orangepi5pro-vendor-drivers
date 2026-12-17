#!/usr/bin/env python3
"""The soak, as root on the board (mise run soak sends it there): hours of Immich's jobs on the
installed drivers, transcoding through MPP and RGA and machine learning on the NPU, with the
board sampled throughout. Then, if asked, reboots, each checked. With the optional GPU package,
Immich gets the README's three lines for OpenCL, and HDR must be tone mapped on the GPU.

  soak.py start [--hours H] [--reboots N] [--rknn-threads N] [--ocr-concurrency N] [--bundled-librknnrt]
              check the board, start `run` as the opi5-soak unit, which outlives SSH, and return
  soak.py run [the same]
              the soak: start Immich, check its ML runs on the NPU, upload, then rounds of every
              transcode, smart search, face detection and OCR again until the hours pass. Ends
              early on a kernel oops or lockup, a job error in Immich's log, a round without NPU
              interrupts, or three rounds in a row that don't drain. Then the checks, Immich
              torn down, and the reboots if it passed
  soak.py reboots N
              reboot N times, checking the drivers after each boot (a boot unit does it)
  soak.py status
              one line: how far it got
  soak.py stop
              stop after the current round, or the current reboot
  soak.py report
              the PASS/WARN/FAIL lines; exits nonzero on a FAIL

Everything it writes is in /var/lib/opi5-soak/run.
"""

import argparse
import datetime
import hashlib
import json
import os
import re
import secrets
import shutil
import statistics
import subprocess
import sys
import threading
import time
import urllib.error
import urllib.request
import uuid
from pathlib import Path

HERE = Path(__file__).resolve().parent
VERSIONS = HERE.parent / "compat" / "versions"
STATE = Path("/var/lib/opi5-soak")
STACK = STATE / "immich"
INPUT = STATE / "input"
RUN = STATE / "run"
UNIT = "opi5-soak"
REBOOT_UNIT = Path("/etc/systemd/system/opi5-soak-reboot.service")
PACKAGE = "orangepi5pro-vendor-drivers"
CHECK = f"/usr/lib/{PACKAGE}/check"
# AV1 is opt-in; the soak decodes it in hardware.
AV1_PARAM = Path("/sys/module/rk_vcodec/parameters/av1")
AV1_HOW = ("turn it on until the next boot with: echo 'options rk_vcodec av1=1' > /run/modprobe.d/opi5-av1.conf; "
           f"{CHECK} reload")
GPU_PACKAGE = f"{PACKAGE}-gpu"
LIBMALI = "/usr/lib/aarch64-linux-gnu/libmali.so.1"
GPU_LINES = re.compile(r"^( *)#- (/dev/mali0:|/etc/OpenCL:|/usr/lib/aarch64-linux-gnu/libmali\.so\.1:)(\S+).*$", re.M)

PORT = 22284  # not Immich's, which the board's own may have
API = f"http://127.0.0.1:{PORT}/api"
# Named apart from any Immich on the board: cleaning up deletes the project's volumes.
COMPOSE = ("docker", "compose", "--project-name", "opi5-soak-immich")
SERVER = "opi5-soak-immich-server"
ML = "opi5-soak-immich-machine-learning"
FFMPEG = "/usr/lib/jellyfin-ffmpeg/ffmpeg"
# The ML service's settings, set in the override and checked in the running container.
# MODEL_REVISION v2 is the models Immich v4 uses; v3.4's compose file sets it too.
ML_ENVIRONMENT = {
    "MACHINE_LEARNING_MODEL_REVISION": "v2",
    "MACHINE_LEARNING_RKNN_THREADS": "2",  # --rknn-threads; Immich's default is 1
}

# Immich's ML image bundles librknnrt 2.3.0, which froze the board with earlier builds of the driver;
# 2.3.2 is mounted over it, unless --bundled-librknnrt. Rockchip's licence is proprietary, so
# it's downloaded, not committed.
TOOLKIT = "https://raw.githubusercontent.com/airockchip/rknn-toolkit2/42aa1d426c0a9e0869b6374edba009f7208a1926/rknpu2"
DOWNLOADS = {
    "librknnrt.so": (f"{TOOLKIT}/runtime/Linux/librknn_api/aarch64/librknnrt.so",
                     "d31fc19c85b85f6091b2bd0f6af9d962d5264a4e410bfb536402ec92bac738e8"),
    # Smart search for "a dog" must find it first.
    "dog.jpg": (f"{TOOLKIT}/examples/rknn_mobilenet_demo/model/dog_224x224.jpg",
                "c350299c6283d5f62fecf1f845b6b3be9aafec8dff528ca09a129990f0a584b0"),
}

INTERVAL = 60  # seconds between samples
SETUP_TIMEOUT = 5400  # for the first pass over the upload
ROUND_TIMEOUT = 3600
STUCK_ROUNDS = 3
THERMAL_MARGIN = 5  # °C under the passive trip point that warns
MIN_MEM_AVAILABLE_MB = 1024
# Leaks: the board right after a round drains, early in the run against late (the median of
# WINDOW rounds each, after WARMUP). Caches settle, so growth warns: a lead, not proof.
WARMUP, WINDOW = 2, 3
SLAB_GROWTH_MB, DMABUF_GROWTH, MEM_DROP_MB = 200, 64, 1024
MAX_GAP = 3  # intervals between samples before it counts as a stall

# Forced again each round.
ROUND_QUEUES = ["videoConversion", "smartSearch", "faceDetection", "ocr"]
# Must drain, with no failed jobs.
QUEUES = ["metadataExtraction", "thumbnailGeneration", "videoConversion", "smartSearch", "faceDetection",
          "facialRecognition", "ocr"]

KERNEL_FATAL = re.compile(r"\b(Oops|BUG:|Kernel panic|Unable to handle kernel|kernel BUG at|hard LOCKUP|"
                          r"soft lockup|Internal error|external abort)|rcu\S* .*stall", re.I)
KERNEL_ERROR = re.compile(r"WARNING:|refcount_t:|UBSAN:|KASAN|DMA-API:|possible (circular|recursive) locking|"
                          r"inconsistent lock state|suspicious RCU usage|"
                          r"\b(mpp|rkvdec\d?|rkvenc\d?|rga\d?|iommu|rknpu|mali)\b.*\b(fail\w*|error|timeout|fault)\b|"
                          r"RKNPU: soft reset", re.I)
# Immich logs a job that threw, then counts it completed: an ML server answering 500 shows
# only here, not in the failed jobs.
IMMICH_ERROR = re.compile(r"Unable to run job handler|Machine learning request .*failed")
ANSI = re.compile(r"\x1b\[[0-9;]*m")


def lavfi(source):
    return ["-f", "lavfi", "-i", source]


HD = "testsrc2=s=1920x1080:r=30:d=10"
X264 = ["-c:v", "libx264", "-preset", "veryfast"]
X265 = ["-c:v", "libx265", "-preset", "veryfast", "-x265-params", "log-level=error", "-tag:v", "hvc1"]
HDR10 = ("log-level=error:hdr10=1:colorprim=bt2020:transfer=smpte2084:colormatrix=bt2020nc:max-cll=1000,400:"
         "master-display=G(13250,34500)B(7500,3000)R(34000,16000)WP(15635,16450)L(10000000,50)")
# Made with Immich's FFmpeg: name -> (its arguments, why Immich decodes it in software, or None).
VIDEOS = {
    "h264.mp4": (lavfi(HD) + X264 + ["-pix_fmt", "yuv420p"], None),
    "h264-10.mp4": (lavfi(HD) + X264 + ["-pix_fmt", "yuv420p10le"], None),
    "hevc.mp4": (lavfi(HD) + X265 + ["-pix_fmt", "yuv420p"], None),
    "hevc-10.mp4": (lavfi(HD) + X265 + ["-pix_fmt", "yuv420p10le"], None),
    "hevc-4k.mp4": (lavfi(HD.replace("1920x1080", "3840x2160")) + X265 + ["-pix_fmt", "yuv420p"], None),
    "hevc-720p.mp4": (lavfi(HD.replace("1920x1080", "1280x720")) + X265 + ["-pix_fmt", "yuv420p"], None),
    "hevc-10-720p.mp4": (lavfi(HD.replace("1920x1080", "1280x720")) + X265 + ["-pix_fmt", "yuv420p10le"],
                         "10-bit and not scaled"),
    "hdr10-4k.mp4": (lavfi("testsrc2=s=3840x2160:r=60:d=4") + ["-c:v", "libx265", "-preset", "veryfast",
                     "-pix_fmt", "yuv420p10le", "-tag:v", "hvc1", "-color_primaries", "bt2020",
                     "-color_trc", "smpte2084", "-colorspace", "bt2020nc", "-color_range", "tv",
                     "-x265-params", HDR10], None),
    # A phone held upright: landscape frames, with a rotation to apply.
    "rotated.mp4": (["-display_rotation:v:0", "90", "-i", "/soak-input/hevc.mp4", "-c", "copy", "-tag:v", "hvc1"],
                    None),
    "vp9.webm": (lavfi(HD) + ["-c:v", "libvpx-vp9", "-deadline", "realtime", "-cpu-used", "8", "-b:v", "6M"], None),
    "av1.mp4": (lavfi(HD) + ["-c:v", "libsvtav1", "-preset", "12"], None),
    "av1-10.mp4": (lavfi(HD) + ["-c:v", "libsvtav1", "-preset", "12", "-pix_fmt", "yuv420p10le"], None),
    "mpeg4.mov": (lavfi(HD) + ["-c:v", "mpeg4", "-q:v", "4"], "no MPEG-4 decoder here"),
}
HDR = "hdr10-4k.mp4"
# Filler for smart search, face detection and OCR: frames of these as <prefix>-NNN.jpg.
IMAGES = [
    ("fractal", "mandelbrot=size=1024x768:rate=5", 50),
    ("testsrc", "testsrc2=size=1600x1200:rate=1", 50),
    # Seeded: a random seed sometimes repeated a frame, which Immich rejects as a duplicate.
    ("gradient", "gradients=size=1600x900:rate=1:speed=0.05:seed=1", 50),
    ("cellauto", "cellauto=size=800x600:rule=30:rate=2:seed=1", 50),
]
# Photos with known faces (faces/README.md), people left to right. Someone in MIN_FACES photos or
# more must come out as one Immich person holding only their faces (Immich's minFaces default).
MIN_FACES = 3
MIN_IOU = 0.9
FACES = [
    ("apollo11-crew-suits.jpg", "6aeb0f6a2e87485c3943710309ca0b418e9f73b6f215c15c22831843c411fb1d",
     ["armstrong", "collins", "aldrin"]),
    ("apollo11-business-suits.jpg", "5dd45821ac8de3eb433a78c1d4444febf8a01b352cc55558d1808a2ea83eaab1",
     ["aldrin", "armstrong", "collins"]),
    ("apollo11-lm-mockup.jpg", "c07daa5eb56814e7db62a104e13862a7586a76360a6228515fb62d6d23341b42",
     ["collins", "armstrong", "aldrin"]),
    ("apollo11-press-conference.jpg", "c201bd1b10ad1dac27b915e20381298f10757899514e70beab8fd24aedf0ba70",
     ["aldrin", "armstrong", "collins"]),
    ("apollo11-armstrong.jpg", "36c5352c7c554defdc2fa16b9aafda85623885cce7b0ee1f9026904644f70b45", ["armstrong"]),
    ("apollo11-aldrin.jpg", "b04291acb794dd7dba6c45ad1b3df9c0dfab14779971da8a1776fb8753bb2903", ["aldrin"]),
    ("apollo11-collins.jpg", "9184a1fccb6f73bfe691071d925c65abc83f35de602ee0d59adc2174af05b25f", ["collins"]),
    # Behind a mirrored visor: no face.
    ("apollo11-aldrin-visor.jpg", "5df73ddbb5fc7e477c5b9c4b21f0c29c4e45a68c01f557e3df28447baff4e19c", []),
    ("curie-portrait.jpg", "0b4f602472c7f72c8da2530f9a292ff825355b444acc094feb5b9ee72eb25db9", ["curie"]),
    # The same, stored rotated (EXIF orientation 6): Immich rotates it before detection.
    ("curie-portrait-orientation-6.jpg", "f3051ec800a3c6bafe1ed8aa133ff0d313c206ac2051fe73e6e8f42475c128c8",
     ["curie"]),
]
# Immich's own ML test expects this face box in curie-portrait.jpg, in 840x700.
CURIE_BOX, CURIE_SIZE = [271, 159, 356, 273], (840, 700)
# Lines librknnrt 2.3.2 logs on every run that aren't errors.
ML_LOG_KNOWN = re.compile(r"query RKNN_QUERY_INPUT_DYNAMIC_RANGE error, rknn model is static shape type"
                          r"|Get rknn_outputs\[\d+\] size = \d+, but expect size = \d+")
IRQS = {"decoder": "rkvdec", "AV1 decoder": "fdc70000.video-codec", "encoder": "rkvenc", "RGA": "rga",
        "NPU": "npu"}

results = []


class Failed(Exception):
    pass


def record(status, text):
    results.append([status, text])
    print(f"{status} {text}", flush=True)


# --- Files and commands ----------------------------------------------------------------

def read(path, default=""):
    try:
        return Path(path).read_text(errors="replace")
    except OSError:
        return default


def read_json(path):
    try:
        return json.loads(Path(path).read_text())
    except (OSError, ValueError):
        return {}


def write_json(path, data):
    temporary = Path(path).with_suffix(".tmp")
    with temporary.open("w") as handle:
        handle.write(json.dumps(data) + "\n")
        handle.flush()
        os.fsync(handle.fileno())
    temporary.replace(path)


def append_json(path, data):
    with Path(path).open("a") as handle:
        handle.write(json.dumps(data) + "\n")
        handle.flush()
        os.fsync(handle.fileno())


def read_jsonl(path):
    items = []
    for line in read(path).splitlines():
        try:
            items.append(json.loads(line))
        except ValueError:
            pass  # a line cut short by a freeze
    return items


def sha256(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def sh(*command, timeout=600, cwd=None):
    return subprocess.run([str(c) for c in command], cwd=cwd, stdin=subprocess.DEVNULL, capture_output=True,
                          text=True, errors="replace", timeout=timeout)


def must(*command, timeout=600, cwd=None):
    result = sh(*command, timeout=timeout, cwd=cwd)
    if result.returncode:
        last = (result.stderr.strip() or result.stdout.strip()).splitlines()[-3:]
        raise Failed(f"{' '.join(map(str, command[:6]))}: exit {result.returncode}: {' / '.join(last)}")
    return result.stdout


def compose(*args, timeout=900):
    return must(*COMPOSE, *args, timeout=timeout, cwd=STACK)


def boot_id():
    return read("/proc/sys/kernel/random/boot_id").strip()


def unit_active(unit):
    return sh("systemctl", "is-active", "--quiet", unit).returncode == 0


# --- Immich ----------------------------------------------------------------------------

class Immich:
    def __init__(self):
        self.key = None

    def call(self, method, path, body=None, raw=None, ctype="application/json", token=None, timeout=300):
        data = raw if raw is not None else json.dumps(body).encode() if body is not None else None
        request = urllib.request.Request(API + path, data=data, method=method)
        if data is not None:
            request.add_header("Content-Type", ctype)
        if token:
            request.add_header("Authorization", f"Bearer {token}")
        elif self.key:
            request.add_header("x-api-key", self.key)
        try:
            with urllib.request.urlopen(request, timeout=timeout) as response:
                text = response.read()
                return response.status, json.loads(text) if text else None
        except urllib.error.HTTPError as error:
            return error.code, error.read().decode(errors="replace")[:300]
        except (urllib.error.URLError, OSError, ValueError) as error:
            return 0, str(error)

    def must(self, method, path, body=None, **options):
        status, data = self.call(method, path, body, **options)
        if status not in (200, 201, 204):
            raise Failed(f"{method} {path}: HTTP {status}: {str(data)[:200]}")
        return data

    def queues(self):
        """{name: statistics}, empty if Immich doesn't answer. GET /queues, or the older /jobs."""
        status, data = self.call("GET", "/queues", timeout=60)
        if status != 200:
            status, data = self.call("GET", "/jobs", timeout=60)
        return parse_queues(data) if status == 200 else {}

    def force(self, queue):
        status, data = self.call("PUT", f"/jobs/{queue}", {"command": "start", "force": True})
        return None if status in (200, 201) else f"{queue}: HTTP {status}: {str(data)[:100]}"


def parse_queues(data):
    if isinstance(data, list):
        return {q["name"]: q.get("statistics", {}) for q in data}
    return {name: q.get("jobCounts", {}) for name, q in (data or {}).items()}


def pending(queues, names):
    """Jobs still to run in the named queues; empty when they've drained."""
    left = {n: sum(queues.get(n, {}).get(k, 0) for k in ("active", "waiting", "delayed")) for n in names}
    return {n: c for n, c in left.items() if c}


def failed_counts(queues):
    return {name: q.get("failed", 0) for name, q in queues.items()}


def wait_drained(immich, names, timeout, stop=None):
    """Polls until the queues are empty three times in a row. Returns (drained, queues)."""
    began, idle, queues = time.monotonic(), 0, {}
    while time.monotonic() - began < timeout and not (stop and stop.is_set()):
        time.sleep(10)
        queues = immich.queues()
        idle = idle + 1 if queues and not pending(queues, names) else 0
        if idle >= 3:
            return True, queues
    return False, queues


def download(name):
    url, digest = DOWNLOADS[name]
    path = STATE / name
    if path.is_file() and sha256(path) == digest:
        return path
    part = path.with_suffix(".part")
    with urllib.request.urlopen(url, timeout=300) as response, part.open("wb") as handle:
        shutil.copyfileobj(response, handle)
    if sha256(part) != digest:
        part.unlink()
        raise Failed(f"{name} from {url}: sha256 isn't {digest[:12]}")
    part.replace(path)
    return path


def edit_compose(text):
    """What Immich's docs say to do: uncomment both extends sections, for RKMPP and RKNN."""
    services = {"hwaccel.transcoding.yml": "rkmpp", "hwaccel.ml.yml": "rknn"}
    pattern = re.compile(r"^( *)# extends:.*\n\1#   file: (hwaccel\.(?:transcoding|ml)\.yml)\n\1#   service: cpu\b.*$",
                         re.M)
    edited, count = pattern.subn(lambda m: f"{m[1]}extends:\n{m[1]}  file: {m[2]}\n{m[1]}  service: {services[m[2]]}",
                                 text)
    if count != 2:
        raise Failed("docker-compose.yml has changed: not two commented extends sections")
    return edited


def override(text, version, bundled):
    """Beside an Immich that's already here: other names and port, no restarts (after a reboot
    either). The ML container gets the NPU's nodes and librknnrt 2.3.2, unless bundled."""
    names = re.findall(r"^  ([\w-]+):\n    container_name:", text, re.M)
    lines = ["services:"]
    for name in names:
        lines += [f"  {name}:", f"    container_name: opi5-soak-{name}", '    restart: "no"']
        if name == "immich-server":
            lines += ["    ports: !override", f'      - "127.0.0.1:{PORT}:2283"',
                      "    volumes:", f"      - {INPUT}:/soak-input"]
        if name == "immich-machine-learning":
            lines += [f"    image: ghcr.io/immich-app/immich-machine-learning:{version}-rknn",
                      "    devices:", "      - /dev/rknpu:/dev/rknpu", "      - /dev/dma_heap:/dev/dma_heap",
                      *([] if bundled else
                        ["    volumes:", f"      - {STATE / 'librknnrt.so'}:/usr/lib/librknnrt.so:ro"]),
                      "    environment:"] + [f'      {k}: "{v}"' for k, v in ML_ENVIRONMENT.items()]
    if "opi5-soak-immich-machine-learning" not in "\n".join(lines):
        raise Failed("docker-compose.yml has changed: no immich-machine-learning service")
    return "\n".join(lines) + "\n"


def make_env(example, values):
    """example.env with values set: KEY= lines (commented or not) replaced, the rest appended."""
    lines, done = [], set()
    for line in example.splitlines():
        key = re.match(r"^#?\s*([A-Z][A-Z0-9_]*)=", line)
        if key and key[1] in values and key[1] not in done:
            lines.append(f"{key[1]}={values[key[1]]}")
            done.add(key[1])
        else:
            lines.append(line)
    return "\n".join(lines + [f"{k}={v}" for k, v in values.items() if k not in done]) + "\n"


def av1_on():
    try:
        return AV1_PARAM.read_text().strip() == "Y"
    except OSError:
        return False


def gpu_state():
    """None without the optional GPU package; else True when kbase and libmali are ready, or why not."""
    if sh("dpkg-query", "-W", "-f", "${db:Status-Status}", GPU_PACKAGE).stdout != "installed":
        return None
    if not Path("/dev/mali0").is_char_device():
        return f"{GPU_PACKAGE} is installed but there's no /dev/mali0: reboot to give the GPU to kbase"
    if not Path(LIBMALI).is_file():
        return f"{GPU_PACKAGE} is installed but there's no {LIBMALI}: install libmali (README.md)"
    return True


def gpu_lines(text):
    """The README's three lines: Immich's commented ones under rkmpp, with the package's ICD."""
    edited, count = GPU_LINES.subn(lambda m: f"{m[1]}- {m[2]}{m[3]}", text)
    if count != 3:
        raise Failed("hwaccel.transcoding.yml has changed: not three commented lines for OpenCL")
    return edited.replace("- /etc/OpenCL:/etc/OpenCL:ro", f"- /usr/share/{GPU_PACKAGE}/OpenCL:/etc/OpenCL:ro")


def start_stack(gpu, bundled):
    version = re.search(r"^IMMICH=(\S+)", VERSIONS.read_text(), re.M)[1]
    STACK.mkdir(parents=True)
    for name in ("docker-compose.yml", "hwaccel.transcoding.yml", "hwaccel.ml.yml", "example.env"):
        url = f"https://github.com/immich-app/immich/releases/download/{version}/{name}"
        with urllib.request.urlopen(url, timeout=120) as response:
            (STACK / name).write_bytes(response.read())
    text = (STACK / "docker-compose.yml").read_text()
    (STACK / "docker-compose.yml").write_text(edit_compose(text))
    (STACK / "docker-compose.override.yml").write_text(override(text, version, bundled))
    if gpu:
        hwaccel = STACK / "hwaccel.transcoding.yml"
        hwaccel.write_text(gpu_lines(hwaccel.read_text()))
    # Debug logs each FFmpeg command, which shows the tone mapping filter.
    env = make_env((STACK / "example.env").read_text(), {
        "UPLOAD_LOCATION": STACK / "library", "DB_DATA_LOCATION": STACK / "postgres", "IMMICH_VERSION": version,
        "DB_PASSWORD": secrets.token_hex(16), "IMMICH_LOG_LEVEL": "debug"})
    (STACK / ".env").touch(mode=0o600)
    (STACK / ".env").write_text(env)
    compose("pull", "--quiet", timeout=3600)
    # The server exits if Postgres is still setting up its empty directory, and nothing restarts it.
    compose("up", "-d", "--wait", "--wait-timeout", "600", "redis", "database")
    compose("up", "-d", "--wait", "--wait-timeout", "900")
    inside = must("docker", "exec", ML, "sha256sum", "/usr/lib/librknnrt.so").split()[0]
    if bundled:
        runtime = f"its bundled librknnrt (sha256 {inside[:12]})"
    elif inside != DOWNLOADS["librknnrt.so"][1]:
        raise Failed(f"the ML container's librknnrt.so is {inside[:12]}, not 2.3.2")
    else:
        runtime = "librknnrt 2.3.2"
    for key, value in ML_ENVIRONMENT.items():
        have = sh("docker", "exec", ML, "printenv", key).stdout.strip()
        if have != value:
            raise Failed(f"the ML container's {key} is {have or 'unset'}, not {value}")
    if gpu:
        # Without it Immich quietly tone maps on the CPU.
        opencl = sh("docker", "exec", SERVER, FFMPEG, "-hide_banner", "-init_hw_device", "opencl=gpu",
                    "-f", "lavfi", "-i", "nullsrc=d=0.1", "-f", "null", "-")
        if opencl.returncode:
            raise Failed(f"no OpenCL in the server container: {' / '.join(opencl.stderr.strip().splitlines()[-2:])}")
    record("PASS", f"Immich {version} up, its ML on the NPU with {runtime}, "
           + ", ".join(f"{k.removeprefix('MACHINE_LEARNING_')}={v}" for k, v in ML_ENVIRONMENT.items())
           + (", HDR tone mapped on the GPU with OpenCL" if gpu else ", HDR tone mapped on the CPU (no GPU package)"))
    return version


def make_media():
    """The upload, in INPUT: videos and filler made with Immich's own FFmpeg, the faces, the dog.
    INPUT is the server's bind mount, made before it started: emptied, never replaced."""
    for path in INPUT.iterdir():
        path.unlink()
    ffmpeg = ["docker", "exec", SERVER, FFMPEG, "-hide_banner", "-loglevel", "error", "-y"]
    for name, (args, _) in VIDEOS.items():
        must(*ffmpeg, *args, f"/soak-input/{name}", timeout=1800)
    for prefix, source, count in IMAGES:
        must(*ffmpeg, *lavfi(source), "-frames:v", count, "-q:v", "3", f"/soak-input/{prefix}-%03d.jpg", timeout=1800)
    seen = set()
    for path in sorted(INPUT.glob("*.jpg")):  # Immich would reject a copy
        digest = sha256(path)
        if digest in seen:
            path.unlink()
        seen.add(digest)
    for name, digest, _ in FACES:
        if sha256(HERE / "faces" / name) != digest:
            raise Failed(f"faces/{name}: sha256 isn't {digest[:12]}")
        shutil.copy(HERE / "faces" / name, INPUT / name)
    shutil.copy(download("dog.jpg"), INPUT / "dog.jpg")
    return sorted(INPUT.iterdir())


def login(immich):
    user = {"email": "soak@example.invalid", "password": secrets.token_urlsafe(24)}
    for _ in range(60):
        if immich.call("GET", "/server/ping", timeout=10)[0] == 200:
            break
        time.sleep(5)
    immich.must("POST", "/auth/admin-sign-up", {**user, "name": "soak"})
    token = immich.must("POST", "/auth/login", user)["accessToken"]
    immich.key = immich.must("POST", "/api-keys", {"name": "soak", "permissions": ["all"]}, token=token)["secret"]


def configure(immich, ocr_concurrency):
    """Immich's defaults, but for RKMPP, and every video transcoded so H.264 is too."""
    config = immich.must("GET", "/system-config")
    config["ffmpeg"].update(accel="rkmpp", transcode="all")
    if ocr_concurrency:
        config["job"]["ocr"]["concurrency"] = ocr_concurrency
    config = immich.must("PUT", "/system-config", config)
    record("PASS", f"OCR concurrency {config['job']['ocr']['concurrency']}")
    if config["ffmpeg"].get("accelDecode") is not True:
        raise Failed("hardware decoding isn't Immich's default any more")
    if not config["machineLearning"].get("enabled"):
        raise Failed("machine learning isn't Immich's default any more")


def probe_ml(immich):
    """Smart search has the ML server encode the query, so an ML that fails or runs on the CPU
    shows in minutes, not after the upload."""
    before = npu_irqs()
    status, data = immich.call("POST", "/search/smart", {"query": "a dog"}, timeout=900)
    if status != 200:
        raise Failed(f"smart search before the upload: HTTP {status}: {str(data)[:200]}")
    if npu_irqs() == before:
        raise Failed("smart search before the upload ran without NPU interrupts: the ML is on the CPU")
    record("PASS", "smart search before the upload ran on the NPU")


def upload(immich, path):
    boundary, stamp = uuid.uuid4().hex, "2026-01-01T00:00:00.000Z"
    fields = {"fileCreatedAt": stamp, "fileModifiedAt": stamp, "filename": path.name}
    body = b"".join(f'--{boundary}\r\nContent-Disposition: form-data; name="{k}"\r\n\r\n{v}\r\n'.encode()
                    for k, v in fields.items())
    body += (f'--{boundary}\r\nContent-Disposition: form-data; name="assetData"; filename="{path.name}"\r\n'
             "Content-Type: application/octet-stream\r\n\r\n").encode() + path.read_bytes()
    body += f"\r\n--{boundary}--\r\n".encode()
    return immich.must("POST", "/assets", raw=body, ctype=f"multipart/form-data; boundary={boundary}")


def server_log():
    """The server's log in time order: Docker keeps stdout and stderr apart, and errors go to stderr."""
    result = sh("docker", "logs", "--timestamps", SERVER, timeout=300)
    lines = (result.stdout + result.stderr).splitlines()
    return "\n".join(sorted(lines, key=lambda line: line.split(" ", 1)[0].rstrip("Z").ljust(30, "0")))


def parse_transcodes(text):
    """Per asset id: how each transcode started, the fallbacks it retried with, how many succeeded,
    and each FFmpeg command's tone mapping filter (None: none). Immich converts one video at a
    time, so a retry is the last one's."""
    assets, current = {}, None

    def asset(name):
        return assets.setdefault(name, {"starts": [], "fallbacks": [], "done": 0, "tonemaps": []})

    for line in ANSI.sub("", text).splitlines():
        if found := re.search(r"Transcoding video (\S+) (with(?:out)? .*)$", line):
            current = found[1]
            asset(current)["starts"].append(found[2].strip())
        elif " -i " in line and (found := re.search(r"encoded-video/\S*?([0-9a-f-]{36})\.mp4", line)):
            tonemap = re.search(r"\b(tonemap_opencl|tonemapx)\b", line)  # the command, logged at debug
            asset(found[1])["tonemaps"].append(tonemap and tonemap[1])
        elif (found := re.search(r"Retrying with (.*)$", line)) and current:
            assets[current]["fallbacks"].append(found[1].strip())
        elif found := re.search(r"Successfully encoded (\S+)", line):
            asset(found[1])["done"] += 1
    return assets


# --- The board -------------------------------------------------------------------------

def thermal_layout():
    root = Path("/sys/class/thermal")
    zones = []
    for zone in sorted(root.glob("thermal_zone*"), key=lambda p: int(p.name[12:])):
        trips = [(int(read(t, "0") or 0), read(t.with_name(t.name.replace("_temp", "_type"))).strip())
                 for t in sorted(zone.glob("trip_point_*_temp"))]
        zones.append({"path": str(zone), "type": read(zone / "type").strip(), "trips": trips})
    coolers = [{"path": str(c), "type": read(c / "type").strip()}
               for c in sorted(root.glob("cooling_device*"), key=lambda p: int(p.name[14:]))]
    return {"zones": zones, "coolers": coolers}


def number(path):
    try:
        return int(read(path, "0").strip() or 0)
    except ValueError:
        return 0


def sample(layout):
    meminfo = {}
    for line in read("/proc/meminfo").splitlines():
        name, _, rest = line.partition(":")
        if rest.split() and rest.split()[0].isdigit():
            meminfo[name] = int(rest.split()[0])
    dmabuf = re.search(r"Total\s+(\d+)\s+objects", read("/sys/kernel/debug/dma_buf/bufinfo"))
    return {"time": round(time.time()),
            "temps": [number(Path(z["path"]) / "temp") for z in layout["zones"]],
            "states": [number(Path(c["path"]) / "cur_state") for c in layout["coolers"]],
            "mem_available_kb": meminfo.get("MemAvailable", 0), "sunreclaim_kb": meminfo.get("SUnreclaim"),
            "dmabuf_count": int(dmabuf[1]) if dmabuf else None,
            "npu": [int(x) for x in re.findall(r"Core\d+:\s*(\d+)%", read("/sys/kernel/debug/rknpu/load"))],
            "load": read("/proc/loadavg").split()[:3]}


def irq_counts():
    """The codecs', RGA's and NPU's interrupts from /proc/interrupts, "<irq> <name>": total over CPUs."""
    counts = {}
    for line in read("/proc/interrupts").splitlines():
        fields = line.split()
        if not fields or not fields[0].endswith(":") or not re.search("|".join(IRQS.values()), fields[-1]):
            continue
        total = 0
        for value in fields[1:]:
            if not value.isdigit():
                break
            total += int(value)
        counts[f"{fields[0][:-1]} {fields[-1]}"] = total
    return counts


def npu_irqs():
    return sum(count for name, count in irq_counts().items() if IRQS["NPU"] in name)


class KernelLog:
    """The kernel log since the soak began, read through journald's cursor."""

    def __init__(self, since):
        self.cursor, self.since = None, since
        self.fatal, self.errors = [], []

    def scan(self):
        where = ["--after-cursor", self.cursor] if self.cursor else ["--since", f"@{int(self.since)}"]
        result = sh("journalctl", "-k", "-o", "short-monotonic", "--no-pager", "--show-cursor", *where, timeout=120)
        fatal = []
        for line in result.stdout.splitlines():
            if line.startswith("-- cursor: "):
                self.cursor = line[11:]
            elif KERNEL_FATAL.search(line):
                fatal.append(line.strip())
            elif KERNEL_ERROR.search(line):
                self.errors.append(line.strip())
        self.fatal += fatal
        return fatal


class ServerLog:
    """Immich's job errors (IMMICH_ERROR), read since the last scan once `on`."""

    def __init__(self):
        self.on, self.since, self.errors = False, None, []

    def scan(self):
        if not self.on:
            return []
        now = time.time()
        where = ["--since", f"{self.since:.3f}"] if self.since else []
        result = sh("docker", "logs", *where, "--until", f"{now:.3f}", SERVER, timeout=120)
        if result.returncode:
            return []
        self.since = now
        new = [ANSI.sub("", line).strip() for line in (result.stdout + result.stderr).splitlines()
               if IMMICH_ERROR.search(line)]
        self.errors += new
        return new


# --- The checks ------------------------------------------------------------------------

def median(values):
    return statistics.median(values) if values else 0


def evaluate_samples(samples, rounds, layout):
    if not samples:
        return [("FAIL", "samples: none recorded")]
    lines = []
    worst = max((b["time"] - a["time"] for a, b in zip(samples, samples[1:])), default=0)
    lines.append(("WARN" if worst > INTERVAL * MAX_GAP else "PASS",
                  f"samples: {len(samples)}, longest gap {worst} s (every {INTERVAL} s)"))

    zones, coolers = layout.get("zones", []), layout.get("coolers", [])
    if zones and all(len(s["temps"]) == len(zones) for s in samples):
        index = max(range(len(zones)), key=lambda i: max(s["temps"][i] for s in samples))
        peak = max(s["temps"][index] for s in samples)
        passive = [t for z in zones for t, kind in z["trips"] if kind == "passive"]
        critical = [t for z in zones for t, kind in z["trips"] if kind == "critical"]
        where = f"thermal peak {peak / 1000:.1f} °C ({zones[index]['type']})"
        if critical and peak >= min(critical):
            lines.append(("FAIL", f"{where} reached the {min(critical) / 1000:.0f} °C critical trip point"))
        elif passive:
            trip = min(passive)
            lines.append(("WARN" if peak > trip - THERMAL_MARGIN * 1000 else "PASS",
                          f"{where}, {(trip - peak) / 1000:.1f} °C under the {trip / 1000:.0f} °C trip point"))
        else:
            lines.append(("WARN", f"{where}; no passive trip point found"))
        cpu = [i for i, c in enumerate(coolers) if c["type"].startswith("cpufreq")]
        throttled = sum(1 for s in samples if any(s["states"][i] > 0 for i in cpu if i < len(s["states"])))
        lines.append(("WARN" if throttled else "PASS", f"CPU throttled in {throttled} of {len(samples)} samples"))
    else:
        lines.append(("WARN", "thermal: the samples don't match the zones"))

    low = min(s["mem_available_kb"] for s in samples) // 1024
    lines.append(("FAIL" if low < MIN_MEM_AVAILABLE_MB else "PASS",
                  f"lowest MemAvailable {low} MB (fails under {MIN_MEM_AVAILABLE_MB})"))

    idle = [r["idle"] for r in rounds if r.get("drained") and r.get("idle")][WARMUP:]
    if len(idle) < 2 * WINDOW:
        lines.append(("WARN", f"leaks: {len(idle)} rounds after warm-up, too few to compare (needs {2 * WINDOW})"))
        return lines
    early, late = idle[:WINDOW], idle[-WINDOW:]

    def growth(key):
        values = [[x[key] for x in part if x.get(key) is not None] for part in (early, late)]
        return median(values[1]) - median(values[0]) if all(values) else None

    slab, buffers, memory = growth("sunreclaim_kb"), growth("dmabuf_count"), growth("mem_available_kb")
    lines.append(("WARN" if (slab or 0) / 1024 > SLAB_GROWTH_MB else "PASS",
                  f"unreclaimable slab after a round, early to late: {(slab or 0) / 1024:+.0f} MB"))
    lines.append(("WARN", "dma-buf count: debugfs isn't readable") if buffers is None else
                 ("WARN" if buffers > DMABUF_GROWTH else "PASS", f"dma-bufs after a round, early to late: {buffers:+.0f}"))
    lines.append(("WARN" if -(memory or 0) / 1024 > MEM_DROP_MB else "PASS",
                  f"MemAvailable after a round, early to late: {(memory or 0) / 1024:+.0f} MB"))
    return lines


def evaluate_transcodes(videos, log, rounds, gpu):
    """videos: asset id -> file name. Each transcode must start in hardware and never fall back to
    CPU encoding; only the videos expected to fall back to software decoding may. HDR must be
    tone mapped on the GPU with the GPU package, else on the CPU."""
    lines, expected = [], "with RKMPP-accelerated encoding and decoding"
    tonemap = "tonemap_opencl" if gpu else "tonemapx"
    for asset, name in sorted(videos.items(), key=lambda item: item[1]):
        entry, why = log.get(asset), VIDEOS.get(name, (None, None))[1]
        if not entry or not entry["starts"]:
            lines.append(("FAIL", f"{name}: no transcode in Immich's log"))
            continue
        starts = len(entry["starts"])
        wrong = [s for s in entry["starts"] if s != expected]
        cpu = [f for f in entry["fallbacks"] if "acceleration disabled" in f]
        software = len(entry["fallbacks"]) - len(cpu)
        mapped = [t for t in entry["tonemaps"] if t == tonemap]
        if wrong:
            lines.append(("FAIL", f"{name}: a transcode started '{wrong[0]}'"))
        elif cpu:
            lines.append(("FAIL", f"{name}: {len(cpu)} of {starts} transcodes fell back to CPU encoding"))
        elif entry["done"] < starts:
            lines.append(("FAIL", f"{name}: {entry['done']} of {starts} transcodes succeeded"))
        elif name == HDR and (len(mapped) < starts or len(mapped) != len(entry["tonemaps"])):
            others = sorted({str(t) for t in entry["tonemaps"] if t != tonemap})
            lines.append(("FAIL", f"{name}: {len(mapped)} of {len(entry['tonemaps'])} FFmpeg commands for "
                                  f"{starts} transcodes tone mapped with {tonemap}"
                                  + (f", others with {', '.join(others)}" if others else "")))
        elif why and software != starts:
            lines.append(("FAIL", f"{name}: decoded in hardware {starts - software} of {starts} times, expected "
                                  f"software ({why})"))
        elif not why and software:
            lines.append(("FAIL", f"{name}: {software} of {starts} transcodes fell back to software decoding"))
        else:
            lines.append(("PASS" if starts > rounds else "WARN",
                          f"{name}: {starts} transcodes, encoded in hardware, decoded in "
                          + (f"software ({why})" if why else "hardware")
                          + (f", tone mapped on the {'GPU' if gpu else 'CPU'}" if name == HDR else "")
                          + f" (expected {rounds + 1})"))
    return lines


def box_iou(a, b):
    width, height = min(a[2], b[2]) - max(a[0], b[0]), min(a[3], b[3]) - max(a[1], b[1])
    if width <= 0 or height <= 0:
        return 0.0
    inter = width * height
    return inter / ((a[2] - a[0]) * (a[3] - a[1]) + (b[2] - b[0]) * (b[3] - b[1]) - inter)


def evaluate_faces(found):
    """found: file name -> Immich's GET /faces answer (None: not uploaded). Faces are matched to
    people left to right. A mixed or split person fails; one left unassigned warns."""
    lines, photos, of_label, of_person = [], {}, {}, {}
    for _, _, people in FACES:
        for who in people:
            photos[who] = photos.get(who, 0) + 1
    for name, _, people in FACES:
        faces = found.get(name)
        if faces is None:
            lines.append(("FAIL", f"faces in {name}: the asset isn't in Immich"))
            continue
        faces = sorted(faces, key=lambda face: face["boundingBoxX1"])
        lines.append(("PASS" if len(faces) == len(people) else "FAIL",
                      f"faces in {name}: {len(faces)}, expected {len(people)}"))
        if len(faces) != len(people):
            continue
        if name == "curie-portrait.jpg":
            face, (width, height) = faces[0], CURIE_SIZE
            sx, sy = width / face["imageWidth"], height / face["imageHeight"]
            got = [face["boundingBoxX1"] * sx, face["boundingBoxY1"] * sy, face["boundingBoxX2"] * sx,
                   face["boundingBoxY2"] * sy]
            iou = box_iou(got, CURIE_BOX)
            lines.append(("PASS" if iou >= MIN_IOU else "FAIL",
                          f"face box in {name}: IoU {iou:.3f} with Immich's own reference (needs {MIN_IOU})"))
        for who, face in zip(people, faces):
            person = (face.get("person") or {}).get("id")
            of_label.setdefault(who, []).append(person)
            if person:
                of_person.setdefault(person, set()).add(who)
    mixed = sorted("+".join(sorted(labels)) for labels in of_person.values() if len(labels) > 1)
    lines.append(("FAIL" if mixed else "PASS",
                  f"no Immich person mixes people" + (f": {', '.join(mixed)}" if mixed else f" ({len(of_person)} people)")))
    for who in sorted(of_label):
        ids = of_label[who]
        assigned = [p for p in ids if p]
        if photos[who] < MIN_FACES:
            lines.append(("PASS" if not assigned else "WARN",
                          f"{who}: in {photos[who]} photos, {len(assigned)} faces assigned (needs {MIN_FACES})"))
        elif len(set(assigned)) == 1 and len(assigned) == len(ids):
            lines.append(("PASS", f"{who}: all {len(ids)} faces in one person"))
        elif len(set(assigned)) == 1 and len(assigned) >= MIN_FACES:
            lines.append(("WARN", f"{who}: {len(assigned)} of {len(ids)} faces in one person, the rest unassigned"))
        else:
            lines.append(("FAIL", f"{who}: {len(assigned)} of {len(ids)} faces assigned, across "
                                  f"{len(set(assigned))} people"))
    return lines


def check_immich(immich, ids, rounds, irq_before, gpu):
    """Immich's results after the soak, and whether the hardware did the work."""
    queues = immich.queues()
    bad = {n: c for n, c in failed_counts(queues).items() if c and n in QUEUES}
    record("FAIL" if bad else "PASS", "failed jobs in Immich: " + (", ".join(f"{n} {c}" for n, c in bad.items()) or "none"))

    videos = {ids[name]: name for name in VIDEOS if name in ids}
    log = parse_transcodes(server_log())
    for line in evaluate_transcodes(videos, log, rounds, gpu):
        record(*line)
    encoded = STACK / "library" / "encoded-video"
    missing = [name for asset, name in videos.items() if not next(encoded.rglob(f"{asset}*.mp4"), None)]
    record("FAIL" if missing else "PASS", f"encoded videos on disk: {len(videos) - len(missing)} of {len(videos)}"
           + (f", missing {', '.join(missing)}" if missing else ""))

    total = sum(immich.must("GET", "/server/statistics").get(k, 0) for k in ("photos", "videos"))
    items = immich.must("POST", "/search/smart", {"query": "a dog", "size": 1000})["assets"]["items"]
    names = [i.get("originalFileName") for i in items]
    record("PASS" if names[:1] == ["dog.jpg"] else "FAIL", f"smart search 'a dog' first: {', '.join(map(str, names[:3]))}")
    record("PASS" if len(items) >= total else "WARN", f"smart search covers {len(items)} of {total} assets")

    found = {}
    for name, _, _ in FACES:
        status, out = immich.call("GET", f"/faces?id={ids[name]}") if name in ids else (0, None)
        found[name] = out if status == 200 and isinstance(out, list) else None
    for line in evaluate_faces(found):
        record(*line)

    after = irq_counts()
    deltas = {name: count - irq_before.get(name, 0) for name, count in after.items()}
    for what, pattern in IRQS.items():
        seen = {n.split(" ", 1)[1]: d for n, d in deltas.items() if pattern in n}
        record("PASS" if any(seen.values()) else "FAIL", f"{what} interrupts during the soak: "
               + (", ".join(f"{n} +{d}" for n, d in sorted(seen.items())) or "none found"))

    ml = sh("docker", "logs", ML, timeout=300)
    errors = [line for line in (ml.stdout + ml.stderr).splitlines()
              if re.search(r"\b(error|exception|traceback|failed)\b", line, re.I) and not ML_LOG_KNOWN.search(line)]
    record("WARN" if errors else "PASS", f"ML log: {len(errors)} error lines" + (f", first: {errors[0][:160]}" if errors else ""))
    return {"queues": queues, "irq_deltas": deltas, "transcodes": {videos[a]: log.get(a) for a in videos},
            "search_top": names[:10], "faces": {n: len(f) if f is not None else None for n, f in found.items()}}


# --- Phases ----------------------------------------------------------------------------

def preflight():
    problems = []
    if os.geteuid():
        problems.append("run it as root")
    boot = sh(CHECK, "boot")
    if boot.returncode:
        problems.append(f"the drivers aren't ready: {boot.stdout.strip()} {boot.stderr.strip()}")
    if unit_active(UNIT):
        problems.append(f"a soak is running ({UNIT}): soak.py status, or soak.py stop")
    if REBOOT_UNIT.exists():
        problems.append(f"the reboots are running ({REBOOT_UNIT.name})")
    if not shutil.which("docker") or sh("docker", "compose", "version").returncode:
        problems.append("Immich needs Docker and its compose plugin")
    if not Path("/dev/rknpu").exists():
        problems.append("no /dev/rknpu")
    if not av1_on():
        problems.append(f"AV1 is off, the default: {AV1_HOW}")
    if isinstance(gpu := gpu_state(), str):
        problems.append(gpu)
    STATE.mkdir(parents=True, exist_ok=True)
    free = shutil.disk_usage(STATE).free // 2**30
    if free < 20:
        problems.append(f"{free} GiB free in {STATE}; Immich's images and library need 20")
    return problems


def start(args):
    problems = preflight()
    if problems:
        sys.exit("\n".join(problems))
    if RUN.exists():
        shutil.rmtree(RUN)
    RUN.mkdir(parents=True)
    log = RUN / "run.log"
    must("systemd-run", f"--unit={UNIT}", "--collect", "--quiet",
         f"--property=StandardOutput=append:{log}", f"--property=StandardError=append:{log}",
         "systemd-inhibit", "--what=sleep:idle", "--who=opi5-soak", "--why=the soak",
         sys.executable, Path(__file__).resolve(), "run", "--hours", args.hours, "--reboots", args.reboots,
         "--rknn-threads", args.rknn_threads, "--ocr-concurrency", args.ocr_concurrency,
         *(["--bundled-librknnrt"] if args.bundled_librknnrt else []))
    for _ in range(30):
        time.sleep(1)
        if read_json(RUN / "status.json").get("state") == "running":
            print(f"the soak is running: {args.hours:g} h of rounds after setting up Immich (about 20 min), "
                  + ("HDR on the GPU" if gpu_state() is True else "HDR on the CPU (no GPU package)")
                  + (f", then {args.reboots} reboots" if args.reboots else "") + f". Its log: {log}")
            return
    sys.exit(f"{UNIT} didn't start: see {log}")


def run(args):
    ML_ENVIRONMENT["MACHINE_LEARNING_RKNN_THREADS"] = str(args.rknn_threads)
    began, gpu = time.time(), gpu_state()
    status = {"state": "running", "phase": "setup", "boot_id": boot_id(), "started": began, "hours": args.hours,
              "reboots": args.reboots, "gpu": gpu, "rounds": 0, "drained": 0, "kernel_fatal": 0, "kernel_errors": 0}
    lock, done = threading.Lock(), threading.Event()
    layout, kernel, server = thermal_layout(), KernelLog(began), ServerLog()
    write_json(RUN / "layout.json", layout)

    def update(**changes):
        with lock:
            status.update(changes, updated=time.time())
            write_json(RUN / "status.json", status)

    def sampler():
        while True:
            now = sample(layout)
            append_json(RUN / "samples.jsonl", now)
            fatal, errors = kernel.scan(), server.scan()
            reason = f"kernel: {fatal[0][:160]}" if fatal else f"Immich: {errors[0][:160]}" if errors else None
            update(sample=now, kernel_fatal=len(kernel.fatal), kernel_errors=len(kernel.errors),
                   immich_errors=len(server.errors), **({"reason": reason} if reason else {}))
            if reason:
                done.set()
            if done.wait(INTERVAL):
                return

    update()
    thread = threading.Thread(target=sampler, daemon=True)
    thread.start()
    started_docker = sh("docker", "ps").returncode != 0
    reason, data, immich = None, {}, Immich()
    try:
        if started_docker:
            must("systemctl", "start", "docker")
        if STACK.exists():
            if (STACK / "docker-compose.yml").exists():
                sh(*COMPOSE, "down", "--volumes", "--remove-orphans", cwd=STACK)
            shutil.rmtree(STACK)
        if not args.bundled_librknnrt:
            download("librknnrt.so")
        shutil.rmtree(INPUT, ignore_errors=True)
        INPUT.mkdir(parents=True)
        if isinstance(gpu, str):
            raise Failed(gpu)
        data["immich"] = start_stack(gpu is True, args.bundled_librknnrt)
        server.on = True
        files = make_media()
        login(immich)
        configure(immich, args.ocr_concurrency)
        probe_ml(immich)
        ids = {path.name: upload(immich, path)["id"] for path in files}
        record("PASS", f"uploaded {len(ids)} assets: {len(VIDEOS)} videos, {len(FACES)} with faces, the dog, filler")
        irq_before = irq_counts()
        first = time.monotonic()
        drained, queues = wait_drained(immich, QUEUES, SETUP_TIMEOUT, done)
        if not drained and not done.is_set():
            raise Failed(f"the upload didn't drain in {SETUP_TIMEOUT} s: {pending(queues, QUEUES)}")
        record("PASS", f"the upload drained in {time.monotonic() - first:.0f} s")

        deadline = time.time() + args.hours * 3600
        update(phase="rounds", rounds_started=time.time(), deadline=deadline)
        stuck = 0
        while time.time() < deadline and not done.is_set():
            if (RUN / "stop").exists():
                reason = "stopped"
                break
            before, began_round, npu_before = failed_counts(immich.queues()), time.time(), npu_irqs()
            problems = [p for p in map(immich.force, ROUND_QUEUES) if p]
            drained, queues = wait_drained(immich, QUEUES, ROUND_TIMEOUT, done)
            after = failed_counts(queues) if queues else before
            new = {q: c - before.get(q, 0) for q, c in after.items() if c > before.get(q, 0)}
            entry = {"number": status["rounds"] + 1, "started": round(began_round),
                     "seconds": round(time.time() - began_round), "drained": drained and not problems,
                     "failed_new": new, "problems": problems, "npu_irqs": npu_irqs() - npu_before,
                     "idle": sample(layout) if drained else None}
            append_json(RUN / "rounds.jsonl", entry)
            update(rounds=entry["number"], drained=status["drained"] + entry["drained"])
            print(f"round {entry['number']}: {'drained' if drained else 'NOT drained'} in {entry['seconds']} s, "
                  f"NPU interrupts +{entry['npu_irqs']}"
                  + (f", failed {new}" if new else "") + (f", {'; '.join(problems)}" if problems else ""), flush=True)
            if entry["drained"] and not entry["npu_irqs"]:
                reason = f"round {entry['number']} drained without NPU interrupts: the ML is on the CPU"
                break
            stuck = 0 if entry["drained"] else stuck + 1
            if stuck >= STUCK_ROUNDS:
                reason = f"{STUCK_ROUNDS} rounds in a row didn't drain"
                break
        update(phase="checks")
        if not done.is_set():
            data["immich"] = check_immich(immich, ids, status["rounds"], irq_before, gpu is True)
    except (Failed, OSError, subprocess.SubprocessError, KeyError, TypeError) as error:
        reason = f"{type(error).__name__}: {error}"
        record("FAIL", f"the soak itself: {reason}")
        if STACK.exists():
            (RUN / "immich-tail.log").write_text("\n".join(server_log().splitlines()[-200:]) + "\n")
    finally:
        done.set()
        thread.join(timeout=60)
        kernel.scan()
        server.scan()
        if STACK.exists():
            (RUN / "immich.log").write_text(server_log())
            sh(*COMPOSE, "down", "--volumes", "--remove-orphans", cwd=STACK, timeout=900)
            shutil.rmtree(STACK, ignore_errors=True)
        shutil.rmtree(INPUT, ignore_errors=True)
        if started_docker:
            sh("systemctl", "stop", "docker.socket", "docker.service")
        state = ("failed" if kernel.fatal or server.errors or (reason and reason != "stopped")
                 else "stopped" if reason else "done")
        update(state=state, phase="over", ended=time.time(), reason=status.get("reason") or reason,
               kernel_fatal=len(kernel.fatal), kernel_errors=len(kernel.errors), immich_errors=len(server.errors))
        report_soak(status, kernel, server, data)
    if state == "done" and args.reboots and not any(s == "FAIL" for s, _ in results):
        begin_reboots(args.reboots)


def report_soak(status, kernel, server, data):
    """The run's own checks, after Immich's (already in results), into report.json."""
    samples, rounds = read_jsonl(RUN / "samples.jsonl"), read_jsonl(RUN / "rounds.jsonl")
    hours = status["hours"]
    spent = (status["ended"] - status["rounds_started"]) if status.get("rounds_started") else 0
    record("PASS" if status["state"] == "done" and spent >= hours * 3600 * 0.98 else "FAIL",
           f"duration: {spent / 3600:.2f} h of rounds of {hours:g} h, ended {status['state']}"
           + (f": {status['reason']}" if status.get("reason") else ""))
    drained = [r for r in rounds if r["drained"]]
    stuck = [r["number"] for r in rounds if not r["drained"]]
    record("FAIL" if stuck or not rounds else "PASS", f"rounds: {len(drained)} of {len(rounds)} drained"
           + (f" (not: {', '.join(map(str, stuck[:10]))})" if stuck else "")
           + (f", {median([r['seconds'] for r in drained]):.0f} s each" if drained else ""))
    failed = {}
    for r in rounds:
        for queue, count in r["failed_new"].items():
            failed[queue] = failed.get(queue, 0) + count
    record("FAIL" if failed else "PASS", "jobs failed during the rounds: "
           + (", ".join(f"{q} {c}" for q, c in sorted(failed.items())) or "none"))
    record("FAIL" if server.errors else "PASS", f"Immich's log: {len(server.errors)} job errors"
           + (f", first: {server.errors[0][:200]}" if server.errors else ""))
    idle = [r["number"] for r in rounds if r["drained"] and not r.get("npu_irqs", 1)]
    record("FAIL" if idle else "PASS", "rounds without NPU interrupts: " + (", ".join(map(str, idle)) or "none"))
    record("FAIL" if kernel.fatal else "PASS", f"kernel: {len(kernel.fatal)} oops, lockup or panic lines"
           + (f", first: {kernel.fatal[0][:200]}" if kernel.fatal else ""))
    record("FAIL" if kernel.errors else "PASS", f"kernel: {len(kernel.errors)} warnings or driver errors"
           + (f", first: {kernel.errors[0][:200]}" if kernel.errors else ""))
    for line in evaluate_samples(samples, rounds, read_json(RUN / "layout.json")):
        record(*line)
    npu = sum(1 for s in samples if any(s["npu"]))
    record("PASS" if npu else "WARN", f"NPU busy in {npu} of {len(samples)} samples")
    (RUN / "kernel.log").write_text("\n".join(kernel.fatal + kernel.errors) + "\n")
    write_json(RUN / "report.json", {"status": status, "results": results, **data})


def begin_reboots(count):
    """Reboots `count` times: a boot unit checks each boot, then reboots again (after_boot)."""
    write_json(RUN / "reboots.json", {"total": count, "boots": [], "started": time.time()})
    REBOOT_UNIT.write_text(f"""[Unit]
Description=The soak's reboots: check the drivers after a boot, then reboot again
# After the boot check, which is ordered after multi-user.target.
After=multi-user.target {PACKAGE}.service

[Service]
Type=oneshot
ExecStart={sys.executable} {Path(__file__).resolve()} after-boot

[Install]
WantedBy=multi-user.target
""")
    must("systemctl", "daemon-reload")
    must("systemctl", "enable", "--quiet", REBOOT_UNIT.name)
    print(f"rebooting {count} times; soak.py status shows how far it got", flush=True)
    os.sync()
    must("systemctl", "reboot", "--no-block")


def after_boot(args):
    state = read_json(RUN / "reboots.json")
    show = dict(line.split("=", 1) for line in sh("systemctl", "show", "-p", "Result,ExecMainStatus,ActiveState",
                                                    f"{PACKAGE}.service").stdout.splitlines() if "=" in line)
    journal = sh("journalctl", "-b", "-u", f"{PACKAGE}.service", "-o", "cat", "--no-pager").stdout
    card = Path(os.path.realpath("/sys/class/drm/card0/device/driver")).name
    check = sh(CHECK, "boot")
    kernel = sh("journalctl", "-k", "-b", "-o", "cat", "--no-pager", timeout=120).stdout.splitlines()
    boots = state.setdefault("boots", [])
    boots.append({"boot_id": boot_id(), "uptime": float(read("/proc/uptime", "0").split()[0]),
                  "unit": show, "ran_at_boot": " loaded" in journal, "card0": card,
                  "check": check.returncode, "check_output": (check.stdout + check.stderr).strip()[-300:],
                  "kernel": [line for line in kernel if KERNEL_FATAL.search(line) or KERNEL_ERROR.search(line)][:20]})
    more = len(boots) < state.get("total", 0) and not (RUN / "stop").exists()
    if not more:
        state["ended"] = time.time()
        sh("systemctl", "disable", "--quiet", REBOOT_UNIT.name)
        REBOOT_UNIT.unlink(missing_ok=True)
        sh("systemctl", "daemon-reload")
    write_json(RUN / "reboots.json", state)
    os.sync()
    if more:
        sh("systemctl", "reboot", "--no-block")


def evaluate_reboots(state):
    boots = state.get("boots", [])
    lines = [("PASS" if len(boots) == state.get("total") else "FAIL",
              f"reboots: {len(boots)} of {state.get('total')}" + ("" if state.get("ended") else ", still running"))]
    ids = [b["boot_id"] for b in boots]
    if len(set(ids)) != len(ids):
        lines.append(("FAIL", "reboots: a boot was checked twice"))
    for number, boot in enumerate(boots, 1):
        problems = []
        if boot["unit"].get("Result") != "success" or not boot["ran_at_boot"]:
            problems.append(f"the boot check didn't run or failed ({boot['unit'].get('Result')})")
        if boot["card0"] != "rockchip-drm":
            problems.append(f"card0 is {boot['card0']}'s")
        if boot["check"]:
            problems.append(f"check boot: {boot['check_output']}")
        if boot["kernel"]:
            problems.append(f"kernel: {boot['kernel'][0][:160]}")
        lines.append(("FAIL" if problems else "PASS", f"boot {number}: " + ("; ".join(problems) or
                      f"the boot check ran, card0 is rockchip-drm's, up {boot['uptime']:.0f} s when checked")))
    return lines


def status_phase(args):
    status = read_json(RUN / "status.json")
    state = status.get("state", "none")
    if state == "running" and (not unit_active(UNIT) or status.get("boot_id") != boot_id()):
        state = "lost"
    line = f"{state}, {status.get('phase', '-')}: round {status.get('rounds', 0)}"
    if status.get("deadline") and state == "running":
        line += f", {max(0, status['deadline'] - time.time()) / 3600:.1f} h left"
    sample_now = status.get("sample") or {}
    if sample_now:
        line += (f"; {max(sample_now['temps'] or [0]) / 1000:.0f} °C, "
                 f"{sample_now['mem_available_kb'] // 1024} MB available")
    line += (f"; kernel {status.get('kernel_fatal', 0)} fatal, {status.get('kernel_errors', 0)} errors"
             f"; Immich {status.get('immich_errors', 0)} job errors")
    if status.get("reason"):
        line += f"; {status['reason']}"
    reboots = read_json(RUN / "reboots.json")
    if reboots:
        line += f"; reboots {len(reboots.get('boots', []))} of {reboots.get('total')}" + \
            (" done" if reboots.get("ended") else "")
    print(line)


def stop(args):
    (RUN / "stop").write_text("stop\n")
    print("the soak stops after its current round, the reboots after the next boot")


def report(args):
    saved, reboots = read_json(RUN / "report.json"), read_json(RUN / "reboots.json")
    if not saved and not reboots:
        sys.exit("no report yet: soak.py status")
    lines = saved.get("results", []) + (evaluate_reboots(reboots) if reboots else [])
    for status, text in lines:
        print(f"{status} {text}")
    return 1 if any(status == "FAIL" for status, _ in lines) else 0


def reboots_phase(args):
    problems = preflight()
    if problems:
        sys.exit("\n".join(problems))
    RUN.mkdir(parents=True, exist_ok=True)
    (RUN / "stop").unlink(missing_ok=True)
    begin_reboots(args.count)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    phases = parser.add_subparsers(dest="phase", required=True)
    for name in ("start", "run"):
        sub = phases.add_parser(name)
        sub.add_argument("--hours", type=float, default=6)
        sub.add_argument("--reboots", type=int, default=0)
        sub.add_argument("--rknn-threads", type=int, default=2)
        sub.add_argument("--ocr-concurrency", type=int, default=0, help="0: Immich's default")
        sub.add_argument("--bundled-librknnrt", action="store_true", help="Immich's 2.3.0, not 2.3.2")
    phases.add_parser("reboots").add_argument("count", type=int)
    for name in ("after-boot", "status", "stop", "report"):
        phases.add_parser(name)
    args = parser.parse_args()
    handler = {"start": start, "run": run, "reboots": reboots_phase, "after-boot": after_boot,
               "status": status_phase, "stop": stop, "report": report}[args.phase]
    return handler(args) or 0


if __name__ == "__main__":
    sys.exit(main())
