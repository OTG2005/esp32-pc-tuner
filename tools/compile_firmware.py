"""Compile both ESP32 sketches locally. Never uploads, commits, or pushes."""
from __future__ import annotations

import argparse
import hashlib
import os
import re
import shutil
import subprocess
import sys
from pathlib import Path
from build_web import build
from sync_shared import sync

ROOT = Path(__file__).resolve().parents[1]
# Core 2.0.10 (esp32:esp32) is the tested core. Both boards use Huge APP.
FQBN = "esp32:esp32:esp32:PartitionScheme=huge_app,FlashSize=4M,CPUFreq=240,PSRAM=disabled"
SKETCHES = ("controller_node", "led_node")


def find_cli(explicit: str | None) -> str:
    if explicit:
        if not Path(explicit).is_file():
            raise FileNotFoundError("The supplied Arduino CLI path does not exist.")
        return explicit
    installed = shutil.which("arduino-cli")
    if installed:
        return installed
    for base in (Path(os.environ.get("ProgramFiles", r"C:\Program Files")),
                 Path(os.environ.get("LOCALAPPDATA", "")) / "Programs"):
        candidate = base / "Arduino IDE" / "resources" / "app" / "lib" / \
            "backend" / "resources" / "arduino-cli.exe"
        if candidate.is_file():
            return str(candidate)
    raise FileNotFoundError("Install Arduino IDE/CLI, or pass --cli with the executable path.")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cli")
    parser.add_argument("--build-path", type=Path)
    parser.add_argument("--sketch", choices=SKETCHES, action="append",
                        help="Compile only this sketch (repeatable)")
    args = parser.parse_args()
    if not (ROOT / "controller_node" / "LocalConfig.h").is_file():
        print("Note: controller_node/LocalConfig.h not found; using the example "
              "(no bootstrap Wi-Fi). Use the setup hotspot after flashing.")
    if sync(check_only=True):
        raise RuntimeError("shared/ and the sketch copies differ; run python tools/sync_shared.py")
    build()
    cli = find_cli(args.cli)
    local = ROOT / ".local"
    local.mkdir(exist_ok=True)
    suffix = hashlib.sha256(str(ROOT).encode()).hexdigest()[:8]
    for sketch in args.sketch or SKETCHES:
        # ESP32 core 2.0.10 has unquoted Windows file_opts hooks. Use a space-free
        # build path without modifying the user's installed board package.
        approved_temp = Path.home() / "AppData" / "Local" / "Temp" / "opencode"
        build_path = (args.build_path / sketch if args.build_path else
                      approved_temp / f"pc-tuner-{sketch}-{suffix}" if os.name == "nt"
                      else local / "arduino" / sketch)
        if os.name == "nt" and " " in str(build_path):
            raise ValueError("ESP32 core 2.0.10 requires a space-free Windows build path.")
        build_path.mkdir(parents=True, exist_ok=True)
        log_path = local / f"firmware-build-{sketch}.log"
        command = [cli, "compile", "--fqbn", FQBN, "--build-path", str(build_path),
                   "--warnings", "all", str(ROOT / sketch)]
        print(f"Compiling {sketch} for ESP32 Dev Module / Huge APP. Nothing is flashed.",
              flush=True)
        with log_path.open("w", encoding="utf-8") as log:
            result = subprocess.run(command, stdout=log, stderr=subprocess.STDOUT)
        output = re.sub(r"\x1b\[[0-9;]*m", "",
                        log_path.read_text(encoding="utf-8", errors="replace"))
        if result.returncode:
            print(output[-12000:])
            print(f"Build failed; full local log: {log_path}")
            return result.returncode
        warnings = [line for line in output.splitlines()
                    if f"{sketch}" in line and "warning:" in line]
        for line in warnings:
            print(line)
        for line in output.splitlines():
            if line.startswith(("Sketch uses ", "Global variables use ")):
                print(f"  {line}")
        artifacts = local / "firmware" / sketch
        artifacts.mkdir(parents=True, exist_ok=True)
        for pattern in ("*.bin", "*.elf", "*.map"):
            for path in build_path.glob(pattern):
                shutil.copy2(path, artifacts / path.name)
        print(f"PASS: {sketch} compiled. Private build output: {artifacts}")
    print("Firmware may contain bootstrap Wi-Fi secrets; do not share or commit build artifacts.")
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (OSError, RuntimeError, ValueError) as error:
        print(f"Build error: {error}", file=sys.stderr)
        sys.exit(1)
