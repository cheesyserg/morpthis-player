#!/usr/bin/env python3
"""Exercise setup, packed artwork, restart, corruption and fallback in SDL."""
import os
from pathlib import Path
import sqlite3
import struct
import subprocess
import tempfile
from cover_demo import fixture


def frame(kind, body):
    return kind + struct.pack(">I", len(body)) + bytes(2) + body


def tagged(path, name):
    image = path.parent / "cover.png"
    frames = (frame(b"TALB", b"\0" + name.encode()) +
              frame(b"TPE1", b"\0Test Artist") +
              frame(b"TIT2", b"\0Track") +
              frame(b"APIC", b"\0image/png\0\x03\0" + image.read_bytes()))
    tag = b"ID3\x03\0\0" + bytes((len(frames) >> i) & 127 for i in (21, 14, 7, 0)) + frames
    body = path.read_bytes()[8:] + b"id3 " + struct.pack("<I", len(tag)) + tag + bytes(len(tag) % 2)
    path.write_bytes(b"RIFF" + struct.pack("<I", len(body)) + body)
    image.unlink()


def main():
    root = Path(__file__).resolve().parents[1]
    with tempfile.TemporaryDirectory() as tmp:
        card = Path(tmp)
        config = card / "config.ini"
        env = dict(os.environ, MORPTHIS_CONFIG=str(config), MORPTHIS_PANEL="240x320",
                   MORPTHIS_SD_ROOT=tmp, SDL_VIDEODRIVER="dummy", SDL_RENDER_DRIVER="software")
        tracks = []
        for i in range(35):
            name = f"Record {i:02d}"
            track = fixture(card, name, 110 + i)
            tagged(track, name)
            tracks.append(track)

        def run(paths):
            p = subprocess.run([root / "morpthis_player_host", "--cover-demo", *paths],
                               env=env, cwd=root, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=30)
            log = p.stdout.decode(errors="replace")
            if p.returncode or log.count("ms to artwork ready") != len(paths):
                raise RuntimeError(log[-3000:])
            return log

        log = run(tracks[:4])
        base = card / ".local"
        covers = list(base.glob("covers/??/*.cov"))
        print([line for line in log.splitlines() if "artwork pass" in line or "scan:" in line][-6:])
        with sqlite3.connect(base / "library.db") as db:
            count = db.execute("select count(*) from ART_RANGE").fetchone()[0]
            print("offsets", count, "sleeves", len(covers))
            assert count == len(tracks)
        assert len(covers) == len(tracks)
        assert all(p.stat().st_size == 166 * 166 * 2 for p in covers)
        assert (base / "covers.thm").stat().st_size == len(tracks) * 36 * 36 * 2
        config.write_text("[ui]\nlanguage=en\n[power]\nscreen_off_seconds=60\n")
        assert "decoded png" not in run(tracks[:3])
        for p in covers:
            p.write_bytes(b"bad")
        log = run(tracks[:2])
        assert log.count("decoded png") == 2
        assert "decoded png" not in run(tracks[:2])
        print("Scan, restart and damaged sleeve recovery passed")


if __name__ == "__main__":
    main()
