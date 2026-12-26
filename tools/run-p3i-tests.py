#!/usr/bin/env python3
"""Run the fork's tools/test-*.py host regressions. See p3i-tests.md."""
import argparse
from collections import Counter
from concurrent.futures import ThreadPoolExecutor, as_completed
import json
import os
from pathlib import Path
import re
import signal
import subprocess
import sys
import tempfile
import time

TOOLS = Path(__file__).resolve().parent
OUTPUT = dict.fromkeys(
    """
    active-area-l5-override aml-texture-upload-priority texture-upload-cancellation
    aml-osd-lifetime aml-texture-upload-context gui-frame-clock gui-font-gles-matrix-stack
    gui-list-scroll-items gui-panel-scroll-rows subtitle-real-video
""".split(),
    "--output",
)
OUTPUT.update({"gui-upload-demand": "--out", "bluray-close": "--logs"})
REQUIRED = {
    "active-area-l5-override": ["--kernel-source"],
    "dv-bypass-stop": ["--kernel-source"],
    "hdr10-metadata-limits": ["--kernel-root"],
    "avi-seek-rejection": ["--ffmpeg-source"],
    "bd-menu-navigation": ["--libbluray-include"],
    "subtitle-placement-estimate": ["--ass-include", "--ass-library"],
    "subtitle-pixel-edges": ["--ass-include", "--ass-library"],
    "subtitle-real-video": ["--ffmpeg-include", "--ass-include", "--ass-library"],
}
MEDIA = {"subtitle-real-video", "hevc-live-borders"}
# Schedule the longest compiles first.
LONG = {
    "gui-upload-demand",
    "gui-background-defer",
    "image-download-lane",
    "detector-rpc",
    "aml-texture-upload-context",
    "texture-upload-cancellation",
    "gui-list-scroll-items",
    "gui-panel-scroll-rows",
    "hevc-live-borders",
}
MISSING = re.compile(
    r"^FATAL: ThreadSanitizer: unexpected memory mapping|"
    r"^AssertionError: FATAL: ThreadSanitizer: unexpected memory mapping|"
    r"^Missing (?:PM4K checkout:|JsonSchemaBuilder;|.+ headers; use --dependency-include)|"
    r"^Host libavutil (?:is )?required$|"
    r"^ModuleNotFoundError: |^Package .* was not found in the pkg-config search path|"
    r"cannot find -l\S+: No such file|error while loading shared libraries: |"
    r"fatal error: (?:libav\w+|libswresample|alsa|fmt|ass|libbluray|libcec|curl|rapidjson)/[^:]+: No such file|"
    r"^FileNotFoundError: .*: '(?:g\+\+|cc|c\+\+|pkg-config|ffmpeg|ffprobe|git)'$",
    re.MULTILINE,
)


def discover(directory):
    return {path.stem[5:]: path for path in sorted(directory.glob("test-*.py"))}


def preflight(name, args):
    if name in MEDIA and not args:
        return "SKIP", "optional media not configured"
    flags = {arg.partition("=")[0] for arg in args}
    missing = [key for key in REQUIRED.get(name, ()) if key not in flags]
    if missing:
        return "BLOCKED", "configure " + ", ".join(missing)


def classify(code, log):
    if code != 0:
        match = MISSING.search(log)
        if match and "WARNING: ThreadSanitizer" not in log:
            return "BLOCKED", log[match.start() :].splitlines()[0]
        return "FAIL", f"exit {code}"
    notes = [
        line
        for line in log.splitlines()
        if line.startswith(
            (
                "SKIP:",
                "TSan unavailable",
                "Native frames not supplied",
                "Native9 fixtures not supplied",
            )
        )
    ]
    return ("PARTIAL", " / ".join(notes)) if notes else ("PASS", "")


def execute(name, script, args, folder, timeout):
    folder.mkdir()
    log = folder / "test.log"
    if result := preflight(name, args):
        log.write_text(result[1] + "\n")
        return result
    command = [sys.executable, "-B", script, *args]
    if name in OUTPUT:
        command.extend([OUTPUT[name], folder / "output"])
    env = dict(os.environ, TMPDIR=str(folder), PYTHONOPTIMIZE="", PYTHONUNBUFFERED="1")
    with log.open("wb") as stream:
        with subprocess.Popen(
            command,
            cwd=script.parent.parent,
            env=env,
            stdout=stream,
            stderr=subprocess.STDOUT,
            start_new_session=True,
        ) as child:
            try:
                code = child.wait(timeout=timeout)
            except subprocess.TimeoutExpired:
                os.killpg(child.pid, signal.SIGKILL)
                return "FAIL", f"timeout after {timeout}s"
    status, reason = classify(code, log.read_text(errors="replace"))
    if name == "hevc-live-borders" and status == "PASS":
        flags = {arg.partition("=")[0] for arg in args}
        if "--hail-mary" not in flags:
            return "PARTIAL", "controls only, Hail Mary not supplied"
        if "--ffmpeg-build" not in flags:
            return "PARTIAL", "Hail Mary luma only, authored L5 not checked"
    return status, reason


def run_test(name, script, args, folder, timeout):
    start = time.monotonic()
    try:
        status, reason = execute(name, script, args, folder / name, timeout)
    except OSError as exc:
        status, reason = "FAIL", str(exc)
    return dict(
        status=status, reason=reason, seconds=round(time.monotonic() - start, 2)
    )


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--config",
        type=Path,
        help="JSON object mapping test names to additional arguments",
    )
    parser.add_argument("--only", nargs="+", help="test names without test- and .py")
    parser.add_argument("--jobs", type=int, default=min(4, os.cpu_count() or 1))
    parser.add_argument("--timeout", type=int, default=1200, help="seconds per test")
    parser.add_argument(
        "--output",
        type=Path,
        help="new results directory (default: unique temporary directory)",
    )
    parser.add_argument(
        "--strict", action="store_true", help="require PASS even for optional coverage"
    )
    args = parser.parse_args(argv)
    if min(args.jobs, args.timeout) < 1:
        parser.error("jobs and timeout must be positive")
    scripts = discover(TOOLS)
    try:
        config = json.loads(args.config.read_text()) if args.config else {}
    except (OSError, ValueError) as exc:
        parser.error(str(exc))
    if not isinstance(config, dict) or any(
        not isinstance(v, list) or not all(isinstance(a, str) for a in v)
        for v in config.values()
    ):
        parser.error("config must map test names to lists of strings")
    selected = set(args.only or scripts)
    unknown = (selected | config.keys()) - scripts.keys()
    if unknown or not selected:
        parser.error("check test selection: " + ", ".join(sorted(unknown)))
    if args.output:
        folder = args.output.resolve()
        folder.mkdir(parents=True)
    else:
        folder = Path(tempfile.mkdtemp(prefix="p3i-tests-")).resolve()
    print(folder, flush=True)
    results = {}
    with ThreadPoolExecutor(args.jobs) as pool:
        jobs = {
            pool.submit(
                run_test,
                name,
                scripts[name],
                config.get(name, []),
                folder,
                args.timeout,
            ): name
            for name in sorted(selected, key=lambda name: (name not in LONG, name))
        }
        for future in as_completed(jobs):
            name = jobs[future]
            row = results[name] = future.result()
            print(
                f"{len(results)}/{len(selected)} {row['status']} {name} ({row['seconds']}s) {row['reason']}",
                flush=True,
            )
    (folder / "summary.json").write_text(
        json.dumps(results, indent=2, sort_keys=True) + "\n"
    )
    counts = Counter(row["status"] for row in results.values())
    print(" ".join(f"{key}={counts[key]}" for key in sorted(counts)))
    return int(
        any(
            key != "PASS" and (args.strict or key in ("FAIL", "BLOCKED"))
            for key in counts
        )
    )


if __name__ == "__main__":
    sys.exit(main())
