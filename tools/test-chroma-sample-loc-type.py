#!/usr/bin/env python3
"""Exp-Golomb and VUI chroma location reads of the SPS parser at the end of the data.

Compiles the production bit reader and chroma location parser of
BitstreamConverter.cpp with ASan/UBSan. A code that the data cuts off (no stop
bit, or fewer suffix bits than leading zeros) must read as damaged (-1) and
leave the location unknown and unsignalled; complete codes, also ones ending
exactly at the end of the data, keep their value.
usage: test-chroma-sample-loc-type.py [BitstreamConverter.cpp]
"""
from pathlib import Path
import re
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
SRC = Path(sys.argv[1]) if len(sys.argv) > 1 else ROOT / 'xbmc/utils/BitstreamConverter.cpp'


def function(text, head):
    m = re.search(r'^' + re.escape(head) + r'.*?^}\n', text, re.S | re.M)
    assert m, head
    return m.group(0)


def bits(s):
    s = s.replace(' ', '')
    s += '0' * (-len(s) % 8)
    return [int(s[i:i + 8], 2) for i in range(0, len(s), 8)]


text = SRC.read_text()
chroma = text[text.index('// chroma_sample_loc_type of an H.264 or HEVC stream'):]
chroma = chroma[:chroma.index('int CBitstreamConverter::GetChromaSampleLocType(')]
code = '\n'.join(function(text, h) for h in (
    'static void nal_bs_init(', 'static uint32_t nal_bs_read(', 'static bool nal_bs_eos(')) + chroma
code = code.replace('namespace\n{', 'namespace {', 1)

# (bytes, read_ue result)
UE = [
    ([0x80], 0),                       # 1
    ([0x20], 3),                       # 001 00
    ([0x38], 6),                       # 001 11
    ([0x01, 0x00], 127),               # 7 zeros, 1, 7 suffix bits
    ([0x02, 0xff], 94),                # 6 zeros, 1, 011111
    ([0x00, 0xff, 0x80], 510),         # 8 zeros, 1, 8 ones
    ([0x00], -1),                      # no stop bit
    ([0x01], -1),                      # stop bit, no suffix
    ([0x03], -1),                      # 6 zeros, 1, 1 of 6 suffix bits
    ([0x00, 0x80], -1),                # 8 zeros, 1, no suffix
    ([0x00, 0x00, 0x03, 0x01], -1),    # emulation prevention byte, then a cut-off code
    ([0x00, 0x00, 0x00, 0x00], -1),    # more than 30 zeros
    ([], -1),
]
PQ = '00001001 00010000 00001001'      # colour primaries 9, transfer 16 (PQ), matrix 9
# (bytes, chroma_sample_loc_type, signalled); flags: aspect, overscan, video signal, chroma loc
VUI = [
    ([0x12], -1, False),               # chroma loc 1, then 001 0: suffix cut off (review case)
    ([0x10], -1, False),               # chroma loc 1, then no stop bit
    ([0x13], -1, False),               # chroma loc 1, then 001 1: suffix cut off
    ([0x4b], 2, True),                 # 0 1 0 0 1 011: complete, ends at the last bit
    ([0x18], 0, True),                 # 0 0 0 1 1
    ([0x1c], 0, True),
    ([0x14], 1, True),                 # 0 0 0 1 010
    (bits('0 0 1 0000 1 ' + PQ + ' 0 1'), 2, False),    # BT.2100, not signalled: top left
    (bits('0 0 1 0000 1 ' + PQ + ' 1 0000101'), -1, False),  # BT.2100, signalled, 2 of 4 suffix bits
    (bits('0 0 1 0000 1 ' + PQ + ' 1 000'), -1, False),  # BT.2100, signalled, no stop bit
    (bits('0 0 1 0000 1 ' + PQ + ' 1 00101'), 4, True),
    (bits('0 0 1 0000 1 ' + PQ + ' 1 00111'), -1, False),  # type 6: out of range
    ([0x00], -1, False),
]

cases = []
for data, want in UE:
    cases.append('{const uint8_t d[] = {%s}; nal_bitstream bs; nal_bs_init(&bs, d, %d); '
                 'int got = read_ue(&bs); if (got != %d) {printf("read_ue %s: %%d, want %d\\n", got); bad++;}}'
                 % (', '.join(map(str, data)) or '0', len(data), want, bytes(data).hex(), want))
for data, want, sig in VUI:
    cases.append('{const uint8_t d[] = {%s}; nal_bitstream bs; nal_bs_init(&bs, d, %d); bool s = false; '
                 'int got = vui_chroma_sample_loc_type(&bs, &s); '
                 'if (got != %d || s != %s) {printf("vui %s: %%d %%d, want %d %d\\n", got, s); bad++;}}'
                 % (', '.join(map(str, data)), len(data), want, 'true' if sig else 'false',
                    bytes(data).hex(), want, sig))

PROGRAM = r'''
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <vector>
typedef struct nal_bitstream { const uint8_t *data; const uint8_t *end; int head; uint64_t cache; } nal_bitstream;
enum AVCodecID { AV_CODEC_ID_H264 = 27, AV_CODEC_ID_HEVC = 173 };
#define AV_RB16(p) ((((const uint8_t*)(p))[0] << 8) | ((const uint8_t*)(p))[1])
@CODE@
int main()
{
  int bad = 0;
  @CASES@
  printf("%d of %d cases wrong\n", bad, @N@);
  return bad != 0;
}
'''
src = PROGRAM.replace('@CODE@', code).replace('@CASES@', '\n  '.join(cases)).replace('@N@', str(len(cases)))
with tempfile.TemporaryDirectory(prefix='chroma-loc-') as tmp:
    cpp = Path(tmp) / 'test.cpp'
    exe = Path(tmp) / 'test'
    cpp.write_text(src)
    subprocess.run(['g++', '-std=c++17', '-Wall', '-Wextra', '-Wno-unused-function', '-g',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=undefined',
                    str(cpp), '-o', str(exe)], check=True)
    r = subprocess.run([str(exe)], capture_output=True, text=True)
    sys.stdout.write(r.stdout + r.stderr)
    if r.returncode or r.stderr:
        sys.exit('FAIL')
print('PASS: chroma location reads at the end of the data (%d cases, ASan/UBSan)' % len(cases))
