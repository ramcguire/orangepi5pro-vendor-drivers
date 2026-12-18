#!/usr/bin/env python3
"""Test FFmpeg's builds and Immich on the installed drivers, as root on the board (mise run
compat sends it there with what build.sh made), and Immich's GPU tone mapping if the optional
package is installed. Immich needs Docker, which is stopped again if it was stopped. Writes results.json for table.py, which judges the results: this exits nonzero only if
it couldn't run."""

import datetime
import json
import os
import platform
import re
import subprocess
import sys
from pathlib import Path

import ffmpeg
import immich

HERE = Path(__file__).resolve().parent
PACKAGE = "orangepi5pro-vendor-drivers"


def output(*command):
    try:
        return subprocess.run(command, capture_output=True, text=True, errors="replace").stdout.strip()
    except OSError:
        return ""


def main():
    if os.geteuid():
        sys.exit("run it as root")
    boot = subprocess.run([f"/usr/lib/{PACKAGE}/check", "boot"], capture_output=True, text=True)
    if boot.returncode:
        sys.exit(f"the drivers aren't ready:\n{boot.stdout}{boot.stderr}")
    # AV1 is opt-in; the table is of it turned on.
    if output("cat", "/sys/module/rk_vcodec/parameters/av1") != "Y":
        sys.exit("AV1 is off, the default. Turn it on until the next boot:\n"
                 "  echo 'options rk_vcodec av1=1' > /run/modprobe.d/opi5-av1.conf\n"
                 f"  /usr/lib/{PACKAGE}/check reload")

    try:
        stop_docker = immich.docker()
    except ffmpeg.Failed as error:
        sys.exit(str(error))

    versions = dict(re.findall(r"^(\w+)=(.*)$", (HERE / "versions").read_text(), re.M))
    began = datetime.datetime.now()
    report = {
        "date": began.date().isoformat(),
        "kernel": platform.release(),
        "package": output("dpkg-query", "-W", "-f", "${Version}", PACKAGE),
        "versions": versions,
        "results": [],
    }

    def record(results):
        for result in results:
            good = result["works"] == result["expect"]
            print(f"{'PASS' if good else 'FAIL'} {result['stack']}: {result['group']}: {result['test']}: "
                  f"{result['works']}, {result['detail']}", flush=True)
            report["results"].append(result)

    try:
        record(ffmpeg.run(versions))
        record(immich.run(versions["IMMICH"]))
    finally:
        if stop_docker:
            subprocess.run(["systemctl", "stop", "docker.socket", "docker.service"])

    log = output("journalctl", "-k", "--since", began.strftime("%F %T"), "--no-pager", "-o", "cat")
    report["kernel_errors"] = [line for line in log.splitlines()
                               if re.search(r"BUG|WARNING:|Oops|Call trace|refcount_t|Unable to handle", line)]
    for line in report["kernel_errors"]:
        print(f"FAIL kernel log: {line}")
    (HERE / "results.json").write_text(json.dumps(report, indent=1) + "\n")
    os.sync()


if __name__ == "__main__":
    main()
