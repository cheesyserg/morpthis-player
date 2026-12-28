# Player stress test and manual scanning

From the player directory on Linux with the host dependencies installed, run

```sh
make host -j16
taskset -c 0 python3 tools/stress_player.py --albums 3000 --tracks 6 --cycles 8 --layout 3
python3 tools/test_cover_changes.py
python3 tools/test_cover_cache.py
```

The driver creates a temporary card under /tmp, scans it twice, scrolls through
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

## Manual scanning priorities

The 18,000-track cold scan spent 9.65 seconds building art. The repeat spent
2.70 seconds before art and 38 ms checking art. The new scan trusts the
index for unchanged keys, validates pixels when opened and skips empty
batch flushes. Indexed albums pick up folder image changes on a full rescan.

1. Offer a manual **Scan changes** action using the existing SCAN_UPDATE path.
   Keep a complete rebuild for repair and rule changes. Test additions, deletions,
   folder artwork changes, CUE sheets and card replacement.
2. Let the user browse as soon as indexing finishes. Prioritize the current
   album, visible rows and queue before completing cold artwork in the background.
   Save progress so interruption only costs unfinished work.
3. Reuse metadata for unchanged files during full rebuilds. Key it by relative
   path, size, mtime and parser version. Track CUE dependencies separately.
4. Gather folder artwork candidates during traversal, retain WAV stat results,
   and extract stream format and artwork offsets while the tag reader has the
   file open. Move file reads outside the database lock.
5. Benchmark SQLite commit sizes of 50, 100 and 200 tracks on the V1. Reuse
   metadata statements and compare releasing pages every batch with a bounded
   cache released at scan end. Check peak RAM, write failures and cancellation.
6. Time enumeration, tag reads, SQL commits, album joining, artwork decode and
   sync separately on FAT32 and exFAT. Compare cold, unchanged and 1% changed
   libraries while playing audio before choosing device defaults.
