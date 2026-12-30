#!/usr/bin/env python3
"""One-shot A/B/A for the 2160p24 TV-led Maverick opening on p3i G12B.

Pause at 00:15-00:18 with the strip visible, subtitles and controls off.
Run as root over SSH. Leave playback and the HDMI chain alone until done.
Only fb0 global alpha changes. The dv_reg requests below are reads.
"""
import fcntl
import os
from pathlib import Path
import re
import signal
import socket
import sys
import time

FB = Path('/sys/class/graphics/fb0/osd_plane_alpha')
DV = Path('/sys/class/amdolby_vision')
PARAM = Path('/sys/module/amdolby_vision/parameters')
VPU = Path('/sys/class/vpu/info')
HDMI = Path('/sys/class/amhdmitx/amhdmitx0/hdmi_hdr_status')
MODE = Path('/sys/class/display/mode')
PTS = Path('/sys/class/tsync/pts_video')
FULL = 0x100
ALPHA_MASK = 0x1ff << 12
# Core3 MD words 29..31 for this scene only, including the L5 header.
L5 = (0x00000508, 0x14010000, 0x00001401)
SIGNALS = (signal.SIGHUP, signal.SIGINT, signal.SIGTERM)
TIMEOUT = 12
START = time.monotonic()


def log(message):
    print(f'{time.monotonic() - START:5.1f}s  {message}', flush=True)


def require(ok, message):
    if not ok:
        raise RuntimeError(message)


def read(path):
    return path.read_text().strip()


def write(path, value):
    data = (value + '\n').encode()
    with path.open('wb', buffering=0) as f:
        require(f.write(data) == len(data), f'short write to {path}')


def state():
    info = read(VPU)
    require('g12b' in info.lower(), 'requires G12B')
    for address, mask in (('41', 3), ('42', 0xcc0)):
        field = re.search(rf'0x{address}:\s+(0x[0-9a-fA-F]+)', info)
        require(field and not int(field[1], 16) & mask, 'OSD1 or DV cores not powered')
    for path, want in (
        (MODE, '2160p24hz'), (HDMI, 'DolbyVision-Std'), (DV/'dv_video_on', '1'),
        (PARAM/'dolby_vision_mode', '1'), (PARAM/'dolby_vision_target_mode', '1'),
        (PARAM/'xbmc_meta_level_5', 'Y'), (PARAM/'dolby_vision_xbmc_osd', '0'),
        (PARAM/'dolby_vision_subtitles', '0'),
    ):
        value = read(path)
        require(value == want, f'{path.name}={value}, expected {want}')
    backend = read(DV/'backend_state').split()
    require(backend[1:] == ['1', '1'], 'unexpected DV backend')
    pts = int(read(PTS), 0)
    require(0 < pts < 0xffffffff, 'missing video timestamp')
    return backend[0], pts


def register(fd, address, baseline):
    require(state() == baseline, 'video timestamp or backend changed')
    # Private cursor. Never clear the system log or reuse earlier replies.
    os.lseek(fd, 0, os.SEEK_END)
    write(DV/'dv_reg', f'rv {address:04x}')
    deadline = time.monotonic() + 0.25
    while time.monotonic() < deadline:
        try:
            record = os.read(fd, 8192)
        except BlockingIOError:
            time.sleep(0.005)
            continue
        match = re.search(rb'reg\[0x([0-9a-f]{4})\]=0x([0-9a-f]{8})', record)
        if match:
            require(int(match[1], 16) == address, 'another register reader is active')
            return int(match[2], 16)
    raise RuntimeError(f'no fresh register reply for {address:04x}')


def sample(fd, baseline, expected, route=None):
    ctrl, src1, src2, path, *words = (
        register(fd, addr, baseline)
        for addr in (0x1a10, 0x1dfd, 0x1dfe, 0x1a0e, 0x3641, 0x3642, 0x3643))
    require(state() == baseline, 'video changed during sampling')
    cached = int(read(FB), 0)
    alpha = (ctrl & ALPHA_MASK) >> 12
    log(f'pts={baseline[1]:x} alpha(hw/cache)={alpha}/{cached} '
        f'ctrl={ctrl:08x} src={src1:08x}/{src2:08x} afbc={(path >> 4) & 1} '
        'L5=' + '/'.join(f'{word:08x}' for word in words))
    require(alpha == cached == expected, f'expected alpha {expected}')
    require(ctrl & 1, 'OSD1 disabled')
    require((src1 >> 8 & 15, src2 >> 8 & 15) == (3, 0), 'unexpected graphics routing')
    require(tuple(words) == L5, 'expected the opening scene with 276/276 L5')
    current = (ctrl & ~ALPHA_MASK, src1, src2, path & 16)
    require(route is None or route == current, 'OSD path changed')
    return current


def restore(saved):
    # Always submit the request, even if AFBC has deferred the change.
    for attempt in range(3):
        try:
            write(FB, hex(saved))
            return
        except (OSError, RuntimeError):
            if attempt == 2:
                raise
            time.sleep(0.1)


def check_restore(fd, saved):
    # Even if the paused frame changed, try to confirm opacity separately.
    # Never attempt register access if the active playback guards fail.
    time.sleep(0.18)
    current = state()
    ctrl = register(fd, 0x1a10, current)
    actual = (ctrl & ALPHA_MASK) >> 12
    require(actual == int(read(FB), 0) == saved, f'restore mismatch, HW alpha {actual}')
    log(f'RESTORED  Hardware and driver alpha {saved}.')


def worker(channel, saved):
    # This process owns both writes. Losing the observer releases recv()
    # immediately, and a stalled observer cannot extend the zero phase.
    os.setsid()
    for sig in SIGNALS:
        signal.signal(sig, signal.SIG_IGN)
    channel.settimeout(TIMEOUT)
    if channel.recv(1) != b'B':
        return
    try:
        write(FB, '0')
        channel.sendall(b'B')
        # EOF also requests immediate restoration on observer exit or error.
        channel.recv(1)
    finally:
        restore(saved)


def observe(fd, baseline, route, saved):
    parent, child = socket.socketpair()
    pid = os.fork()
    if pid == 0:
        parent.close()
        try:
            worker(child, saved)
        except BaseException:
            os._exit(1)
        os._exit(0)
    child.close()
    try:
        parent.settimeout(3)
        parent.sendall(b'B')
        require(parent.recv(1) == b'B', 'opacity worker failed')
        time.sleep(0.18)
        sample(fd, baseline, 0, route)
        log('B  Graphics transparent. Watch the top bar for six seconds.')
        for _ in range(3):
            time.sleep(2)
            sample(fd, baseline, 0, route)
        parent.sendall(b'A')
    finally:
        for sig in SIGNALS:
            signal.signal(sig, signal.SIG_IGN)
        parent.close()
        _, status = os.waitpid(pid, 0)
        try:
            if status:
                restore(saved)
            check_restore(fd, saved)
        except Exception as error:
            raise RuntimeError(f'RESTORE UNVERIFIED  {error}') from error
    require(status == 0, 'worker interrupted or timed out')
    sample(fd, baseline, saved, route)
    log('A2  Normal graphics. Watch the top bar for four seconds.')


def run(fd):
    saved = int(read(FB), 0)
    require(saved == FULL, f'nonstandard starting opacity {saved}, leaving it alone')
    baseline = state()
    time.sleep(0.4)
    route = sample(fd, baseline, saved)
    log('A1  Normal graphics. Watch the top bar for four seconds.')
    time.sleep(4)
    sample(fd, baseline, saved, route)
    observe(fd, baseline, route, saved)
    time.sleep(4)
    sample(fd, baseline, saved, route)
    log('DONE  Report the strip in A1, B and A2 separately.')


def interrupted(sig, frame):
    raise RuntimeError(f'interrupted by signal {sig}')


def main():
    for sig in SIGNALS:
        signal.signal(sig, interrupted)
    with open('/tmp/aml-l5-alpha.lock', 'a') as lock:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        log('G12B L5 alpha v1  ' + read(Path('/etc/release')))
        fd = os.open('/dev/kmsg', os.O_RDONLY | os.O_NONBLOCK)
        try:
            run(fd)
        finally:
            os.close(fd)


if __name__ == '__main__':
    try:
        main()
    except Exception as error:
        print(f'INCONCLUSIVE  {error}', flush=True)
        sys.exit(1)
