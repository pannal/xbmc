#!/usr/bin/env python3
"""Exercise the actual fork/socket restoration path with a file-backed fake G12B."""
import contextlib
import importlib.util
import io
import os
from pathlib import Path
import signal
import tempfile
import time
import unittest
from unittest.mock import patch


class Alpha(unittest.TestCase):
    def setUp(self):
        spec = importlib.util.spec_from_file_location('probe', Path(__file__).with_name('aml-l5-alpha.py'))
        p = self.p = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(p)
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        root = Path(tmp.name)
        for key in ('FB', 'DV', 'PARAM', 'VPU', 'HDMI', 'MODE', 'PTS'):
            setattr(p, key, root/key)
        p.DV.mkdir()
        p.PARAM.mkdir()
        for path, value in {
            p.FB: '0x100', p.MODE: '2160p24hz', p.PTS: '0x15b526',
            p.VPU: 'driver version: v(7-g12b)\n  0x41: 0x00000000\n  0x42: 0x00000000',
            p.HDMI: 'DolbyVision-Std', p.DV/'dv_video_on': '1', p.DV/'backend_state': '35 1 1',
            p.PARAM/'dolby_vision_mode': '1', p.PARAM/'dolby_vision_target_mode': '1',
            p.PARAM/'xbmc_meta_level_5': 'Y', p.PARAM/'dolby_vision_xbmc_osd': '0',
            p.PARAM/'dolby_vision_subtitles': '0',
        }.items():
            path.write_text(value)
        self.trace = root/'writes'
        self.trace.touch()
        self.kmsg = root/'kmsg'
        self.kmsg.write_bytes(b'6,1,1,-;reg[0x1a10]=0x00100001\n')
        self.regs = {0x1dfd: 0x100300, 0x1dfe: 0x100000, 0x1a0e: 16,
                     0x3641: 0x508, 0x3642: 0x14010000, 0x3643: 0x1401}
        self.hook = lambda: None
        self.out = io.StringIO()
        for sig in p.SIGNALS:
            self.addCleanup(signal.signal, sig, signal.getsignal(sig))
        real_write = p.write

        def write(path, value):
            if path == p.FB:
                with self.trace.open('a') as f:
                    print(int(value, 0), file=f)
                real_write(path, value)
                return
            assert path == p.DV/'dv_reg' and value.startswith('rv ')
            addr = int(value[3:], 16)
            if int(p.read(p.FB), 0) == 0:
                self.hook()
            val = self.regs.get(addr, (int(p.read(p.FB), 0) << 12) | 1)
            if val is not None:
                with self.kmsg.open('ab') as f:
                    f.write(f'6,2,2,-;reg[0x{addr:04x}]=0x{val:08x}\n'.encode())

        p.write = write

    def execute(self):
        with self.kmsg.open('rb') as fd, contextlib.redirect_stdout(self.out), \
                patch.object(self.p.time, 'sleep', lambda seconds: None):
            self.p.run(fd.fileno())

    def test_round_trip(self):
        self.execute()
        self.assertEqual(self.trace.read_text(), '0\n256\n')
        self.assertIn('DONE', self.out.getvalue())
        self.assertEqual(self.out.getvalue().count('alpha(hw/cache)=0/0 '), 4)

    def test_no_write_on_failed_guard(self):
        for path, bad in [(self.p.FB, '0xff'), (self.p.FB, '0'), (self.p.VPU, 'g12b 0x41: 0x0 0x42: 0xc0'),
                          (self.p.PARAM/'dolby_vision_subtitles', '1'), (self.p.HDMI, 'SDR')]:
            with self.subTest(path=path):
                original = path.read_text()
                path.write_text(bad)
                with self.assertRaises(RuntimeError):
                    self.execute()
                path.write_text(original)
        for reg, bad in [(0x1a10, None), (0x1a10, 0x100000), (0x1a10, 1),
                         (0x1dfd, 0), (0x1dfe, 0x300), (0x3642, 0)]:
            with self.subTest(reg=reg, bad=bad), patch.dict(self.regs, {reg: bad}):
                with self.assertRaises(RuntimeError):
                    self.execute()
        self.assertEqual(self.trace.read_text(), '')

    def test_hardware_never_changed(self):
        self.regs[0x1a10] = 0x100001
        with self.assertRaisesRegex(RuntimeError, 'expected alpha 0'):
            self.execute()
        self.assertIn('RESTORED', self.out.getvalue())
        self.assertNotIn('B  Graphics', self.out.getvalue())

    def test_unverified_restore(self):
        self.hook = lambda: self.regs.update({0x1a10: 1})
        with self.assertRaisesRegex(RuntimeError, 'RESTORE UNVERIFIED'):
            self.execute()
        self.assertNotIn('RESTORED', self.out.getvalue())
        self.assertEqual(self.p.read(self.p.FB), '0x100')

    def test_changed_scene(self):
        self.hook = lambda: self.p.PTS.write_text('0x15b527')
        with self.assertRaises(RuntimeError):
            self.execute()
        self.assertIn('RESTORED', self.out.getvalue())
        self.assertNotIn('DONE', self.out.getvalue())

    def test_changed_path(self):
        self.hook = lambda: self.regs.update({0x1a0e: 0})
        with self.assertRaises(RuntimeError):
            self.execute()
        self.assertIn('RESTORED', self.out.getvalue())

    def test_lost_l5(self):
        self.hook = lambda: self.regs.update({0x3643: 0})
        with self.assertRaises(RuntimeError):
            self.execute()
        self.assertIn('RESTORED', self.out.getvalue())

    def test_hangup(self):
        signal.signal(signal.SIGHUP, self.p.interrupted)
        self.hook = lambda: os.kill(os.getpid(), signal.SIGHUP)
        with self.assertRaises(RuntimeError):
            self.execute()
        self.assertIn('RESTORED', self.out.getvalue())

    def test_observer_killed(self):
        self.hook = lambda: os.kill(os.getpid(), signal.SIGKILL)
        pid = os.fork()
        if pid == 0:
            try:
                self.execute()
            finally:
                os._exit(1)
        self.assertEqual(os.waitpid(pid, 0)[1], signal.SIGKILL)
        for _ in range(100):
            if self.p.read(self.p.FB) == '0x100':
                break
            time.sleep(0.01)
        self.assertEqual(self.p.read(self.p.FB), '0x100')
        self.assertEqual(self.trace.read_text(), '0\n256\n')

    def test_stalled_observer(self):
        sleep = time.sleep
        self.p.TIMEOUT = 0.15
        self.hook = lambda: sleep(0.3)
        with self.assertRaises(RuntimeError):
            self.execute()
        self.assertIn('RESTORED', self.out.getvalue())
        self.assertNotIn('DONE', self.out.getvalue())


if __name__ == '__main__':
    unittest.main()
