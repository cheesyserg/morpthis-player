"""Cross-process checks of real manual scans using a disposable library."""
import os
from pathlib import Path
import sqlite3
import subprocess
import tempfile
from stress_player import generate


def main():
    root = Path(__file__).resolve().parents[1]
    with tempfile.TemporaryDirectory(dir="/tmp") as tmp:
        card = Path(tmp)
        config = card / "settings.ini"
        config.write_text("[ui]\nlanguage=en\n[library]\ndetect_changes=false\n")
        generate(card, 384, 6)
        database = card / ".local/library.db"
        env = dict(os.environ, MORPTHIS_CONFIG=str(config), MORPTHIS_SD_ROOT=tmp,
                   MORPTHIS_STRESS_CARD=tmp, MORPTHIS_SCAN_ONLY="1", MORPTHIS_PANEL="240x320",
                   SDL_VIDEODRIVER="dummy", SDL_RENDER_DRIVER="software")

        def scan(**extra):
            p = subprocess.run([root / "morpthis_player_host", "--stress-ui", "384", "6", "1"],
                               cwd=root, env=dict(env, **extra), stdout=subprocess.PIPE,
                               stderr=subprocess.STDOUT, timeout=45)
            log = p.stdout.decode(errors="replace")
            profiles = [line for line in log.splitlines() if "SCAN_PROFILE" in line]
            assert not p.returncode and profiles, log[-2000:]
            print(profiles[-1])
            with sqlite3.connect(database) as db:
                rows = db.execute("SELECT path, name FROM MEDIA_TABLE").fetchall()
                assert len(rows) == len(dict(rows))
                assert db.execute("SELECT DISTINCT sample_rate,bit FROM MEDIA_TABLE").fetchall() == [(8000, 16)]
                assert db.execute("PRAGMA quick_check").fetchone()[0] == "ok"
                assert db.execute("SELECT cn FROM COUNT_TABLE").fetchone()[0] == len(rows)
            return dict(rows), profiles[-1]

        part, profile = scan(MORPTHIS_STOP_AT="300")
        assert 300 <= len(part) < 2304 and "stopped=1" in profile
        whole, profile = scan()
        assert len(whole) == 2304 and "mode=incremental" in profile and part.items() <= whole.items()
        assert f"parsed={2304-len(part)} " in profile
        old = card / "Album0001/2.wav"
        new = card / "Album0001/new.wav"
        old.rename(new)
        path = card / "Album0003/0.wav"
        stamp = path.stat()
        path.write_bytes(path.read_bytes().replace(b"Song 0", b"Test 0") + b"\0\0")
        os.utime(path, ns=(stamp.st_atime_ns, stamp.st_mtime_ns))
        rows, profile = scan()
        assert "parsed=2 " in profile and str(old) not in rows and str(new) in rows
        assert rows[str(path)].endswith("Test 0")
        rows, profile = scan(MORPTHIS_REBUILD="1")
        assert len(rows) == 2304 and "mode=rebuild" in profile and "hits=2304 " in profile
        # A changed folder selection must drop tracks outside the chosen scope.
        config.write_text("[ui]\nlanguage=en\n[library]\nscan_folders=Album0001/Album0003\ndetect_changes=false\n")
        small, profile = scan()
        assert len(small) == 12 and "mode=rebuild" in profile
        again, profile = scan()
        assert again == small and "mode=incremental" in profile
        print("Interrupted scan, resume, rename, same-time size change, full rebuild and folder choices passed")


if __name__ == "__main__":
    main()
