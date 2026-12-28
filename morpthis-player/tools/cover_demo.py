#!/usr/bin/env python3
"""Run the V1 SDL player against an isolated card. Requires make host."""
import argparse
import binascii
import os
from pathlib import Path
import re
import struct
import subprocess
import tempfile
import wave
import zlib


def chunk(kind, data):
    return (struct.pack(">I", len(data)) + kind + data
            + struct.pack(">I", binascii.crc32(kind + data)))


def fixture(card, name, size):
    folder = card / name
    folder.mkdir()
    track = folder / "track.wav"
    with wave.open(str(track), "wb") as wav:
        wav.setparams((1, 2, 8000, 0, "NONE", "NONE"))
        wav.writeframes(bytes(160000))
    if size:
        header = struct.pack(">IIBBBBB", size, size, 8, 2, 0, 0, 0)
        rows = b"".join(b"\0" + bytes((y % 256, size % 255, 180)) * size for y in range(size))
        (folder / "cover.png").write_bytes(
            b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", header)
            + chunk(b"IDAT", zlib.compress(rows)) + chunk(b"IEND", b""))
    return track


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--headless", action="store_true")
    parser.add_argument("--layout", type=int, choices=range(5), default=0)
    parser.add_argument("tracks", nargs="*", type=Path, help="optional local audio files")
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    with tempfile.TemporaryDirectory() as tmp:
        card = Path(tmp)
        config = card / "settings.ini"
        config.write_text("[ui]\nlanguage=en\n[power]\nscreen_off_seconds=60\n"
                          f"[screen]\nplayer_layout_alt={args.layout}\n")
        env = dict(os.environ, MORPTHIS_CONFIG=str(config), MORPTHIS_PANEL="240x320",
                   MORPTHIS_SD_ROOT=tmp)
        if args.headless:
            env.update(SDL_VIDEODRIVER="dummy", SDL_RENDER_DRIVER="software")
        tracks = [p.resolve(strict=True) for p in args.tracks]
        if not tracks:
            small = fixture(card, "small", 128)
            large = fixture(card, "large", 1600)
            missing = fixture(card, "missing", 0)
            tracks = [small, small, large, missing, small]
        run = subprocess.run([root / "morpthis_player_host", "--cover-demo", *tracks],
                             env=env, cwd=root, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                             timeout=15 + len(tracks) * 10)
        output = run.stdout.decode(errors="replace")
        results = []
        for line in output.splitlines():
            match = re.search(r"ms to artwork ready \((\w+)\)", line)
            if match:
                results.append(match.group(1))
            if match or "cover:" in line:
                print(line)
        expected = ["cover", "reused", "cover", "placeholder", "cover"]
        if (run.returncode or len(results) != len(tracks)
                or (not args.tracks and results != expected)):
            raise SystemExit(f"Cover demo failed ({run.returncode}) {results}\n{output[-1800:]}")


if __name__ == "__main__":
    main()
