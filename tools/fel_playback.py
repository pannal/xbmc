#!/usr/bin/env python3
"""Verify the AM6B+ 60 Hz FEL suite, or collect a run on an idle box.

Use "verify run.jsonl kodi.log" on the host. For "collect manifest.json",
supply local MKV paths keyed by M/Q/G (three P7 FEL), S (MEL with HDR10+),
H (cropped HDR10), V (1080p VC-1), B (P5). Use the same editions for each
comparison. Keep the manifest, log and output private. Only aliases are played.

Version 2 records amvideo display and drop counters. On opens and switches
the first second after signal lock belongs to startup. The steady window
begins at the next poll and retains its full duration. Seeks reuse the
provider, so only counter differences are meaningful there.
"""
import argparse
import json
from pathlib import Path
import re

GROUPS = [
    [("M0", [])],
    [("M1", [])],
    [("M2", [300, 1740, 75, 3600, 300])],
    [("Q3", [300])],
    [("G4", [300])],
    [
        (k + str(i) + "d", [300] if i == 8 else [90] if i == 12 else [])
        for i, k in enumerate("MQGMSMHMVMBM", 1)
    ],
    [("Mrepeat", [])],
    [("Mrepeat", [450])],
    [("Mfresh", [450])],
]
DURATION = {"open": 4.5, "switch": 3.7, "seek": 3.3}
CAPTURE_VERSION = 2
STARTUP_SECONDS = 1.0
# GUI mode changes cost 4-6 frames on the AM6B+. Flag a burst over 1/3 s
# at 24000/1001, even if it ended before the first RPC poll.
MAX_STARTUP_DROPS = 8
FEL_FPS = 24000 / 1001


def require(condition, reason):
    if not condition:
        raise ValueError(reason)


def expected(names):
    val = {
        "V": ["vc1", "", "", ""],
        "B": ["hevc", "dolbyvision", "", "5.0"],
        "H": ["hevc", "hdr10", "", ""],
        "S": ["hevc", "dolbyvision", "hdr10plus", "7.6 MEL"],
    }
    return {k: [val.get(k[0], ["hevc", "dolbyvision", "", "7.6 FEL"])] for k in names}


def ready(name, h):
    route = h["route"]
    k = name[0]
    return (
        len(route) == 5
        and route[1] == h["epoch"] > 0
        and route[2] > 0
        and route[3] == 1
        and route[4] == route[2]
        and h["enabled"] == 1
        and h["off"] == 0
        and h["hold"] == 0
        and h["hpd"] == 1
        and h["pts"] >= 0
        and h["frames"] >= 0
        and h["mode"] == ("1080p24hz" if k == "V" else "2160p24hz")
        and h["frac"] == 1
        and (h["w"], h["h"])
        == {"V": (1920, 1080), "H": (3840, 1600)}.get(k, (3840, 2160))
        and h["hdr"]
        == {"V": "SDR", "H": "HDR10-GAMMA_ST2084"}.get(k, "DolbyVision-Std")
    )


def steady_start(samples, kind):
    if kind == "seek":
        return samples[0]
    return next(
        (s for s in samples if s["elapsed"] - samples[0]["elapsed"] >= STARTUP_SECONDS),
        None,
    )


def check_window(row, legacy=False):
    name, kind = row["name"], row["kind"]
    first, last = row["first"], row["last"]
    samples = row.get("samples", [first, last])
    require(samples[0] == first and samples[-1] == last, name + " sample endpoints")
    # Legacy captures counted a single HDMI startup reset as a stall.
    require(
        row["stalls"] == 0
        or (legacy and "samples" not in row and kind == "open" and row["stalls"] == 1),
        name + " interrupted",
    )
    for s in samples:
        require(s["audio"] and s["s"] == 1 and ready(name, s["hw"]), name + " output")
        require(s["hw"]["epoch"] == first["hw"]["epoch"], name + " epoch changed")
        if kind == "seek":
            offset = s["elapsed"] - row["arrival"]
            require(
                0 <= offset and abs(s["t"] - row["target"] - offset) < 4,
                name + " seek position",
            )
    if "samples" in row:
        for a, b in zip(samples, samples[1:]):
            require(
                0 < b["elapsed"] - a["elapsed"] < 1.5, name + " missing observations"
            )
            require(
                b["hw"]["frames"] > a["hw"]["frames"]
                and b["hw"]["pts"] != a["hw"]["pts"],
                name + " frozen",
            )
    if not legacy:
        require("samples" in row, name + " missing samples")
        for s in samples:
            h = s["hw"]
            require(
                h.get("display", -1) > 0 and h.get("drops", -1) >= 0,
                name + " missing display counters",
            )
        for a, b in zip(samples, samples[1:]):
            require(
                b["hw"]["display"] > a["hw"]["display"]
                and b["hw"]["drops"] >= a["hw"]["drops"],
                name + " display stalled or counters reset",
            )
        first = steady_start(samples, kind)
        require(first is not None, name + " missing steady samples")
    dt = last["elapsed"] - first["elapsed"]
    pts = (last["hw"]["pts"] - first["hw"]["pts"]) % 2**32 / 90000
    frames = last["hw"]["frames"] - first["hw"]["frames"]
    require(
        dt >= DURATION[kind]
        and 0.75 * dt < pts < 1.25 * dt
        and 0.75 * dt < last["t"] - first["t"] < 1.25 * dt,
        name + " clock",
    )
    require(20 <= frames / pts <= 27, name + " frame/PTS cadence")
    if legacy:
        return
    # fps_info counts consumption. The sink's per-provider counters also
    # capture skipped frames before the first poll. Seeks reuse the provider.
    fps = (last["hw"]["display"] - first["hw"]["display"]) / dt
    drops = last["hw"]["drops"] - first["hw"]["drops"]
    startup = first["hw"]["drops"] if kind != "seek" else None
    detail = f"startup drops={startup}, steady fps={fps:.2f}, steady drops={drops}"
    require(20 <= fps <= 27, name + " steady cadence: " + detail)
    require(
        startup is None or startup <= MAX_STARTUP_DROPS,
        name + " startup frame loss: " + detail,
    )
    gap = None
    if startup is not None:
        # A decoder timestamp jump can bypass the sink's drop counter.
        initial = samples[0]["hw"]
        span = (first["hw"]["pts"] - initial["pts"]) % 2**32 / 90000
        gap = span - (first["hw"]["display"] - initial["display"]) / FEL_FPS
        require(
            abs(gap) * FEL_FPS <= MAX_STARTUP_DROPS + 0.5,
            f"{name} startup PTS gap {gap:.3f}s: {detail}",
        )
    return dict(
        startup_drops=startup,
        startup_pts_gap_s=round(gap, 3) if gap is not None else None,
        steady_fps=round(fps, 3),
        steady_drops=drops,
    )


def check_events(rows):
    events = iter(r for r in rows if r["event"] not in ("sample", "updated"))

    def take(event):
        row = next(events, None)
        if row and row["event"] == "failed":
            raise ValueError(row["reason"])
        require(row and row["event"] == event, "expected " + event)
        return row

    def gui():
        h = take("gui")["hw"]
        require(
            h["mode"] == "2160p60hz"
            and h["frac"] == 0
            and h["hdr"] == "SDR"
            and h["hpd"] == 1,
            "GUI output",
        )
        return h["epoch"]

    start = take("start")
    root = start["root"]
    version = start.get("version", 1)
    require(version in (1, CAPTURE_VERSION), "unknown capture version")
    seen = set()
    for group in GROUPS:
        epoch = gui()
        names = [n for n, _ in group]
        for i, (name, seeks) in enumerate(group):
            for target in [None] + seeks:
                kind = "seek" if target is not None else "switch" if i else "open"
                for event in ("request", "pass"):
                    row = take(event)
                    require(
                        (row["name"], row["kind"], row["target"])
                        == (name, kind, target),
                        name + " sequence",
                    )
                check_window(row, legacy=version == 1)
                current = row["first"]["hw"]["epoch"]
                require(kind == "seek" or current != epoch, name + " stale provider")
                epoch = current
        pre = take("prestop")
        require(
            pre["playing"]
            and pre["names"] == names
            and pre["rows"] == expected(seen.intersection(names)),
            names[0] + " early or missing cached metadata",
        )
        take("stopped")
        post = take("metadata")
        require(
            post["names"] == names and post["ok"] and post["rows"] == expected(names),
            names[0] + " metadata after stop",
        )
        seen.update(names)
    gui()
    final = take("allmetadata")
    require(
        final["ok"] and final["count"] == len(seen) and final["rows"] == expected(seen),
        "final metadata",
    )
    take("done")
    require(next(events, None) is None, "unexpected trailing events")
    return root


def check_log(lines, root, check_switches=True):
    starts = [
        i
        for i, line in enumerate(lines)
        if "VideoPlayer::OpenFile: " + root + "/" in line
    ]
    opens = [(name, i == 0) for group in GROUPS for i, (name, _) in enumerate(group)]
    require(len(starts) == len(opens), "missing or extra opens")
    main = re.search(r"T:(\d+)", lines[starts[0]])[1]
    seen = set()
    for idx, (name, idle) in enumerate(opens):
        part = lines[starts[idx] : (starts + [len(lines)])[idx + 1]]
        require(
            part[0].endswith("/" + name + "/" + name + ".mkv"), name + " file order"
        )
        phases = []
        key = None
        for line in part:
            if "CDVDVideoCodecFFmpeg::Open()" in line and re.search(
                r"T:" + main + r"\b", line
            ):
                raise ValueError(name + " GUI-thread software open")
            if "p3i-transition" in line:
                require(
                    "success=false" not in line and "stage=exception" not in line,
                    name + " failed transition",
                )
                if "codec_op=1 " in line:
                    fields = dict(re.findall(r"(\w+)=(\w+)", line))
                    current = (fields["session"], fields["request"])
                    if key is None:
                        key = current
                    require(
                        key == current and key not in seen, name + " mismatched open"
                    )
                    phases.append(fields["stage"])
                    if fields["stage"] == "completed":
                        require(fields.get("success") == "true", name + " failed open")
            if "Failed to open Amlogic Codec" in line:
                require(phases == ["requested"], name + " unexpected open error")
            elif "fatal <" in line or (
                "error <" in line and "JSONRPC Server: Send failed" not in line
            ):
                raise ValueError(name + " Kodi error")
        require(
            phases == ["requested", "executing", "completed"], name + " incomplete open"
        )
        seen.add(key)
        if idle:
            first = next((line for line in part if "event=waitsync" in line), "")
            pts = re.search(r"\bpts=(-?\d+)\b", first)
            require(pts and 0 <= int(pts[1]) < 41708, name + " first picture")
        elif check_switches:
            # A later seek can produce a valid waitsync after a broken switch.
            sync = [
                (i, line)
                for i, line in enumerate(part)
                if "p3i-video-sync" in line
                and ("event=waitsync " in line or "event=resync " in line)
            ]
            opened = next(
                i
                for i, line in enumerate(part)
                if "p3i-transition" in line
                and "codec_op=1 " in line
                and "stage=completed" in line
            )
            require(
                len(sync) >= 2
                and opened < sync[0][0]
                and "event=waitsync " in sync[0][1]
                and "event=resync " in sync[1][1]
                and not any(
                    "event=flush-complete" in line for line in part[opened : sync[1][0]]
                ),
                name + " premature or missing switch sync",
            )


if __name__ == "__main__":
    commands = argparse.ArgumentParser()
    modes = commands.add_subparsers(dest="mode", required=True)
    verify = modes.add_parser("verify")
    verify.add_argument("events", type=Path)
    verify.add_argument("log", type=Path)
    modes.add_parser("collect").add_argument("manifest", type=Path)
    args = commands.parse_args()
    if args.mode == "collect":
        from fel_collect import run

        run(json.loads(args.manifest.read_text()))
    else:
        rows = [
            json.loads(l) for l in args.events.read_text().splitlines() if l.strip()
        ]
        root = check_events(rows)
        current = rows[0].get("version") == CAPTURE_VERSION
        check_log(args.log.read_text(errors="replace").splitlines(), root, current)
        if not current:
            print(
                "Legacy capture lacks separate startup loss and steady cadence checks"
            )
        print(
            "PASS 9 GUI starts, 11 switches, 11 seeks, 20 decoder opens and 19 metadata rows"
        )
