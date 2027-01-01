# Blu-ray playback regression checks

Run the host suite from the source root with Python 3, a C++ compiler,
ASan, UBSan and the paired libbluray headers.

```sh
python3 tools/test-bd-playback.py --libbluray-include /path/to/usr/include
```

The host tests exercise extracted production code and simulated events. They
cover the popup and resume sequences below, including a transparent frame
between pages, key dispatch during a repaint and early playlist transitions.
They also check renderer timing, decoder drain decisions and the FEL log
checker. They do not run a Java disc or decode video.

## Device pass

Use the matching Kodi and libbluray JAR on a player with debug logging.
Record the versions, disc pressing, playback path and initial settings.
Run the following checks separately. A prompt waiting for input, a ticking
still timer or an accepted key alone cannot establish successful playback.
Confirm the feature playlist, duration, advancing presentation timestamps
and displayed frames. Keep screenshots outside the frame measurements.

| Case | Action and acceptance criteria |
| --- | --- |
| Initial edition selector | Start cold and watch the transition from the intro to the menu background. Check the first page before pressing any keys, then move the highlight. Exercise both a direct transition and a stop with an intervening short playlist. The first page must survive the latter without appearing over the intro. |
| Resume on a separate BD-J title | Start with saved disc progress. Check for a resume prompt before waiting for a feature. Move the highlight both ways and choose Yes. Check each `HandleKey` against `UserInput`, then confirm the feature resumes near the saved time and advances for five seconds. Repeat with No and check the disc's start menu. |
| Resume after a playlist restart | Look for `PLAYLIST_STOP` and the same playlist number again before the resume `SEEK`. Select must reach the prompt. After `STILL 0`, confirm the input route returns to playback and Right no longer reaches Java. Record single-start attempts separately. A direct seek can succeed even while the disc still owns the arrow keys. |
| Popup submenu | Open during playback, select a submenu, wait three seconds and move down and up. Check that the highlight moves, Java receives the arrows and no seek occurs. Repeat with the edition selector on a pressing that offers it. After dismissal the same keys must perform normal playback actions. |
| Popup near startup | Open across a stop and restart of the same playlist. Verify navigation works and a different title or playlist releases the old popup. Start again without opening a popup and check chapter controls. |
| Authored pause | Select Pause. Verify stationary video PTS and unchanged feature duration while moving the highlight. Resume, dismiss while paused and select a scene while paused in separate runs. Check each exit advances video and preserves the intended position. |
| Scene menu | Record the current chapter after resume. Select the next scene and verify the corresponding seek, new chapter and moving video. Use the actual starting chapter, which can differ on every run. |
| Seamless branches | Play through a known branch point in each cut. Record one-second display and drop deltas across the join. Compare with the same playback window on the baseline and check for a clock jump, stall or unexpected decoder restart. |
| Terminal FEL menu | Let the intro finish on native profile 7. Check both layers, the held final picture and responsive highlights after at least ten seconds. Select an option and verify playback continues. Check for premature highlights during the intro. |
| Ordinary playback | Run native FEL and single-layer HDR controls. Check the output mode, both decoder counters where applicable, display cadence and drops. Exercise seek, pause, resume and natural end of playback. Separate startup and seek transients from steady playback. |

For a failed interaction, retain the debug log from before opening the disc.
Correlate `BD_EVENT_`, `BD-J popup`, `BD-J indefinite still`, `disc input route`,
`HandleKey` and `::UserInput`. Distinguish an injected repaint from a native
disc transition. Restore the original runtime, settings and power state.
