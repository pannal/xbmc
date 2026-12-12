#!/usr/bin/env python3
"""Exercise the runner in a tiny independent suite, including its exit status."""
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest


class Runner(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.runner = self.root / "tools/run-p3i-tests.py"
        self.runner.parent.mkdir()
        shutil.copyfile(Path(__file__).with_name(self.runner.name), self.runner)
        for name, code in {
            "ok": "import sys; assert __debug__ and sys.argv[1:]==['one argument']",
            "partial": "print('SKIP: optional subcase')",
            "hevc-live-borders": "raise AssertionError",
            "dv-bypass-stop": "raise AssertionError",
            "broken": "print('SKIP: optional subcase'); raise AssertionError",
            "compiler": "raise SystemExit('error: no matching function for call')",
            "missing": "raise SystemExit('Host libavutil is required')",
            "race": "raise SystemExit('WARNING: ThreadSanitizer: data race')",
        }.items():
            (self.runner.parent / f"test-{name}.py").write_text(code)
        (self.root / "config.json").write_text(json.dumps({"ok": ["one argument"]}))

    def check_run(self, expected, *args):
        path = self.root / "run"
        result = subprocess.run(
            [
                sys.executable,
                self.runner,
                "--config",
                self.root / "config.json",
                "--output",
                path,
                *args,
            ],
            capture_output=True,
            text=True,
        )
        self.assertEqual(expected, result.returncode, result.stdout + result.stderr)
        summary = json.loads((path / "summary.json").read_text())
        for name in summary:
            self.assertTrue((path / name / "test.log").exists())
        return {name: row["status"] for name, row in summary.items()}

    def test_discovery(self):
        self.assertEqual(
            self.check_run(1),
            {
                "ok": "PASS",
                "partial": "PARTIAL",
                "hevc-live-borders": "SKIP",
                "dv-bypass-stop": "BLOCKED",
                "missing": "BLOCKED",
                "broken": "FAIL",
                "compiler": "FAIL",
                "race": "FAIL",
            },
        )

    def test_strict(self):
        self.check_run(1, "--strict", "--only", "partial")

    def test_missing_dependency(self):
        self.check_run(1, "--only", "missing")

    def test_optional(self):
        self.check_run(0, "--only", "partial", "ok", "hevc-live-borders")


if __name__ == "__main__":
    unittest.main()
