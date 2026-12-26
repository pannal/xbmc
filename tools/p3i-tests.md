# p3i host regressions

Run `python3 tools/run-p3i-tests.py --config /path/to/host.json --jobs 4` from
the checkout. This discovers every `tools/test-*.py` and runs its default cases
in a separate process. Use `--only aml-paused-input fel-playback` to select
tests. Optional mutation, baseline and extra sanitizer modes need their own
arguments. Live playback, firmware builds and upstream GoogleTest are separate.

The runner prints the results directory. Each test has its own temporary
directory and `test.log`. Use `--output` to name a new directory. Check
`summary.json` for status, duration and reason. A test exceeding 1200 seconds
fails and its process group is killed. Override this limit with `--timeout`.

| Status | Meaning |
| --- | --- |
| PASS | The requested checks completed successfully. |
| FAIL | The test failed, timed out or encountered an unrecognized error. |
| BLOCKED | A required argument or known host dependency was missing or a sanitizer could not start. |
| SKIP | An optional media test had no input configured. |
| PARTIAL | Executed cases passed and additional coverage was unavailable. |

FAIL and BLOCKED cause a nonzero exit. With `--strict`, every test must PASS.

## Host configuration

Supply a local JSON object mapping names to argument arrays. Paths are relative
to the repository root unless absolute. The runner passes arguments directly,
without shell expansion. Keep machine-specific paths and media outside Git.
For example, adapt the paths below to the host before running.

```json
{
  "active-area-l5-override": ["--kernel-source", "../linux-amlogic-local/drivers/amlogic/media/enhancement/amdolby_vision/amdolby_vision.c"],
  "dv-bypass-stop": ["--kernel-source", "../linux-amlogic-local"],
  "dv-missing-el": ["--include", "/host/include", "--library", "/host/lib/libdovi.a", "--samples", "/src/dovi_tool/assets/tests"],
  "hdr10-metadata-limits": ["--kernel-root", "../linux-amlogic-local"],
  "avi-seek-rejection": ["--ffmpeg-source", "/src/ffmpeg"],
  "bd-menu-navigation": ["--libbluray-include", "/deps/include"],
  "cec-tv-volume": ["--cec-include", "/deps/include/libcec"],
  "detector-rpc": ["--dependency-include", "/deps/include", "--schema-builder", "/deps/bin/JsonSchemaBuilder"],
  "subtitle-pixel-edges": ["--ass-include", "/deps/include", "--ass-library", "/host/libass.a"],
  "subtitle-placement-estimate": ["--ass-include", "/deps/include", "--ass-library", "/host/libass.a"],
  "subtitle-text-integration": ["--ass-include", "/deps/include", "--ass-library", "/host/libass.a"],
  "hevc-live-borders": ["--hail-mary", "/media/film.mkv", "--ffmpeg-build", "/host/ffmpeg8"]
}
```

Use a host C/C++ toolchain with sanitizers, pkg-config, FFmpeg and ffprobe,
matching development libraries and the host build of CE libass. Set
`FFMPEG_INCLUDE` for nonstandard host headers and `PM4K_ROOT` for a local
PM4K checkout outside the usual sibling directories. The stop test reads
historical Git objects locally. The HTTP interruption test requires loopback.

The default `dv-missing-el` run checks HEVC packet handling with a stub RPU
writer. Supply all three arguments above for real libdovi parsing, conversion
and serialization. Use a host build of the CE version of libdovi and its
matching test samples. The include directory must contain `libdovi/rpu_parser.h`.

For the exact *9* reproduction pass the MKV and SRT first in the
`subtitle-real-video` array followed by `--ffmpeg-include`, `--ass-include`
and `--ass-library` with their values. The two other subtitle tests accept
`--native-nine-frames` with the original frame directory. The media scripts
check fixture identity or expected frame sequences. A missing or mismatched
file explicitly requested in the config fails the test.
