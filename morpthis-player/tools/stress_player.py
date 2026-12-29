#!/usr/bin/env python3
"""Stress the real SDL/LVGL UI with identifiable covers on a disposable card."""
import argparse
import os
from pathlib import Path
import struct
import subprocess
import tempfile
import wave
import zlib

from cover_demo import chunk
from test_cover_cache import frame


def generate(card, albums, tracks, burst=False):
    for i in range(albums):
        name = f"Album{i:04d}"
        folder = card / name
        folder.mkdir()
        rgb = bytes(8 + 16 * ((i >> shift) & 15) for shift in (8, 4, 0))
        side = 1200 if i % 23 == 1 else 192
        header = struct.pack(">IIBBBBB", side, side, 8, 2, 0, 0, 0)
        image = (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", header)
                 + chunk(b"IDAT", zlib.compress((b"\0" + rgb * side) * side, 1))
                 + chunk(b"IEND", b""))
        common = frame(b"TALB", b"\0" + name.encode()) + frame(b"TPE1", b"\0Stress")
        if i % 41:
            common += frame(b"APIC", b"\0image/png\0\x03\0" + image)
        for j in range(tracks):
            path = folder / f"{j}.wav"
            frames = (frame(b"TIT2", f"\0{name} Song {j}".encode())
                      + frame(b"TRCK", f"\0{j+1}".encode()) + common)
            tag = b"ID3\x03\0\0" + bytes((len(frames) >> k) & 127 for k in (21, 14, 7, 0)) + frames
            with wave.open(str(path), "wb") as wav:
                wav.setparams((1, 2, 8000, 0, "NONE", "NONE"))
                wav.writeframes(bytes(32000 if burst and i <= 16 else 1600))
            body = path.read_bytes()[8:] + b"id3 " + struct.pack("<I", len(tag)) + tag + bytes(len(tag) % 2)
            path.write_bytes(b"RIFF" + struct.pack("<I", len(body)) + body)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--albums", type=int, default=1500)
    parser.add_argument("--tracks", type=int, default=6)
    parser.add_argument("--cycles", type=int, default=4)
    parser.add_argument("--layout", type=int, choices=range(5), default=0)
    parser.add_argument("--batch", type=int, choices=(50, 100, 200), default=200)
    parser.add_argument("--burst", action="store_true", help="Skip every 65 ms without waiting for artwork")
    parser.add_argument("--buttons", action="store_true", help="Measure real player Next and Previous actions")
    parser.add_argument("--overlap", action="store_true", help="Scroll while the first artwork pass runs")
    parser.add_argument("--binary", default="./morpthis_player_host")
    args = parser.parse_args()
    if not (32 <= args.albums <= 4096 and 1 <= args.tracks <= 99 and 1 <= args.cycles <= 100):
        parser.error("Use 32–4096 albums, 1–99 tracks and 1–100 cycles")
    root = Path(__file__).resolve().parents[1]
    with tempfile.TemporaryDirectory(dir="/tmp") as tmp:
        card = Path(tmp)
        config = card / "settings.ini"
        config.write_text(f"[ui]\nlanguage=en\n[screen]\nplayer_layout_alt={args.layout}\n[power]\nscreen_off_seconds=60\n")
        generate(card, args.albums, args.tracks, args.burst)
        env = dict(os.environ, MORPTHIS_CONFIG=str(config), MORPTHIS_SD_ROOT=tmp,
                   MORPTHIS_STRESS_CARD=tmp, MORPTHIS_SCAN_BATCH=str(args.batch), MORPTHIS_PANEL="240x320", SDL_VIDEODRIVER="dummy", SDL_RENDER_DRIVER="software")
        if args.burst:
            env["MORPTHIS_BURST"] = "1"
        if args.buttons or args.burst:
            env["MORPTHIS_BUTTONS"] = "1"
        if args.overlap:
            env["MORPTHIS_OVERLAP"] = "1"
        with tempfile.TemporaryFile() as log:
            p = subprocess.run([args.binary, "--stress-ui", str(args.albums), str(args.tracks), str(args.cycles)],
                               cwd=root, env=env, stdout=log, stderr=subprocess.STDOUT,
                               timeout=240 + args.cycles * 30)
            log.seek(0)
            output = log.read().decode(errors="replace")
            for line in output.splitlines():
                if any(s in line for s in ("STRESS ", "SCAN_PROFILE", "album artwork pass", "Sanitizer", "runtime error:")):
                    print(line)
            if p.returncode or "STRESS PASS" not in output:
                print(output[-2000:])
                raise SystemExit(p.returncode or 1)


if __name__ == "__main__":
    main()
