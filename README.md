# Morpthis

![Morpthis for TempoTec Variations V1 with the Morpthis main menu](screenshots/readme-banner.jpg)

**Morpthis** is a community port and rebrand of the original **[Sonix Player](https://github.com/Jepl4r/sonix-player)** project by **[Jepl4r](https://github.com/Jepl4r)** — a replacement music player for the HiBy R3 Pro II and HiBy R1 — to the **TempoTec Variations V1**. The player and the firmware packer come from that project; this fork adds the V1 board profile, the V1 packaging path, the Morpthis identity and the V1 documentation. See [Credits](#credits).

The firmware builder starts with an official V1 update package, replaces the stock music player and its interface with Morpthis, then repackages the update as `v1.upt`.

This is not an official TempoTec or HiBy release. **The port has been tested on physical TempoTec Variations V1 hardware and works perfectly on the tested device.** It targets the **TempoTec Variations V1 only**; compatibility with the V1-A or other players in the Variations family is not established.

## Contents

- [Target device](#target-device)
- [Features](#features)
- [Screenshots](#screenshots)
  - Soon™️
- [Build a firmware image](#build-a-firmware-image)
- [Install or restore firmware](#install-or-restore-firmware)
- [Last.fm credentials](#lastfm-credentials)
- [Build from source](#build-from-source)
- [Run the V1 artwork simulator](#run-the-v1-artwork-simulator)
- [Project files and documentation](#project-files-and-documentation)
- [Credits](#credits)

## Target device

The **TempoTec Variations V1**:

| Component | Specification |
|---|---|
| **SoC** | Ingenic X1600 (MIPS32r2 core, o32 ABI, glibc 2.22 compatibility) |
| **Display** | 2.0-inch QVGA TFT panel, **240×320 pixels** portrait |
| **DAC** | Dual Cirrus Logic CS43131 |
| **Audio Outputs** | 3.5 mm single-ended + 4.4 mm balanced headphone jacks |
| **Storage** | One MicroSD card slot (exFAT / FAT32) |
| **Controls** | Side flank buttons (Power, Vol+, Vol-, Play/Pause, Next/Prev) + capacitive touchscreen |
| **Wireless** | 2.4 GHz Wi-Fi (802.11 b/g/n) and bi-directional Bluetooth |
| **USB** | USB Type-C (bidirectional USB DAC & USB audio out) |
| **Firmware Package** | `v1.upt` with accompanying `v1_md5.txt` |

The player UI is built with LVGL 9.6 and adapted for the V1's small display. The package is based on vendor firmware; it is **not** a Linux distribution. It does replace the kernel: the stock V1 kernel is swapped for a zram refresh of it (Linux 4.4.94+, the stock device tree byte for byte, so every vendor module still loads) — see [Kernel](#kernel).

## Features

The project includes a local music library and file browser, album artwork, playlists, lyrics, audiobooks and DSP controls. The player also contains network features such as Bluetooth audio, AirPlay, DLNA and Wi-Fi file transfer, which serves the microSD card to a file manager or FTP client on the same network — port 21, anonymous.

Local audio decoder inputs include WAV, FLAC, MP3, Ogg Vorbis, Opus, M4A/M4B/MP4, AAC, ALAC, WavPack, APE, AIFF/AIFC, CAF and DSD (DSF/DFF) files. DSP features include a 10-band graphic equalizer, parametric EQ, MSEB, crossfeed, channel balance and ReplayGain.

The interface font is a setting (Settings → Appearance → Font): MiSans, Neon 80s, Roboto, Roboto Condensed, Inter and Barlow Semi Condensed, plus any `.ttf`/`.otf` file put in the `Fonts` folder on the card. Whatever a face is missing — Cyrillic, Greek, Hangul, kanji, Arabic — is drawn by MiSans behind it, so the whole interface stays legible in every language. The four added families are under the SIL Open Font License; see [`sonix-player/assets/fonts/FONT-LICENSES.txt`](sonix-player/assets/fonts/FONT-LICENSES.txt) for the copyright notices and the exact files.

The boot screen is a setting too (Settings → Appearance → Boot screen), and it opens a **Boot screen centre**: a horizontal carousel of **Retrospace** (the default), **Stock** (the firmware's own light and dark pictures), and any JPEG or PNG the user puts in the `.bootscreen` folder at the root of the card. The picture in the middle is drawn large and the ones either side shrink as the row is dragged; the applied picture sits in its own column at the far left, behind a vertical rule, and **Apply** writes the selected one to the device. A custom picture is copied to the writable partition and into the same flash marker the theme uses, so it survives the card being removed and appears from the next power-on. The choice cannot live in the config alone — the script that draws the logo runs before any filesystem holding a config is mounted.

See [FEATURES.md](FEATURES.md) for a longer feature list.

## Install or restore firmware

Only attempt this on a TempoTec Variations V1. Read the warning above before proceeding.

1. Keep the **official V1 `v1.upt` and its matching `v1_md5.txt`** somewhere safe. They are needed if you want to return to stock.
2. Extract the workflow artifact — its name ends in the commit it was built from, and `BUILD-REPORT.txt` inside repeats it — and copy **both** `v1.upt` and `v1_md5.txt` to the root of a microSD card supported by the device. On a release, the uploaded `v1.upt` is always built from that release's own tag; if `BUILD-REPORT.txt` names another commit, the artifact is not the release's and should not be flashed as it.
3. Charge the player adequately, insert the card and start the device's built-in firmware update process. Menu names vary by stock firmware version; follow the device's on-screen instructions and do not interrupt the update.
4. If you want to restore stock firmware, put the original vendor `v1.upt` and its matching checksum file at the card root and use the same update process.

The package builder replaces the stock `xImage` with the pinned zram kernel only after checking it against the stock one (see [Kernel](#kernel)), and leaves the existing update/recovery path in place. This is checked during the build, but it is **not** a guarantee that recovery will work on every device or in every failure case.

## Kernel

The image ships the TempoTec V1 kernel refresh from [Compás firmware](https://github.com/Starnished66/compas-firmware): the stock kernel's version (`4.4.94+`) rebuilt from Ingenic's X1600 SDK with the [hiby-custom-kernel](https://github.com/Jepl4r/hiby-custom-kernel) patches and compas-kernel's USB DAC feedback patch, compressed RAM swap added (24 MiB zram, LZ4) and the stock device tree kept byte for byte. Its pin, configuration, build kit and the Morpthis kernel modules live in [morpthis-kernel](https://github.com/cheesyserg/morpthis-kernel).

- `morpthis-packer/fetch_v1_kernel.sh` downloads it and checks it against `morpthis-packer/kernel/tempotec_v1.json`.
- `morpthis_firmware_packer.sh` refuses it unless the hash and size are the pinned ones, it is a valid Linux/MIPS uImage no larger than the stock kernel, and its device tree is the one in the stock kernel of the image being repacked. It then writes the new kernel chain and installs the swap hook (`S31morpthis_zram`). `MORPTHIS_STOCK_KERNEL=1` keeps the stock kernel instead.
- `morpthis_led.ko` (built by morpthis-kernel) runs the status light from the kernel; the player loads it itself and falls back to its own I2C path if it is missing or will not load.

As its pin says, this kernel was statically checked rather than validated on hardware before it was published.

## Last.fm credentials

Last.fm scrobbling is the only service in the player that needs credentials. They are not included in this repository or in the standard workflow artifact; without them Last.fm stays off, and local playback is unaffected.

To try credentials on a build that has none embedded, copy `morpthis-player/streaming-keys.ini.example` to the root of the microSD card as `streaming-keys.ini`, fill in the Last.fm keys, then restart the player. Do not commit or share this file.

```ini
[lastfm]
api_key =
api_secret =
```

### Last.fm sign-in: TLS certificate error

If sign-in shows **“No reply from Last.fm”** and the player log says the certificate is not signed by a known authority, this is a TLS trust-store problem, not a Last.fm password or API-key problem. The player loads its CA bundle at startup.

On a Windows PC with ADB installed, connect the player by USB, enable **Developer options → ADB**, then run these commands in PowerShell. They download the current CA bundle from curl's official CA-bundle site and copy it to the microSD card:

```powershell
curl.exe -fL "https://curl.se/ca/cacert.pem" -o "$HOME\Downloads\cacert.pem"
Get-Item "$HOME\Downloads\cacert.pem"
adb shell mkdir -p /mnt/sd_0/.local
adb push "$HOME\Downloads\cacert.pem" /mnt/sd_0/.local/cacert.pem
adb shell ls -l /mnt/sd_0/.local/cacert.pem
```

`Get-Item` should show that the downloaded file exists and has a non-zero length; the final `ls` checks the copy on the card. If the file was downloaded somewhere other than `Downloads`, use its actual path in the `adb push` command.

If `[network] ca_bundle` is set in `/usr/data/device_config.ini`, that configured file takes priority: update that file instead. Otherwise, the player checks `/mnt/sd_0/.local/cacert.pem` before its firmware CA bundle. After copying, restart the player normally so it reloads the certificates; do not interrupt an update that is still in progress. If the TLS error persists, try a different trusted Wi-Fi network and see [how to collect a log](docs/collecting-logs.md). Never share the API-key file, API secrets, or your Last.fm password.

### Your own server with a self-signed certificate

A home server with a self-signed certificate — the usual setup for Subsonic/Gonic, and something no CA bundle can ever validate — is refused by default. **Relaxed** under the Subsonic app's **More → Settings** lets it through, without `adb` and without a restart. The same thing can be set in `/usr/data/device_config.ini`:

```ini
[network]
tls_verify = relaxed
```

**Relaxed** forgives a certificate whose issuer is not in the trust store, and nothing else: the certificate still has to name the server being contacted, and its dates still have to cover the current date, so an expired certificate or one issued to a different name fails and says so. A certificate error that names a date usually means the player's clock is wrong, not that the mode is missing.

The setting is global — it applies to every `https://` connection the player opens, radio stations included — because one TLS context serves them all. Anyone using a public network should leave it at the default, `strict`. A private certificate authority is better handled with `[network] ca_bundle` above, which keeps checking on: export the CA's own certificate, copy that file to the card, and point `ca_bundle` at it.

For a private development build, `sonix-player/tools/seal_streamkeys.py` can place a sealed credentials file in the assets before compilation. This format is **obfuscation, not secure encryption**: the key is compiled into the player binary and can be recovered by someone who analyzes it. Never publish a binary containing credentials you do not intend to disclose.

## Subsonic / Gonic

Subsonic is an app now: copy `subsonic.pkgmerp` to `Apps/pkgmerps/` on the card and launch it from **Apps**. The player no longer carries a built-in Subsonic page, its client or its RAM streaming bridge; the app owns the HTTP/TLS client, the MP3 and FLAC decoders, and the queue.

The app browses artists, albums, folders, playlists, genres, starred, random and newest, has a letter keyboard for server search, and can star the current track. Quality is MP3 256/320 or lossless FLAC (server transcoding). Server, account and TLS settings live in `Apps/merp_data/subsonic/settings.json`; see the app's README for the file format and the device notes.

The Subsonic app uses the player's raw PCM output (`morpthis_audio_open_ex`/`write_pcm`), so playback, pause, next/previous and the player's volume all go through the same DAC path as local music. A 24-bit FLAC is written as 32-bit left-justified and reaches the DAC as S24, the same depth the local player gives a hi-res file. Pressing BACK while music is loaded leaves the app playing in the background, with the status-bar indicator still lit; its queue is not saved across reboots.

## Run the V1 artwork simulator

From the player repository on Linux or WSL with the host build dependencies installed, run the real LVGL player in a 240×320 SDL window.

```sh
cd morpthis-player
make host -j4
python3 tools/cover_demo.py
python3 tools/cover_demo.py --headless --layout 3
python3 tools/cover_demo.py /path/to/song.flac /path/to/another.mp3
```

Each run uses temporary settings and a fresh thumbnail database. With no tracks supplied, the demo checks a small cover, immediate reuse, a large cover, missing artwork and a return to the first track. Layouts 0 through 4 select Standard, Waveform, Studio, Immersive and Poster. To explore freely, run `MORPTHIS_PANEL=240x320 ./morpthis_player_host` and use the mouse for touch.

The demo measures elapsed time from paused track restore until the UI accepts artwork or a placeholder. Panel scanout happens separately. The host CPU and filesystem differ from the V1. On the device, enable logging and compare the `cover:` decode, request-to-UI and artwork change timings to separate slow image processing from the cost of drawing the frame.

### Artwork cache and regression tests

The first setup starts a scan when the card has an empty library. After setup, tap **OK** on the dots page to enter the player while the scan continues. A full scan builds artwork for the selected layout. Opening another layout fills its own sizes on demand.

The card's `.local/covers/xx/` directories hold raw, display-sized RGB565 sleeves. The binary `covers.idx` records keys, dimensions, album lookups, checksums and missing images. The packed `covers.thm` contains V1 list thumbnails. Each 32-thumbnail block occupies 81 KiB at 36×36. The first 19 blocks can be preloaded, with a 4 MiB ceiling for the block cache. The player keeps up to ten additional sleeves and trims to four after five seconds. Writes to the new artwork cache reserve 512 MiB of free space. The older SQLite database remains available for metadata and existing thumbnails.

Set `player_tint_backdrop=1` in the `[screen]` section to replace the standard blur with a dithered gradient derived from the sleeve. Immersive keeps its frosted controls. The default is off.

Run the following from the same build directory. The first test creates a temporary 35-album library, restarts the player and checks recovery from corrupted artwork. The second checks portable keys, packed reads, checksums and RAM eviction.

```sh
python3 tools/test_cover_cache.py
gcc -g -Wall -fsanitize=address,undefined -no-pie -I. -Ilvgl \
    -DHOST_BUILD=1 -DLV_CONF_INCLUDE_SIMPLE=1 tests/test_artcache.c \
    src/gui/nowplaying/artcache.c -lpthread -o build_host/test_artcache
build_host/test_artcache
```

## Project files and documentation

- `morpthis-player/` — player sources, LVGL configuration, launcher and build system.
- `morpthis-packer/` — stock-image preparation, firmware packaging and validation scripts.
- `docs/collecting-logs.md` — which logs to send with a bug report, and how to take them.
- `docs/sgm31324-led-control.md` — driving the RGB status LED directly over I²C.
- `docs/apps.md` — the on-card app contract: layout, manifest, launch model and limits.
- `docs/app-sdk.md` — the SDK repository: toolchain, ABI, API surface and packaging. The player build needs its public headers: clone `morpthis-sdk` beside this repository or set `MORPTHIS_SDK`.
- `docs/apps-repo.md` — the apps repository: structure, CI, releases and contribution rules.
- `morpthis-player/tools/morpthis-bugreport.sh` — one-file diagnostic bundle, run on the device over ADB.
- `FEATURES.md` — detailed feature notes.
- `PATCHES.md` — device-porting and implementation notes.
- `LICENSE` — GNU General Public License, version 3. Third-party components retain their own licenses.

For bug reports, include the exact model, the firmware build/commit and relevant logs — see [Collecting logs for a bug report](docs/collecting-logs.md) for what to turn on and where the files are. Remove personal data and **never attach credentials**.

## Credits

This port exists because of the original **[Sonix Player](https://github.com/Jepl4r/sonix-player)** project. Almost everything in `sonix-player/` and `sonix-packer/` is that project's work, carried here and adapted; what this fork adds is the TempoTec V1 support and the documentation for it. The original is licensed under the GPL-3.0, and so is this fork.

- **[Jepl4r](https://github.com/Jepl4r)** — author and maintainer of Sonix Player, and the source of the player, the packer and the interface this port is built on.
- **[Tartarus6](https://github.com/Tartarus6)**, **[noisetta](https://github.com/noisetta)**, **[endgame47](https://github.com/endgame47)**, **[hkhrithik007](https://github.com/hkhrithik007)** — the people named in the original project's own "Special thanks" list.
- **[Hinatai](https://github.com/Hinatai)**, **[KrajzegaX](https://github.com/KrajzegaX)**, **[noemdespertis](https://github.com/noemdespertis)** and everyone else on the upstream [contributor list](https://github.com/Jepl4r/sonix-player/graphs/contributors), whose commits this fork inherits.
- The HiBy and TempoTec communities — the people who test, report, translate and explain both projects — who do the work no commit log shows.

Third-party components carried in the tree, or fetched by the build, keep their own authors and licences:

| component | used for |
|---|---|
| [LVGL](https://github.com/lvgl/lvgl) 9.6 | the whole interface |
| [dr_libs](https://github.com/mackron/dr_libs) by David Reid | FLAC and MP3 decoding |
| [stb](https://github.com/nothings/stb) by Sean Barrett | cover art and image read/write |
| [miniz](https://github.com/richgel999/miniz) (RAD Game Tools, Valve, Rich Geldreich) | inflate for covers |
| TJpgDec by ChaN | JPEG decoding on the target |
| [SQLite](https://sqlite.org) | the library index |
| [FreeType](https://freetype.org) | fonts at runtime |
| [libogg, libopus and opusfile](https://opus-codec.org) (Xiph.Org) | Opus playback |
| [WavPack](https://www.wavpack.com) by David Bryant | WavPack playback |
| [BlueALSA](https://github.com/arkq/bluez-alsa) by Arkadiusz Bokowy | Bluetooth audio in the HiBy overlay trees, inherited from upstream |
| the [Rockbox](https://rockbox.org) toolchain scripts in `sonix-player/rockboxdev/` | the MIPS cross-compiler |

The licence notice for each component sits with it in the source tree; [LICENSE](LICENSE) covers the project as a whole. The official TempoTec V1 firmware used as the base of a build is not part of this repository, and TempoTec, HiBy and the other vendors own their names and firmware.
