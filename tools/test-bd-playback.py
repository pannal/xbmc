#!/usr/bin/env python3
"""Run the offline Blu-ray playback regression suite with the paired libbluray headers.

Device checks are listed in test-bd-playback.md. This runner never connects to a player.
"""
import argparse
from pathlib import Path
import subprocess
import sys
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--libbluray-include", type=Path, required=True)
    args = parser.parse_args()
    include = args.libbluray_include.resolve()
    if not (include / "libbluray/bluray.h").is_file():
        parser.error("Expected libbluray/bluray.h under --libbluray-include")

    tools = Path(__file__).resolve().parent
    with tempfile.TemporaryDirectory(prefix="bd-playback-") as work:
        suites = {
            "bd-menu-navigation": ["--libbluray-include", include],
            "bd-menu-player": [],
            "bd-menu-seam-consumer": [],
            "bd-chapter-clock": [],
            "bd-preroll": [],
            "bd-menu-still-eos": [],
            "disc-menu-overlay-edges": [],
            "render-frame-selection": [],
            "render-slot-publication": [],
            "media-window-selection": [],
            "bluray-close": ["--sanitizers", "--logs", Path(work) / "close"],
            "bluray-iso-cache": ["--logs", Path(work) / "cache"],
            "fel-playback": [],
        }
        for name, options in suites.items():
            print(f"Running {name}", flush=True)
            subprocess.run([sys.executable, "-B", tools / f"test-{name}.py", *options],
                           cwd=tools.parent, check=True)
    print(f"Passed {len(suites)} offline Blu-ray playback suites")


if __name__ == "__main__":
    main()
