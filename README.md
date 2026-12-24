# Mp3PlayerStable (PSP + ARK-4/5)

A lightweight, stability-first background MP3 player kernel plugin for PSP.

## What's New (v1.1.2)
- **Proper kernel driver imports:** Switched from user-mode `sceAudio`/`scePower` stubs to `sceAudio_driver` and `scePower_driver` (with direct SRC stubs in [audio_driver.S](audio_driver.S)).
- **Lower kernel RAM usage:** Cut static `.bss` by **108 KB** (`MAX_TRACKS=2048`, `POOL_SIZE=64 KB`) while keeping full safe thread stacks (`64 KB` music / `16 KB` control).
- **Better startup logging:** `mp3play_log.txt` now appends across restarts (resets only above 16 KB) and logs kernel object UIDs (`ev`, `music`, `ctrl`, `cb`).
- **Automated Releases:** Pushing any `v*` tag now builds and publishes `mp3play_stable.prx` and `mp3play.ini` to GitHub Releases.
- **ARK-5 / PSP5 REMAKE note:** Added guidance for `PLUGINS.TXT` and duplicate plugin entries when both `SEPLUGINS/PLUGINS.TXT` and `ARK_01234/PLUGINS.TXT` exist.

## Features
- **No syscall hooks** — reads pad input and outputs audio directly without patching display, audio, or control calls.
- **Software MP3 decoder** (minimp3, CC0) — no `avcodec`/`audiocodec`/EDRAM conflicts with games.
- **Static memory only** — no `malloc` at runtime; skips broken files safely.
- **Double-buffered audio** with automatic fallback to a normal audio channel (0–7) if a game holds the SRC channel.
- **Persistent state** — remembers mode (`NORMAL` / `LOOP` / `SHUFFLE`), volume, and last track/position in `ms0:/seplugins/mp3play_state.ini`.
- **Clean top-left overlay** — one-line text showing song title and short status updates (`VOL`, `MODE`, `PLAY`/`PAUSE`, `LOCKED`, `END OF LIST`). Set `OVERLAY_SECONDS=0` to disable.
- Supports up to **2048 tracks** across subfolders (sorted A–Z).

## Install (ARK-4 / ARK-5)
1. Copy `mp3play_stable.prx` and `mp3play.ini` from **Releases** to `ms0:/SEPLUGINS/`.
2. Put `.mp3` files in `ms0:/MUSIC/` (subfolders supported).
3. Add to `ms0:/SEPLUGINS/PLUGINS.TXT` (or `ms0:/PSP/SAVEDATA/ARK_01234/PLUGINS.TXT` — **use only one**):
   ```text
   vsh, ms0:/SEPLUGINS/mp3play_stable.prx, on
   game, ms0:/SEPLUGINS/mp3play_stable.prx, on
   ```
   *(Add `pops, ...` for PS1 games, or use `always, ...` for everything. ARK-5 ignores legacy `vsh.txt`/`game.txt`.)*
4. Restart the PSP.

> **PSP5 REMAKE tip:** If plugins appear **doubled** in **Settings → Plugins**, both `ms0:/SEPLUGINS/PLUGINS.TXT` and `ms0:/PSP/SAVEDATA/ARK_01234/PLUGINS.TXT` exist. Enable both copies, or remove the duplicate file.

## Controls
Default combinations (customizable in `mp3play.ini`):

| Buttons | Action |
|---|---|
| `NOTE + CIRCLE` | Play / Pause |
| `NOTE + R_TRIGGER` | Next track |
| `NOTE + L_TRIGGER` | Previous track |
| `NOTE + UP / DOWN` | Volume up / down |
| `NOTE + SQUARE` | Mode: `NORMAL` / `LOOP` / `SHUFFLE` |
| `NOTE + TRIANGLE` | Show song title |
| `NOTE + SELECT` | Lock / unlock controls |

## Troubleshooting
- Set `LOG=1` in `mp3play.ini` and check `ms0:/seplugins/mp3play_log.txt`.
- Remove any other music plugins before testing.
- After major updates, delete `ms0:/seplugins/mp3play_state.ini` once to start with a fresh state file.
- If a game feels slow, try `PRIORITY=0x30` in `mp3play.ini` or 128 kbps MP3s.

## Known Limitations
- **MP3 only.** Displayed title is the filename (ID3v2 tags are skipped).
- Button combos are not blocked from the game/launcher. In **PSP5 REMAKE**, disable **Settings → Customize → Button Shortcuts → Screenshot Button** if `NOTE` takes screenshots.
- The fallback audio channel (`AUDIO ALT`) runs at 44.1 kHz, so 48 kHz / 22.05 kHz files may play slightly fast/slow while active.

## Building
Push to `main` (or push a `v*` tag for a GitHub Release). GitHub Actions compiles `mp3play_stable.prx` automatically with `pspdev/pspdev:latest`.

minimp3 license: CC0 (public domain).
