# Mp3PlayerStable (PSP 3000 + ARK)

A background MP3 player plugin for the PSP, written from scratch with **stability** as the first priority.

## Why this exists
Inspired by [MP3PlayerPlugin on GameBrew](https://www.gamebrew.org/wiki/MP3PlayerPlugin_PSP). That plugin is outdated and has bugs, so this project is a clean rewrite focused on stability, low memory use and not crashing games.

## What makes it different
- No hooks on display, audio or controls. The plugin only reads the pad and plays audio itself.
- All memory is static (about 270 KB of buffers inside the plugin image). No `malloc`, and nothing is taken from the game's memory.
- Software MP3 decoder (minimp3), so it never depends on `avcodec`/`audiocodec`/EDRAM, which are the usual source of conflicts with games.
- Double-buffered audio output: new samples go into one buffer while the hardware is still reading the other, so audio does not crackle.
- Supports up to **4096 tracks**. Subfolders are scanned and the list is sorted A-Z.
- The last listening mode (NORMAL / LOOP / SHUFFLE), the volume set with NOTE + UP / DOWN and, while `RESUME_LAST=1`, the last track with its position are saved to `ms0:/seplugins/mp3play_state.ini` and restored on the next session, so every game or XMB start continues with the same settings. Delete that file to fall back to `MODE=` / `VOLUME=` in the ini.
- `STOP_AT_END=1` (the default) makes NORMAL and SHUFFLE stop after the last track instead of wrapping straight into the first one. The list rewinds to the top, so pressing NOTE + CIRCLE starts the first track again (no second press needed). Set `STOP_AT_END=0` for the old endless wrap-around. LOOP is not affected because it repeats the current track.
- The audio channel is released on pause or sleep. Games that stream their own music (Midnight Club, The Warriors, Obscure) hold the single hardware SRC channel for the whole session, so the plugin falls back to a free normal audio channel (0-7) instead of staying silent.
- Broken or unusual files are skipped without killing the plugin.
- Overlay is one line of small white text with a hard black shadow (no box) in the top-left corner. It is checked about every 1 ms through the uncached VRAM alias and repainted immediately when the game erases it or switches framebuffers. It can be turned off completely (`OVERLAY_SECONDS=0`).
- Pressing a button briefly replaces that line (~1.5 s) with the result: `VOL 60`, `MODE LOOP`, `PLAY`/`PAUSE`, `LOCKED`/`UNLOCKED`, then it goes back to the song title. Every status uses a tiny static buffer: no allocation and no extra work on the audio path.

## Default controls
Hold **NOTE** (the sound button next to the screen) and press:

| Combination | Action |
|---|---|
| NOTE + CIRCLE | Play / Pause |
| NOTE + R_TRIGGER | Next track |
| NOTE + L_TRIGGER | Previous track |
| NOTE + UP / DOWN | Volume up / down |
| NOTE + SQUARE | Change mode: NORMAL, LOOP, SHUFFLE |
| NOTE + TRIANGLE | Show the song title again |
| NOTE + SELECT | Lock / unlock controls |

Everything can be changed in `mp3play.ini`. `SHUFFLE` is the displayed name; the old `RANDOM` value is still accepted in the config file. The last mode chosen with NOTE + SQUARE is remembered across sessions, so `MODE=` in the ini only applies when no saved state exists (or after deleting `mp3play_state.ini`).

When **PSP5 REMAKE** is used as the ARK-5 custom launcher, pressing NOTE also makes the launcher save a screenshot (its own shortcut). The music combinations still work there; see *Known limitations*. In the patched PSP5 REMAKE build, turn off **Settings → Customize → Button Shortcuts → Screenshot Button** to stop launcher screenshots while still using NOTE for music.

In SHUFFLE, pressing PLAY opens a **random** track instead of the first file in the folder; the whole folder is shuffled and every track plays once per round. Switching to SHUFFLE in the middle of a song keeps that song playing and shuffles the rest. The saved track position (`RESUME_LAST`) is not used in SHUFFLE, because it belongs to the old order.

## How to build (nothing to install on your PC)
1. Create an account on github.com and click **New repository** (private is fine).
2. Upload **everything** in this folder to that repository. Make sure the `.github` folder is included.
3. Open the **Actions** tab. The build starts by itself (about 1 minute).
4. When it finishes, open the run and download **Artifacts > mp3play_stable**.
5. If the build fails, open `build.log` or copy the error message and send it to me.

## How to install (ARK-5, including the PSP5 REMAKE custom launcher)
1. Copy `mp3play_stable.prx` and `mp3play.ini` to `ms0:/seplugins/`.
2. Put your music in `ms0:/MUSIC` (subfolders are allowed).
3. Add these two lines to `ms0:/SEPLUGINS/PLUGINS.TXT` (create the file if it does not exist):
   ```
   vsh, ms0:/SEPLUGINS/mp3play_stable.prx, on
   game, ms0:/SEPLUGINS/mp3play_stable.prx, on
   ```
   - `vsh` loads the plugin in the XMB.
   - `game` loads it in PSP/ISO games, homebrew apps, **and the PSP5 REMAKE custom launcher** (the launcher runs as a homebrew app). This is why both lines are needed: `vsh` alone only works in the XMB, not in the launcher or in games started from it.
   - **Do not use `game.txt` / `vsh.txt`**: ARK-5 ignores them. If you already put the plugin there, either add the `PLUGINS.TXT` lines above or use ARK's one-time **Import Classic Plugins** option, which converts the old files into `PLUGINS.TXT`.
   - `PLUGINS.TXT` is also read from the ARK folder (`ms0:/PSP/SAVEDATA/ARK_01234/PLUGINS.TXT`) if your setup keeps it there. Either location works; PSP5 REMAKE's **Settings > Plugins** reads and toggles the same entries.
   - To also use the player in PS1/POPS games, add a third line with `pops, ms0:/SEPLUGINS/mp3play_stable.prx, on` (or use `all, ...` instead of the `vsh` + `game` pair).
4. Restart the PSP or launch the game. In PSP5 REMAKE, **Settings > Plugins** should list `mp3play_stable.prx` as on.

**Testing advice:** remove any old music plugin lines from `PLUGINS.TXT` (and from legacy `game.txt` / `vsh.txt`), then start with the two lines above. Never run two music plugins at the same time.

**After updating the plugin, delete `ms0:/seplugins/mp3play_state.ini` once.** The old file was written by the previous version and is still read, but starting from a fresh one guarantees the new keys (`VOL=`, `STOP_AT_END` behaviour) are written in the current format. If a state file cannot be read at startup (Memory Stick still busy), the plugin now retries for a few seconds and then **keeps the old file untouched** instead of overwriting it with defaults.

## If something goes wrong
- Set `LOG=1` in `mp3play.ini`, reproduce the problem, then send `ms0:/seplugins/mp3play_log.txt`. The log starts with the build date and time, logs what was read from the state file at startup (`state: mode=... vol=...`) and, when the state can be written, `state saved: mode=... vol=...`. If neither line appears, the state file could not be read or written and `state save failed 0x........` shows the error code.
- Tell me which game it was and when it crashed (loading, pressing a button, changing track, sleep).
- If a game feels slow, try `PRIORITY=0x30` or lower-bitrate files (128 kbps).

## Known limitations
- MP3 only. ID3v2 tags are skipped; the title shown is the file name.
- Button combinations are still seen by the game (the plugin does not filter input). Pick combinations that include NOTE to avoid conflicts.
- In the PSP5 REMAKE launcher, NOTE is its screenshot shortcut, so pressing a NOTE combination there also saves a PNG in `PICTURE/PSP5` and shows a toast. The plugin still receives the combination and works normally. In the patched launcher, disable **Settings → Customize → Button Shortcuts → Screenshot Button** to turn those launcher screenshots off (the Control Center screenshot button still works). In games, NOTE does not trigger a launcher screenshot.
- The overlay is drawn into the framebuffer that is currently displayed and checked about every 1 ms. If a game is so busy that the plugin thread gets no CPU, the text can disappear for a few milliseconds before it is painted again. A 100% fix would require hooking `sceDisplaySetFrameBuf`.
- The fallback audio channel runs at a fixed 44.1 kHz, so 48 kHz / 22.05 kHz files play slightly fast or slow while it is active. Files at 44.1 kHz are exact. The overlay shows AUDIO ALT when the fallback is in use and AUDIO BUSY when no channel is free.
- The code has been tested on real hardware (audio OK). On some games the overlay may still need tuning.

minimp3 license: CC0 (public domain), downloaded during the build.
