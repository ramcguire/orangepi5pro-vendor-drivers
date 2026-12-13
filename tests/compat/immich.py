"""The Immich test: the release's own compose files with only the rkmpp service turned on, and
Immich's default settings but for RKMPP. Uploads the test videos, and reads from Immich's log
how each was transcoded: it quietly falls back to software. Run by compat.py."""

import json
import os
import re
import secrets
import shutil
import subprocess
import time
import urllib.error
import urllib.request
import uuid
from pathlib import Path

import ffmpeg

HERE = Path(__file__).resolve().parent
STACK = Path("/var/lib/opi5-compat-immich")
PORT = 22283  # not Immich's, which the board's own may have
API = f"http://127.0.0.1:{PORT}/api"
SERVER = "immich-server"
# The files name the project immich, as any install does: cleaning up would delete its containers
# and volumes.
COMPOSE = ("docker", "compose", "--project-name", "opi5-compat-immich")
TIMEOUT = 1800

NO_CORE = "decoded in software: its decoder has no driver here"
NO_CONVERT = "decoded in software: Immich sends the 10-bit frames to an 8-bit encoder unless it also scales them"
# (file, name, why it's only encoded in hardware, software filters to compare with)
VIDEOS = [
    ("h264.mp4", "H.264", None, "scale=1280:720"),
    ("h264-10.mp4", "H.264, 10-bit", None, "scale=1280:720"),
    ("hevc.mp4", "HEVC", None, "scale=1280:720"),
    ("hevc-10.mp4", "HEVC, 10-bit", None, "scale=1280:720"),
    ("hevc-720p.mp4", "HEVC, 720p (not scaled)", None, "null"),
    ("hevc-10-720p.mp4", "HEVC, 10-bit 720p (not scaled)", NO_CONVERT, "null"),
    ("rotated.mp4", "HEVC, rotated (a phone held upright)", None, None),
    ("hdr10-4k.mp4", "4K HDR10 (tone mapped on the CPU)", None, None),
    ("vp9.webm", "VP9", None, "scale=1280:720"),
    ("av1.mp4", "AV1", NO_CORE, "scale=1280:720"),
    ("mpeg4.mov", "MPEG-4", NO_CORE, "scale=1280:720"),
]


def docker():
    """Start Docker if it's stopped. Returns whether it was."""
    def ok(*command):
        return subprocess.run(command, capture_output=True).returncode == 0

    if not shutil.which("docker") or not ok("docker", "compose", "version"):
        raise ffmpeg.Failed("Immich needs Docker and its compose plugin")
    if ok("docker", "ps"):
        return False
    if not ok("systemctl", "start", "docker"):
        raise ffmpeg.Failed("Docker doesn't start: see journalctl -u docker")
    return True


def sh(*command, timeout=600):
    return subprocess.run(command, cwd=STACK, stdin=subprocess.DEVNULL, capture_output=True, text=True,
                          errors="replace", timeout=timeout)


def must(*command, timeout=600):
    result = sh(*command, timeout=timeout)
    if result.returncode:
        raise ffmpeg.Failed(f"{' '.join(command[:6])}: {ffmpeg.errors(result.stderr)}")
    return result.stdout


def compose(*args, timeout=600):
    return must(*COMPOSE, *args, timeout=timeout)


def api(method, path, body=None, key=None, token=None, raw=None, ctype="application/json"):
    data = raw if raw is not None else json.dumps(body).encode() if body is not None else None
    request = urllib.request.Request(API + path, data=data, method=method)
    if data is not None:
        request.add_header("Content-Type", ctype)
    if token:
        request.add_header("Authorization", f"Bearer {token}")
    if key:
        request.add_header("x-api-key", key)
    try:
        with urllib.request.urlopen(request, timeout=300) as response:
            text = response.read()
    except urllib.error.HTTPError as error:
        raise ffmpeg.Failed(f"{method} {path}: {error.code} {error.read().decode(errors='replace')[:200]}") from None
    return json.loads(text) if text else None


def edit_compose(text):
    """What the docs say to do: uncomment the transcoding service's extends section."""
    edited, count = re.subn(
        r"^( *)# extends:.*\n\1#   file: (hwaccel\.transcoding\.yml)\n\1#   service: cpu\b.*$",
        r"\1extends:\n\1  file: \2\n\1  service: rkmpp", text, flags=re.M)
    if count != 1:
        raise ffmpeg.Failed("docker-compose.yml has changed: no commented extends section for transcoding")
    return edited


def override(text):
    """Beside an Immich that's already here: other container names and port, and no restarts.
    Machine learning isn't needed."""
    names = re.findall(r"^  ([\w-]+):\n    container_name:", text, re.M)
    lines = ["services:"]
    for name in names:
        lines += [f"  {name}:", f"    container_name: opi5-compat-{name}", '    restart: "no"']
        if name == SERVER:
            lines += ["    ports: !override", f'      - "127.0.0.1:{PORT}:2283"']
    return "\n".join(lines) + "\n"


def start(version):
    files = HERE / "immich"
    STACK.mkdir(parents=True)
    text = (files / "docker-compose.yml").read_text()
    (STACK / "docker-compose.yml").write_text(edit_compose(text))
    (STACK / "docker-compose.override.yml").write_text(override(text))
    shutil.copy(files / "hwaccel.transcoding.yml", STACK)
    env = (files / "example.env").read_text()
    for key, value in (("UPLOAD_LOCATION", STACK / "library"), ("DB_DATA_LOCATION", STACK / "postgres"),
                       ("IMMICH_VERSION", version), ("DB_PASSWORD", secrets.token_hex(16))):
        env = re.sub(rf"^{key}=.*$", f"{key}={value}", env, flags=re.M)
    (STACK / ".env").touch(mode=0o600)
    (STACK / ".env").write_text(env)
    compose("pull", "--quiet", SERVER, "redis", "database", timeout=3600)
    # The server exits if Postgres is still setting up its empty directory, and nothing restarts it here.
    for services in (("redis", "database"), (SERVER,)):
        compose("up", "-d", "--wait", "--wait-timeout", "600", *services, timeout=900)


def login():
    user = {"email": "compat@example.invalid", "password": secrets.token_urlsafe(24)}
    api("POST", "/auth/admin-sign-up", {**user, "name": "compat"})
    token = api("POST", "/auth/login", user)["accessToken"]
    return api("POST", "/api-keys", {"name": "compat", "permissions": ["all"]}, token=token)["secret"]


def configure(key):
    config = api("GET", "/system-config", key=key)
    # Every video, so that H.264 is transcoded too; machine learning isn't running.
    config["ffmpeg"].update(accel="rkmpp", transcode="all")
    config["machineLearning"]["enabled"] = False
    config = api("PUT", "/system-config", config, key=key)
    if config["ffmpeg"].get("accelDecode") is not True:
        raise ffmpeg.Failed("hardware decoding isn't Immich's default any more")


def upload(key, path):
    boundary, stamp = uuid.uuid4().hex, "2026-01-01T00:00:00.000Z"
    fields = {"fileCreatedAt": stamp, "fileModifiedAt": stamp, "filename": path.name}
    body = b"".join(f'--{boundary}\r\nContent-Disposition: form-data; name="{k}"\r\n\r\n{v}\r\n'.encode()
                    for k, v in fields.items())
    body += (f'--{boundary}\r\nContent-Disposition: form-data; name="assetData"; filename="{path.name}"\r\n'
             "Content-Type: application/octet-stream\r\n\r\n").encode() + path.read_bytes()
    body += f"\r\n--{boundary}--\r\n".encode()
    return api("POST", "/assets", key=key, raw=body, ctype=f"multipart/form-data; boundary={boundary}")["id"]


def parse_log(text):
    """How Immich transcoded each asset: in hardware, software-decode or software; done and
    failed say how it ended. It converts one video at a time, so a retry is the last one's."""
    how, current = {}, None
    for line in re.sub(r"\x1b\[[0-9;]*m", "", text).splitlines():
        if found := re.search(r"Transcoding video (\S+) with(out)? (.*)", line):
            current = found[1]
            how[current] = {"mode": "software" if found[2] else
                            "software-decode" if "software decoding" in found[3] else "hardware",
                            "done": False, "failed": False, "error": None}
        elif current and "Error occurred during transcoding" in line:
            how[current]["error"] = how[current]["error"] or line.split("transcoding: ", 1)[-1].strip()[:300]
        elif current and "Retrying with" in line:
            how[current]["mode"] = "software" if "acceleration disabled" in line else "software-decode"
        elif found := re.search(r"Successfully encoded (\S+)", line):
            how[found[1]]["done"] = True
        elif found := re.search(r'"id":"([^"]+)".*\(AssetEncodeVideo\): (.*)', line):
            entry = how.setdefault(found[1], {"mode": "software", "done": False, "error": None})
            entry.update(failed=True, error=entry["error"] or found[2][:300])
    return how


def logs():
    """The server's log, in order: Docker keeps stdout and stderr apart, and errors go to stderr."""
    result = sh(*COMPOSE, "logs", "--no-color", "--no-log-prefix", "--timestamps", SERVER)
    return "\n".join(sorted((result.stdout + result.stderr).splitlines(),
                            key=lambda line: line.split(" ", 1)[0].rstrip("Z").ljust(30, "0")))


def wait(assets):
    deadline = time.monotonic() + TIMEOUT
    while time.monotonic() < deadline:
        time.sleep(5)
        how = parse_log(logs())
        if all(a in how and (how[a]["done"] or how[a]["failed"]) for a in assets):
            break
    return parse_log(logs())


def check(asset, how, source, reference):
    """(works, detail) of one video: partial is decoded in software, encoded in hardware."""
    entry = how.get(asset)
    if not entry or not entry["done"]:
        raise ffmpeg.Failed(entry and entry["error"] or "not transcoded")
    output = next((STACK / "library/encoded-video").rglob(f"{asset}*.mp4"), None)
    if not output:
        raise ffmpeg.Failed("no encoded video")
    if entry["mode"] == "software":
        raise ffmpeg.Failed(f"encoded in software: {entry['error']}")
    quality = ffmpeg.compare(output, source, reference) if reference else None
    if not quality and ffmpeg.frames_in(output) != ffmpeg.source_frames(source):
        raise ffmpeg.Failed("frames are missing")
    if entry["mode"] != "hardware":
        return "partial", f"decoded in software: {entry['error']}"
    return "yes", quality or "every frame"


def allocator():
    """What Immich's MPP allocates from; anything but DRM corrupts the encoder's output."""
    out = sh(*COMPOSE, "exec", "-T", "-e", "mpp_rt_debug=1", "-e", "mpp_syslog_perror=1", SERVER, "sh", "-c",
             "/usr/lib/jellyfin-ffmpeg/ffmpeg -hide_banner -f lavfi -i testsrc2=s=640x360 -frames:v 5 "
             "-c:v h264_rkmpp -f null - 2>&1")
    found = re.search(r"use (\w+(?: \w+)?) allocator", out.stdout)
    if out.returncode or (found and found[1] != "drm"):
        raise ffmpeg.Failed(ffmpeg.errors(out.stdout))
    return f"{found[1]} allocator" if found else "encodes"


def clean():
    if STACK.is_dir():
        if (STACK / "docker-compose.yml").is_file():
            sh(*COMPOSE, "down", "--volumes", "--remove-orphans")
        shutil.rmtree(STACK)


def run(version):
    def entry(name, works, detail, why=None):
        return {"stack": "immich", "group": "Immich", "test": name, "works": works, "detail": detail,
                "expect": "partial" if why else "yes", "why": why}

    clean()
    try:
        start(version)
        try:
            yield entry("Encoder in the container", "yes", allocator())
        except ffmpeg.Failed as error:
            yield entry("Encoder in the container", "no", str(error))
        key = login()
        configure(key)
        assets = {name: upload(key, ffmpeg.MEDIA / name) for name, *_ in VIDEOS}
        how = wait(assets.values())
        for source, name, why, reference in VIDEOS:
            try:
                yield entry(name, *check(assets[source], how, source, reference), why)
            except ffmpeg.Failed as error:
                yield entry(name, "no", str(error), why)
    except (ffmpeg.Failed, OSError, subprocess.SubprocessError, KeyError) as error:
        print("\n".join(logs().splitlines()[-30:]) if STACK.is_dir() else "")
        yield entry("The test itself", "no", f"{type(error).__name__}: {error}")
    finally:
        if STACK.is_dir():
            (HERE / "immich.log").write_text(logs())
        clean()
