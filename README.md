<div align=center>

<img src="extras/banner.png" alt="Banner" width="40%">

</div>
<h1 align=center>Castle of Illusion — Nintendo Switch port</h1>

A wrapper/native port of the Android version of **Castle of Illusion** (Disney /
SEGA, v1.4.5). It loads the original game binary (`libViewer_GP.so`), provides a
minimal Android environment around it, and runs it natively
on the Switch.

### Install

You need, in `/switch/coi/` on your SD card:

1. **`coi_nx.nro`** — this port (build it, see below).
2. **`libViewer_GP.so`** and **`libfmodex.so`** extract from the APK at `lib/arm64-v8a/`.
3. **`main.154.com.disney.castleofillusion_goo.obb`**

```
/switch/coi/
├── coi_nx.nro
├── libViewer_GP.so
├── libfmodex.so
└── main.154.com.disney.castleofillusion_goo.obb
```

A `config.txt` is created on first run. Saves and `config.txt` live in
`/switch/coi/`.

> This will not work in applet/album mode Launch via a **title override**
> (hold R on an installed game) or a forwarder.

### How to build

You're going to need devkitA64 and the following devkitPro packages:

* `switch-mesa`
* `switch-libdrm_nouveau`

### config.txt

* `screen_width` / `screen_height` — render resolution; `-1` auto-picks
  1280×720 handheld / 1920×1080 docked.
* `unlock_fps` — `1` unlocks the framerate from 30 to 60 fps.
* `xbox_layout` — default `0` keeps the Nintendo face buttons. Set `xbox_layout 1`
  to swap A/B and X/Y, like the GTA: Chinatown Wars port: B (bottom) jumps and
  confirms in menus; A (right) throws apples and cancels in menus.
  Restart the game after changing `/switch/coi/config.txt`.
* `language` — `auto` follows the Switch system language; or force one with a
  2-letter code (`en`, `fr`, `de`, `es`, `it`, `ja`, …). Falls back to English
  if the game has no assets for it.

### Credits

* fgsfds for max_nx wrapper this is based on.
* TheOfficialFloW / Andy Nguyen for the original so-loader lineage.

### Support

If you enjoy my work and want to support me :

[![ko-fi](https://ko-fi.com/img/githubbutton_sm.svg)](https://ko-fi.com/D1D1P2MOG)

### Legal

No affiliation with Disney, SEGA, or Other Ocean. "Castle of Illusion" is a
trademark of its respective owners. No game assets or original program code are
included in this repository — you must provide your own legally-obtained copy.
Licensed under the MIT License unless noted otherwise.
### SaltyNX telemetry

FPS and render resolution are published to SaltyNX shared memory for compatible overlays. The port continues normally when SaltyNX is not running. This reports presentation timing and resolution; it does not change the game's frame cap.
The old wrapper FPS overlay and its `show_fps` setting have been removed. Existing config entries are ignored; use a SaltyNX-compatible overlay to view FPS.
