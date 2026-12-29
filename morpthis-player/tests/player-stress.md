# Player stress test and manual scanning

From the player directory on Linux with the host dependencies installed, run

```sh
make host -j16
taskset -c 0 python3 tools/stress_player.py --albums 3000 --tracks 6 --cycles 8 --layout 3
python3 tools/test_cover_changes.py
python3 tools/test_cover_cache.py
```

The driver creates a temporary card under /tmp, runs a cold scan, an unchanged scan, a scan after changing 1% of timestamps and a cached rebuild, scrolls through
the Albums panel and jumps between paused tracks on the player sheet. Each
cycle moves the list 180 times at roughly 16 ms intervals and makes 144 track
requests in bursts of 12 spaced 5 ms apart. It waits at least 65 ms and checks
the settled result after each burst. Embedded PNGs encode the album number in
RGB. Every 41st album lacks art. Larger images exercise the downscaler.

The driver samples settled row images repeatedly and checks player images
after completion. Superseded requests may never draw. The player can retain
the previous image during a pending request. A failed pixel check fails the
run. Timing outliers are reported separately so host scheduling can be investigated.
UI pass time includes input injection and LVGL work. Refresh gaps use LVGL
refresh-ready events while scrolling. Physical panel timing, audio underruns,
SD latency and device memory limits require V1 measurements.

## Observations on one WSL CPU core with the 240x320 Immersive layout

| Tracks | First full scan | Repeat full scan | Repeat artwork pass | Scroll / skip p99 | Longest scroll gap |
| --- | --- | --- | --- | --- | --- |
| 9,000 before | 6,191 ms | 1,410 ms | 195 ms | 3 / 2 ms | 30 ms |
| 9,000 after | 6,300 ms | 1,258 ms | 41 ms | 2 / 1 ms | 26 ms |
| 18,000 after | 12,340 ms | 2,739 ms | 38 ms | 2 / 2 ms | 28 ms |

These are individual runs. Another 9,000-track run during concurrent testing
had one 35 ms gap in 706 intervals. The isolated repeat had none above 33 ms
in 1,413 intervals. The 18,000-track run checked 55,285 row samples and 1,142
player images with zero mismatches. Peak RSS held at 36,184 KiB for eight
cycles. A separate 9,000-track, three-cycle AddressSanitizer run with leak
detection reported no errors.

## Incremental scanner comparison

Scan Options offers **Scan changes** and **Full rebuild**. The former checks
the selected folders for additions, removals and changed size or modification
time. The latter recreates the index and still reuses valid parsed metadata.
An empty library, a missing scope marker (including an upgrade from c654279),
changed folder selection or incompatible organization rules requires a rebuild.
Pending work resumes on the next manual scan or startup card check.

The scan page offers OK once indexing finishes. A separate background pass
prepares remaining pictures. The worker yields to the player, visible rows and
queue neighbors before decoding. A completed folder signature and committed
rows let the next scan compare an interrupted folder without duplicating rows.

### Back-to-back measurement

Both binaries ran pinned to CPU 0 under WSL with the same 3,000-album
generator, six tracks per album, Immersive layout, and temporary ext4 cards.
These are individual elapsed times including artwork unless specified.

| Operation | c654279 | New |
| --- | ---: | ---: |
| Initial indexing before artwork | 2,485 ms | 1,199 ms |
| Initial scan including artwork | 11,918 ms | 4,207 ms |
| Default unchanged scan | 2,395 ms | 122 ms |
| Incremental with 180 timestamps advanced | unavailable | 330 ms |
| Explicit repeat full rebuild | 2,395 ms | 929 ms |

The changed run parsed 180 tracks. The full rebuild reused all 18,000 metadata
records. In a separate 9,000-track tuning run, cached rebuilds took 884, 580
and 382 ms at 50, 100 and 200 rows per transaction. Firmware uses 200 rows
with a 1 MiB SQLite page cache during rebuilding.

An eight-cycle run had 54,401 row samples and 1,142 player checks with no
mismatches across 1,152 skip requests. Both p99 pass times were 2 ms. The
longest of 1,412 refresh intervals was 29 ms. Peak RSS held at 37,480 KiB.
A separate overlap run recorded a single 17 ms scroll pass, with a maximum
refresh interval of 31 ms. The 9,000-track AddressSanitizer and leak check
finished three cycles without a report.

### Reproduction and device measurements

Run the commands above, then use these extra cases.

```sh
python3 tools/test_incremental.py
taskset -c 0 python3 tools/stress_player.py --albums 3000 --layout 3 --cycles 2 --overlap
taskset -c 0 python3 tools/stress_player.py --albums 1500 --layout 3 --cycles 1 --batch 50
```

Set --batch to 100 or 200 to compare the transaction sizes. The cross-process
test checks interruption, resume, renames, changed size with unchanged mtime,
WAV format, folder changes, uniqueness and SQLite integrity.

For physical comparison use the same files on FAT32 and exFAT. Capture
SCAN_PROFILE and the album artwork pass line for cold, unchanged, changed
and explicit rebuild runs. The fs field is the kernel filesystem type in hex.
The walk time for a full rebuild is the traversal time less tag, insert and
batch commit time. The incremental walk includes comparing names and file
attributes. The artwork line reports decode and sync times. Repeat during
playback to check for underruns. No physical card results are included.

## Timing Next and Previous on the player sheet

Run `taskset -c 0 python3 tools/stress_player.py --buttons --layout 3 --albums 384 --cycles 1`
to exercise the player controls. Each cycle loads a queue from 16 albums
and repeats 12 forward and 12 reverse steps six times. Presses are 65 ms
apart, with a wait for the previous cover, refresh and backdrop to settle.
Additional cycles select other tracks from the same albums. The default
stress mode remains the faster 5 ms burst test for superseded requests.

The timer starts before invoking the same handlers used by the buttons.
The first metric ends when the player exposes the correct RGB565 pixels.
The second ends at the first LVGL refresh-ready event with the new cover.
The test uses cached artwork, silent WAVs and a software display. It does
not include physical touch sampling or LCD scanout.

| Immersive, 144 presses | Median | p95 | Maximum |
| --- | ---: | ---: | ---: |
| Previous player, artwork ready | 2 ms | 3 ms | 27 ms |
| Previous player, refresh ready | 17 ms | 18 ms | 41 ms |
| Cover first, artwork ready | 1 ms | 2 ms | 4 ms |
| Cover first, refresh ready | 1 ms | 2 ms | 4 ms |

These individual measurements used a 2,304-track card. The previous
player was c12c067 with the button driver added. Actual latency varies
with scheduling, storage and whether a cold decode is needed.

## Rapid Next and Previous

Run `taskset -c 0 python3 tools/stress_player.py --burst --layout 3 --albums 384 --cycles 1`.
This sends 12 groups of 12 presses, alternating direction between groups.
Within a group, presses are 65 ms apart without waiting for the artwork.
At the 350 ms pause the test checks the last decoder path and settled artwork.
It also checks that each first press bypasses the delay and that stop cancels
a pending start. Set `MORPTHIS_SLOW_OPEN=1` to add 90 ms before each audio
probe in the host stress driver. This simulates a slow open, not SD bandwidth.

On a single host CPU with 2,304 tracks and warm artwork, 144 presses entered
the playback worker 144 times before coalescing and 24 times after. Both
runs displayed 144 correct covers with median 1 ms and p95 3 ms to refresh.
These times measure software refresh, not audio onset or physical scanout.
Repeated manual steps less than 220 ms apart allow 140 ms for a newer step
to replace the pending audio request. Automatic advances bypass this delay.
