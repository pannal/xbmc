#!/usr/bin/env python3
"""Offline negative controls for FEL collection and log verification."""
import unittest
from fel_playback import (
    CAPTURE_VERSION,
    GROUPS,
    check_window,
    check_events,
    check_log,
    expected,
)


def window(name="M", kind="seek", target=300, epoch=1):
    key = name[0]
    samples = []
    for i in range(13):
        h = dict(
            route=[1, epoch, 2, 1, 2],
            epoch=epoch,
            enabled=1,
            hpd=1,
            hold=0,
            off=0,
            mode="1080p24hz" if key == "V" else "2160p24hz",
            frac=1,
            hdr={"H": "HDR10-GAMMA_ST2084", "V": "SDR"}.get(key, "DolbyVision-Std"),
            w=1920 if key == "V" else 3840,
            h={"H": 1600, "V": 1080}.get(key, 2160),
            pts=i * 45000,
            frames=i * 12,
            display=1 + i * 12,
            drops=4,
        )
        samples.append(
            dict(hw=h, audio="ac3", s=1, t=(target or 0) + i / 2, elapsed=2 + i / 2)
        )
    return dict(
        name=name,
        kind=kind,
        target=target,
        first=samples[0],
        last=samples[-1],
        samples=samples,
        stalls=0,
        arrival=2,
    )


def run_data():
    rows = [dict(event="start", version=CAPTURE_VERSION, root="/tmp/fixture")]
    gui = dict(
        event="gui", hw=dict(mode="2160p60hz", frac=0, hdr="SDR", hpd=1, epoch=0)
    )
    seen = set()
    lines = []
    epoch = 0
    for group in GROUPS:
        rows.append(gui)
        names = [n for n, _ in group]
        for i, (name, seeks) in enumerate(group):
            epoch += 1
            lines.append(f"T:1 VideoPlayer::OpenFile: /tmp/fixture/{name}/{name}.mkv")
            for stage in ["requested", "executing", "completed success=true"]:
                lines.append(
                    f"T:2 p3i-transition session={epoch} request=1 codec_op=1 stage={stage}"
                )
            lines.append("T:2 p3i-video-sync event=waitsync pts=11")
            lines.append("T:2 p3i-video-sync event=resync pts=-99989")
            for target in [None] + seeks:
                kind = "seek" if target else "switch" if i else "open"
                rows.append(dict(event="request", name=name, kind=kind, target=target))
                rows.append(dict(event="pass", **window(name, kind, target, epoch)))
        rows.append(
            dict(
                event="prestop",
                names=names,
                rows=expected(seen.intersection(names)),
                playing=True,
            )
        )
        rows.append(dict(event="stopped"))
        rows.append(dict(event="metadata", names=names, rows=expected(names), ok=True))
        seen.update(names)
    rows.extend(
        [
            gui,
            dict(event="allmetadata", count=len(seen), rows=expected(seen), ok=True),
            dict(event="done"),
        ]
    )
    return rows, lines


class Verification(unittest.TestCase):
    def test_startup_loss(self):
        for kind in ("switch", "open"):
            r = window("Q", kind, None)
            self.assertEqual(check_window(r)["steady_fps"], 24)
            for sample in r["samples"][1:]:
                sample["hw"]["pts"] += 90000
            self.assertRaisesRegex(ValueError, "startup PTS gap", check_window, r)
            for first_drop in (0, 1, 2):
                for i, sample in enumerate(r["samples"]):
                    sample["hw"]["drops"] = 29 if i >= first_drop else 0
                with self.assertRaisesRegex(
                    ValueError, "startup frame loss.*29.*24.00"
                ):
                    check_window(r)

    def test_rollover_and_late_loss(self):
        r = window("Q", "switch", None)
        for sample in r["samples"]:
            sample["hw"]["pts"] = (sample["hw"]["pts"] - 45000) % 2**32
        r["last"]["hw"]["drops"] += 1
        metrics = check_window(r)
        self.assertEqual(metrics["startup_drops"], 4)
        self.assertEqual(metrics["steady_drops"], 1)
        for sample in r["samples"][6:]:
            sample["hw"]["pts"] += 100000
        self.assertRaisesRegex(ValueError, "clock|frame/PTS", check_window, r)

    def test_steady_window(self):
        r = window("M", "switch", None)
        for i, sample in enumerate(r["samples"]):
            sample["hw"]["display"] = 1 + i * 8
        with self.assertRaisesRegex(ValueError, "steady cadence"):
            check_window(r)
        r = window("M", "open", None)
        r["samples"] = r["samples"][:11]
        r["last"] = r["samples"][-1]
        self.assertRaisesRegex(ValueError, "clock", check_window, r)
        r = window()
        for s in r["samples"]:
            s["hw"]["drops"] = 45
        self.assertIsNone(check_window(r)["startup_drops"])
        r["samples"][4]["hw"]["drops"] = 0
        self.assertRaisesRegex(ValueError, "counters reset", check_window, r)

    def test_legacy(self):
        rows, _ = run_data()
        for r in rows:
            for s in r.get("samples", []):
                del s["hw"]["display"], s["hw"]["drops"]
        self.assertRaisesRegex(
            ValueError, "missing display counters", check_events, rows
        )
        del rows[0]["version"]
        self.assertEqual(check_events(rows), "/tmp/fixture")

    def test_collection_failure_retains_cause(self):
        rows, _ = run_data()
        r = next(r for r in rows if r["event"] == "pass" and r["kind"] == "switch")
        r.update(event="failed", reason="Q2d startup frame loss")
        self.assertRaisesRegex(ValueError, "Q2d startup frame loss", check_events, rows)

    def test_switch_sync(self):
        rows, lines = run_data()
        root = check_events(rows)
        i = next(i for i, line in enumerate(lines) if "/Q2d/" in line)
        lines.insert(i + 1, "T:2 p3i-video-sync event=resync pts=-71100")
        self.assertRaisesRegex(ValueError, "Q2d premature", check_log, lines, root)
        check_log(lines, root, check_switches=False)
        del lines[i + 1]
        lines.insert(i + 4, "T:2 p3i-video-sync event=flush-complete state=0")
        self.assertRaisesRegex(ValueError, "Q2d premature", check_log, lines, root)

    def test_seek(self):
        check_window(window())
        r = window()
        for s in r["samples"][1:]:
            s["t"] -= 245
        self.assertRaises(ValueError, check_window, r)
        r = window()
        r["samples"][5]["hw"] = r["samples"][4]["hw"]
        self.assertRaises(ValueError, check_window, r)
        r = window()
        for s in r["samples"]:
            s["hw"]["frames"] = int(s["hw"]["frames"] * 2 / 3)
        self.assertRaises(ValueError, check_window, r)

    def test_metadata(self):
        rows, _ = run_data()
        check_events(rows)
        for event in (
            "request",
            "pass",
            "metadata",
            "stopped",
            "prestop",
            "allmetadata",
            "done",
        ):
            self.assertRaises(
                ValueError, check_events, [r for r in rows if r["event"] != event]
            )
        next(r for r in rows if r["event"] == "prestop")["rows"] = expected(["M0"])
        self.assertRaises(ValueError, check_events, rows)

    def test_logs(self):
        rows, lines = run_data()
        root = check_events(rows)
        lines.insert(2, "T:2 Failed to open Amlogic Codec")
        check_log(lines, root)
        for extra in (
            "T:1 CDVDVideoCodecFFmpeg::Open()",
            "p3i-transition success=false",
            "p3i-transition stage=exception",
            lines[4],
        ):
            self.assertRaises(ValueError, check_log, lines + [extra], root)
        lines[4] = lines[4].replace("request=1", "request=2")
        self.assertRaises(ValueError, check_log, lines, root)


if __name__ == "__main__":
    unittest.main()
