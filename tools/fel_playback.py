#!/usr/bin/env python3
"""Verify the AM6B+ 60 Hz FEL suite, or collect a run on an idle box.

Use "verify run.jsonl kodi.log" on the host. For "collect manifest.json",
supply local MKV paths keyed by M/Q/G (three P7 FEL), S (MEL with HDR10+),
H (cropped HDR10), V (1080p VC-1), B (P5). Use the same editions for each
comparison. Keep the manifest, log and output private. Only aliases are played.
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


def check_window(row):
    name, kind = row["name"], row["kind"]
    first, last = row["first"], row["last"]
    samples = row.get("samples", [first, last])
    require(samples[0] == first and samples[-1] == last, name + " sample endpoints")
    # Legacy captures counted a single HDMI startup reset as a stall.
    require(
        row["stalls"] == 0
        or ("samples" not in row and kind == "open" and row["stalls"] == 1),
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
    dt = last["elapsed"] - first["elapsed"]
    pts = (last["hw"]["pts"] - first["hw"]["pts"]) % 2**32 / 90000
    frames = last["hw"]["frames"] - first["hw"]["frames"]
    require(
        dt >= DURATION[kind]
        and 0.75 * dt < pts < 1.25 * dt
        and 0.75 * dt < last["t"] - first["t"] < 1.25 * dt,
        name + " clock",
    )
    # fps_info counts consumption. Allow startup skew against video PTS.
    require(20 <= frames / pts <= 27, name + " frame cadence")


def check_events(rows):
    events = iter(r for r in rows if r["event"] not in ("sample", "updated"))

    def take(event):
        row = next(events, None)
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

    root = take("start")["root"]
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
                check_window(row)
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


def check_log(lines, root):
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
        root = check_events(
            [json.loads(l) for l in args.events.read_text().splitlines() if l.strip()]
        )
        check_log(args.log.read_text(errors="replace").splitlines(), root)
        print(
            "PASS 9 GUI starts, 11 switches, 11 seeks, 20 decoder opens and 19 metadata rows"
        )
