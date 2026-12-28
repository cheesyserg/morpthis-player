#!/usr/bin/env python3
"""Changing a folder image must invalidate both positive and negative results."""
import os
from pathlib import Path
import subprocess
import tempfile

from cover_demo import fixture


def main():
    root = Path(__file__).resolve().parents[1]
    with tempfile.TemporaryDirectory() as tmp:
        card = Path(tmp)
        config = card / "settings.ini"
        config.write_text("[ui]\nlanguage=en\n")
        track = fixture(card, "album", 0)
        env = dict(os.environ, MORPTHIS_CONFIG=str(config), MORPTHIS_SD_ROOT=tmp,
                   MORPTHIS_PANEL="240x320", SDL_VIDEODRIVER="dummy", SDL_RENDER_DRIVER="software")

        def run():
            result = subprocess.run([root / "morpthis_player_host", "--cover-demo", track],
                                    env=env, cwd=root, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                    timeout=15, check=True)
            text = result.stdout.decode(errors="replace")
            assert "ms to artwork ready" in text
            return "(cover)" in text, "decoded png" in text

        states = [run()]
        image = track.parent / "cover.png"
        for size in [160, 256]:
            candidate = fixture(card, str(size), size)
            image.write_bytes((candidate.parent / "cover.png").read_bytes())
            states += [run(), run()]
        image.unlink()
        states.append(run())
        print("Folder artwork (displayed, decoded)", states)
        assert states == [(False, False), (True, True), (True, False),
                          (True, True), (True, False), (False, False)]


if __name__ == "__main__":
    main()
