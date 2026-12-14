"""Synchronize shared C++ headers/sources into both Arduino sketch folders.

Arduino IDE only compiles source files located inside each sketch folder, so
each board keeps a copy. Edit files in shared/ only, then run this script.
Use --check to fail (exit 1) when a sketch copy differs from shared/.
"""
from __future__ import annotations

import argparse
import filecmp
import shutil
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SHARED_DIR = ROOT / "shared"

COMMON = [
    "AudioAnalysis.h",
    "AudioAnalysis.cpp",
    "ControlProtocol.h",
    "ControlProtocol.cpp",
    "LocalConfig.example.h",
    "NetworkValidation.h",
    "NodeProtocol.h",
    "NodeProtocol.cpp",
    "NodeUdp.h",
    "NodeUdp.cpp",
    "RuntimeResources.h",
    "RuntimeResources.cpp",
    "TunerWiFi.h",
    "TunerWiFi.cpp",
]

TARGETS = {
    ROOT / "controller_node": COMMON,
    ROOT / "led_node": COMMON,
}


def sync(check_only: bool = False) -> int:
    stale = []
    for target, files in TARGETS.items():
        target.mkdir(parents=True, exist_ok=True)
        for filename in files:
            src = SHARED_DIR / filename
            if not src.exists():
                raise FileNotFoundError(f"Missing shared file: {src}")
            dst = target / filename
            if dst.exists() and filecmp.cmp(src, dst, shallow=False):
                continue
            stale.append(dst.relative_to(ROOT).as_posix())
            if not check_only:
                shutil.copyfile(src, dst)
    if check_only:
        if stale:
            print("Out of date (run python tools/sync_shared.py):")
            for path in stale:
                print(f"  {path}")
            return 1
        print("Shared files are in sync.")
        return 0
    print(f"Synced shared files; updated {len(stale)} copies.")
    return 0


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--check", action="store_true")
    sys.exit(sync(parser.parse_args().check))
