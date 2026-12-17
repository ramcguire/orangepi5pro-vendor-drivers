#!/usr/bin/env python3
"""Immich's realtime HLS playback (ffmpeg.realtime, alpha, off by default), as root on the board
(mise run hls sends it there). It runs one FFmpeg per viewer, SIGKILLs it on seeks and variant
switches, and SIGSTOPs it once it's 30 segments ahead: jobs end midway, as in no other test.

  hls.py start   check the board, start `run` as the soak's unit, which outlives SSH, and return
  hls.py run     start Immich, then: every source at every variant, its segments decoded again;
                 several viewers at once; seeks and switches; a paused viewer beside a playing
                 one; then nothing left running or leaked, a clean kernel log, and playback again
  hls.py report  the PASS/WARN/FAIL lines; exits nonzero on a FAIL

Everything it writes is in /var/lib/opi5-soak/hls.
"""

import random
import re
import shutil
import subprocess
import sys
import threading
import time
import urllib.error
import urllib.request
from pathlib import Path

import soak
from soak import Failed, must, record, sh

OUT = soak.STATE / "hls"
SEGMENT = 2  # seconds
PLAYED = 20  # segments: under the 30 ahead at which Immich pauses FFmpeg
CLIP = 120  # seconds, so FFmpeg can get far enough ahead to be paused
# Uploaded: name -> (the soak's clip it repeats, variants expected to fail, and why).
TEN_BIT = "10-bit, not scaled: the encoder takes 8-bit"
SOURCES = {
    "h264.mp4": (10, (), ""),
    "hevc.mp4": (10, (), ""),
    "hevc-10.mp4": (10, ("1080",), TEN_BIT),
    "hevc-4k.mp4": (10, (), ""),
    "hdr10-4k.mp4": (4, (), ""),
    "av1.mp4": (10, (), ""),
    "vp9.webm": (10, (), ""),
    "mpeg4.mov": (10, ("480", "720", "1080"), "no MPEG-4 decoder here, and no software retry"),
}
VIEWERS = (1, 2, 4, 6)
SEEKERS, SEEK_SECONDS = 4, 300
random.seed(1)


class Viewer:
    def __init__(self, immich, asset):
        self.immich, self.base = immich, f"/assets/{asset}/video/stream"
        self.session, self.variants, self.fps = None, {}, 0

    def get(self, path, timeout=30, **headers):
        request = urllib.request.Request(f"{soak.API}{self.base}/{path}",
                                         headers={"x-api-key": self.immich.key, **headers})
        try:
            with urllib.request.urlopen(request, timeout=timeout) as response:
                return response.status, response.read()
        except urllib.error.HTTPError as error:
            return error.code, error.read()[:300]
        except OSError as error:
            return 0, str(error).encode()

    def must(self, path, **options):
        status, body = self.get(path, **options)
        if status != 200:
            raise Failed(f"{path.split('/', 1)[-1]}: HTTP {status}: {body.decode(errors='replace')[:160]}")
        return body

    def open(self):
        """A session, and its variants: "1080 h264" -> Immich's index."""
        text = self.must("main.m3u8").decode()
        for width, height, codec, session, index in re.findall(
                r'RESOLUTION=(\d+)x(\d+),CODECS="(\w+)[^\n]*\n([0-9a-f-]{36})/(\d+)/playlist', text):
            self.session = session
            name = "h264" if codec.startswith("avc") else "hevc" if codec.startswith("hvc") else codec
            self.variants[f"{min(int(width), int(height))} {name}"] = int(index)
        # Immich's own figure: 30.3 for 30 fps in WebM, whose timestamps are in milliseconds.
        self.fps = float((re.search(r"FRAME-RATE=([\d.]+)", text) or [0, 0])[1])
        if not self.variants:
            raise Failed(f"no variants in the main playlist: {text[:200]}")
        return self

    def playlist(self, variant):
        return self.must(f"{self.session}/{self.variants[variant]}/playlist.m3u8").decode()

    def init(self, variant, segment):
        return self.must(f"{self.session}/{self.variants[variant]}/init.mp4", **{"x-immich-hls-msn": str(segment)})

    def segment(self, variant, number, **options):
        return self.must(f"{self.session}/{self.variants[variant]}/seg_{number}.m4s", **options)

    def play(self, variant, first=0, count=PLAYED):
        """As fast as it comes: (seconds to the first segment, times real time after it, the bytes)."""
        began = time.monotonic()
        self.playlist(variant)
        parts, times = [self.init(variant, first)], []
        for number in range(first, first + count):
            parts.append(self.segment(variant, number))
            times.append(time.monotonic())
        speed = (count - 1) * SEGMENT / max(times[-1] - times[0], 0.001) if count > 1 else 0
        return times[0] - began, speed, b"".join(parts)

    def close(self):
        if self.session:
            self.immich.call("DELETE", f"{self.base}/{self.session}")
            self.session = None


def ffmpegs():
    """Immich's live FFmpegs: {pid: state}, T when paused."""
    found = {}
    for pid in sh("pgrep", "-f", r"seg_%d\.m4s").stdout.split():
        state = re.search(r"^State:\s+(\S)", soak.read(f"/proc/{pid}/status"), re.M)
        if state and state[1] != "Z":
            found[pid] = state[1]
    return found


def wait_for(condition, timeout):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        if condition():
            return True
        time.sleep(0.5)
    return False


def frames(data):
    """Frames in the played segments, decoded in software, and FFmpeg's errors."""
    (soak.INPUT / "played.mp4").write_bytes(data)
    result = sh("docker", "exec", soak.SERVER, soak.FFMPEG, "-hide_banner", "-nostdin", "-loglevel", "error", "-stats",
                "-i", "/soak-input/played.mp4", "-map", "0:v", "-fps_mode", "passthrough", "-f", "null", "-")
    count = re.findall(r"frame=\s*(\d+)", result.stderr)
    errors = [line for line in re.split(r"[\r\n]+", result.stderr) if line.strip() and "frame=" not in line]
    return int(count[-1]) if count else 0, errors


def commands(log):
    return [line for line in log.splitlines() if "Starting HLS transcode" in line]


# --- The tests -------------------------------------------------------------------------

def sources(immich, ids):
    """Every source at every variant, alone."""
    table = []
    for name, (_, expected, why) in SOURCES.items():
        names = []
        try:
            viewer = Viewer(immich, ids[name]).open()
            names = list(viewer.variants)
            viewer.close()
        except Failed as error:
            record("FAIL", f"{name}: {error}")
        for variant in names:
            viewer, want_failure = Viewer(immich, ids[name]), variant.split()[0] in expected
            row = {"source": name, "variant": variant}
            try:
                first, speed, data = viewer.open().play(variant)
                seconds = sum(map(float, re.findall(r"#EXTINF:([\d.]+)", viewer.playlist(variant))[:PLAYED]))
                count, errors = frames(data)
                row.update(first=round(first, 2), speed=round(speed, 2), frames=count)
                wanted = seconds * viewer.fps
                problems = ([f"{count} frames, not {wanted:.0f}"] if abs(count - wanted) > 1 else []) + errors[:1]
                text = f"{name} at {variant}: {speed:.1f}x real time, first segment in {first:.1f} s"
                if problems:
                    record("FAIL", f"{text}; {'; '.join(problems)}")
                elif want_failure:
                    record("WARN", f"{text}; expected to fail ({why})")
                else:
                    record("PASS" if speed > 1 else "WARN", text)
            except Failed as error:
                row["error"] = str(error)
                record("WARN" if want_failure else "FAIL",
                       f"{name} at {variant}: {error}" + (f" (expected: {why})" if want_failure else ""))
            finally:
                viewer.close()
            table.append(row)
    return table


def hardware(log):
    """Whether each FFmpeg Immich started decodes and encodes through RKMPP."""
    lines = commands(log)
    encoded = sum(1 for line in lines if re.search(r"-c:v (h264|hevc)_rkmpp", line))
    decoded = sum(1 for line in lines if "-hwaccel rkmpp" in line)
    record("PASS" if lines and encoded == decoded == len(lines) else "FAIL",
           f"RKMPP: {encoded} of {len(lines)} FFmpegs encode with it, {decoded} decode with it")


def together(immich, ids):
    """Viewers at once, each playing as fast as it can: the slowest must keep up with real time."""
    table = []
    for name in ("hevc.mp4", "hevc-4k.mp4"):
        for count in VIEWERS:
            speeds, errors = [], []

            def watch():
                viewer = Viewer(immich, ids[name])
                try:
                    speeds.append(viewer.open().play("1080 h264")[1])
                except Failed as error:
                    errors.append(str(error))
                finally:
                    viewer.close()

            threads = [threading.Thread(target=watch) for _ in range(count)]
            for thread in threads:
                thread.start()
            for thread in threads:
                thread.join()
            slowest = min(speeds, default=0)
            table.append({"source": name, "viewers": count, "slowest": round(slowest, 2), "errors": errors})
            record("FAIL" if errors else "PASS" if slowest > 1 else "WARN",
                   f"{count} viewers of {name} at 1080 h264: slowest {slowest:.1f}x real time"
                   + (f"; {len(errors)} failed, first: {errors[0]}" if errors else ""))
    return table


def seeks(immich, ids, done):
    """Viewers seeking and switching variants at random, often before the last request is answered.
    An abandoned request may fail; after it, the same session must still play."""
    end, lock, totals, errors = time.monotonic() + SEEK_SECONDS, threading.Lock(), {"moves": 0, "checks": 0}, []
    names = ["h264.mp4", "hevc.mp4", "hevc-4k.mp4", "av1.mp4", "vp9.webm"]

    def seek(seeker):
        rng = random.Random(seeker)
        while time.monotonic() < end and not done.is_set():
            name = rng.choice(names)
            viewer = Viewer(immich, ids[name])
            try:
                viewer.open()
                for move in range(20):
                    variant, number = rng.choice(list(viewer.variants)), rng.randrange(CLIP // SEGMENT - 2)
                    if move % 5 < 4:
                        viewer.get(f"{viewer.session}/{viewer.variants[variant]}/seg_{number}.m4s",
                                   timeout=rng.uniform(0.05, 1.5))
                    else:
                        viewer.segment(variant, number)
                        with lock:
                            totals["checks"] += 1
                    with lock:
                        totals["moves"] += 1
            except Failed as error:
                with lock:
                    errors.append(f"{name}: {error}")
            finally:
                viewer.close()

    threads = [threading.Thread(target=seek, args=(n,)) for n in range(SEEKERS)]
    for thread in threads:
        thread.start()
    for thread in threads:
        thread.join()
    record("FAIL" if errors or not totals["checks"] else "PASS",
           f"{SEEKERS} viewers seeking for {SEEK_SECONDS} s: {totals['moves']} seeks and switches, "
           f"{totals['checks']} waited for, {len(errors)} failed" + (f", first: {errors[0]}" if errors else ""))
    return {**totals, "errors": errors}


def paused(immich, ids):
    """Immich stops an FFmpeg far enough ahead. Another viewer must still play, the stopped one
    must resume, and killing it while stopped must free the hardware."""
    viewer = Viewer(immich, ids["h264.mp4"])
    try:
        viewer.open().play("720 h264", count=2)
        if not wait_for(lambda: "T" in ffmpegs().values(), 60):
            record("FAIL", "pause: Immich didn't stop an FFmpeg 30 segments ahead in 60 s")
            return
        other = Viewer(immich, ids["hevc.mp4"])
        try:
            speed = other.open().play("1080 h264")[1]
            record("PASS" if speed > 1 else "WARN", f"beside a paused FFmpeg: {speed:.1f}x real time")
        finally:
            other.close()
        for number in range(2, 45):
            viewer.segment("720 h264", number)
        record("PASS", "the paused FFmpeg resumed and went on past the segments it had made")
        viewer.close()
        viewer.open().play("720 h264", count=2)
        stopped = wait_for(lambda: "T" in ffmpegs().values(), 60)
        viewer.close()
        gone = wait_for(lambda: not ffmpegs(), 30)
        record("PASS" if stopped and gone else "FAIL", "a paused FFmpeg killed: " + ("gone" if gone else "still there"))
    except Failed as error:
        record("FAIL", f"pause: {error}")
    finally:
        viewer.close()


def settled(immich, ids, before, layout):
    """Nothing left running or leaked, and the hardware still works."""
    left = {} if wait_for(lambda: not ffmpegs(), 60) else ffmpegs()
    record("FAIL" if left else "PASS", f"FFmpegs left after the last viewer: {len(left)}")
    time.sleep(10)
    after = soak.sample(layout)
    if before["dmabuf_count"] is not None and after["dmabuf_count"] is not None:
        grown = after["dmabuf_count"] - before["dmabuf_count"]
        record("FAIL" if grown > 0 else "PASS", f"dma-bufs before and after: {grown:+d}")
    slab = ((after["sunreclaim_kb"] or 0) - (before["sunreclaim_kb"] or 0)) / 1024
    record("WARN" if slab > soak.SLAB_GROWTH_MB else "PASS", f"unreclaimable slab before and after: {slab:+.0f} MB")
    viewer = Viewer(immich, ids["hevc.mp4"])
    try:
        record("PASS", f"playback after it all: {viewer.open().play('1080 h264')[1]:.1f}x real time")
    except Failed as error:
        record("FAIL", f"playback after it all: {error}")
    finally:
        viewer.close()


# --- Phases ----------------------------------------------------------------------------

def make_media():
    """The soak's clips, each repeated to CLIP seconds."""
    ffmpeg = ["docker", "exec", soak.SERVER, soak.FFMPEG, "-hide_banner", "-loglevel", "error", "-y"]
    for name, (seconds, _, _) in SOURCES.items():
        must(*ffmpeg, *soak.VIDEOS[name][0], f"/soak-input/part-{name}", timeout=1800)
        must(*ffmpeg, "-stream_loop", CLIP // seconds - 1, "-i", f"/soak-input/part-{name}", "-map", "0", "-c", "copy",
             *(["-tag:v", "hvc1"] if "h" == name[0] and name != "h264.mp4" else []), f"/soak-input/{name}")
        (soak.INPUT / f"part-{name}").unlink()


def configure(immich):
    """RKMPP and realtime HLS on; the background transcodes and the ML off, to have the board alone."""
    config = immich.must("GET", "/system-config")
    config["ffmpeg"].update(accel="rkmpp", transcode="disabled")
    config["ffmpeg"]["realtime"]["enabled"] = True
    config["machineLearning"]["enabled"] = False
    config = immich.must("PUT", "/system-config", config)
    record("PASS", f"realtime HLS on: {', '.join(config['ffmpeg']['realtime']['videoCodecs'])} at "
           + ", ".join(map(str, config["ffmpeg"]["realtime"]["resolutions"])))


def run():
    began, done = time.time(), threading.Event()
    kernel, layout, immich, data = soak.KernelLog(began), soak.thermal_layout(), soak.Immich(), {}
    started_docker = sh("docker", "ps").returncode != 0

    def watch():
        while not done.wait(15):
            if kernel.scan():
                done.set()

    thread = threading.Thread(target=watch, daemon=True)
    thread.start()
    try:
        if started_docker:
            must("systemctl", "start", "docker")
        if soak.STACK.exists():
            sh(*soak.COMPOSE, "down", "--volumes", "--remove-orphans", cwd=soak.STACK)
            shutil.rmtree(soak.STACK)
        shutil.rmtree(soak.INPUT, ignore_errors=True)
        soak.INPUT.mkdir(parents=True)
        soak.start_stack(soak.gpu_state() is True, True)
        make_media()
        soak.login(immich)
        configure(immich)
        ids = {name: soak.upload(immich, soak.INPUT / name)["id"] for name in SOURCES}
        if not soak.wait_drained(immich, soak.QUEUES, 1800, done)[0]:
            raise Failed("the upload didn't drain")
        before = soak.sample(layout)
        for step, test in (("sources", lambda: sources(immich, ids)),
                           ("together", lambda: together(immich, ids)),
                           ("seeks", lambda: seeks(immich, ids, done)),
                           ("paused", lambda: paused(immich, ids)),
                           ("settled", lambda: settled(immich, ids, before, layout))):
            if done.is_set():
                break
            print(f"--- {step}", flush=True)
            data[step] = test()
            soak.write_json(OUT / "report.json", {"state": "running", "results": soak.results, **data})
        log = soak.ANSI.sub("", soak.server_log())
        hardware(log)
        exits = re.findall(r"FFmpeg exited with code (\S+) for variant (\d+)", log)
        record("PASS", f"Immich started {len(commands(log))} FFmpegs, killed {log.count('Stopped transcoding')}, "
               f"paused {log.count('Paused transcoding')}; {len(exits)} exited with an error")
    except (Failed, OSError, subprocess.SubprocessError, KeyError, TypeError) as error:
        record("FAIL", f"the test itself: {type(error).__name__}: {error}")
    finally:
        done.set()
        thread.join(timeout=60)
        kernel.scan()
        record("FAIL" if kernel.fatal or kernel.errors else "PASS",
               f"kernel: {len(kernel.fatal)} oops, lockup or panic lines, {len(kernel.errors)} warnings or driver errors"
               + "".join(f", first: {line[:200]}" for line in (kernel.fatal + kernel.errors)[:1]))
        (OUT / "kernel.log").write_text("\n".join(kernel.fatal + kernel.errors) + "\n")
        if soak.STACK.exists():
            (OUT / "immich.log").write_text(soak.server_log())
            sh(*soak.COMPOSE, "down", "--volumes", "--remove-orphans", cwd=soak.STACK, timeout=900)
            shutil.rmtree(soak.STACK, ignore_errors=True)
        shutil.rmtree(soak.INPUT, ignore_errors=True)
        if started_docker:
            sh("systemctl", "stop", "docker.socket", "docker.service")
        soak.write_json(OUT / "report.json", {"state": "over", "results": soak.results, **data})
        print("over", flush=True)


def start():
    if problems := soak.preflight():
        sys.exit("\n".join(problems))
    shutil.rmtree(OUT, ignore_errors=True)
    OUT.mkdir(parents=True)
    log = OUT / "run.log"
    # The soak's unit: they share the stack, so only one may run.
    must("systemd-run", f"--unit={soak.UNIT}", "--collect", "--quiet", f"--property=StandardOutput=append:{log}",
         f"--property=StandardError=append:{log}", "systemd-inhibit", "--what=sleep:idle", "--who=opi5-hls",
         "--why=the playback test", sys.executable, Path(__file__).resolve(), "run")
    print(f"the playback test is running. Its log: {log}")


def report():
    saved = soak.read_json(OUT / "report.json")
    for status, text in saved.get("results", []):
        print(status, text)
    print(saved.get("state", "never run"))
    return 1 if saved.get("state") != "over" or any(s == "FAIL" for s, _ in saved["results"]) else 0


if __name__ == "__main__":
    phase = {"start": start, "run": run, "report": report}.get(sys.argv[1] if len(sys.argv) == 2 else "")
    if not phase:
        sys.exit(__doc__)
    sys.exit(phase() or 0)
