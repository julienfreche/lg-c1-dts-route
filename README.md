# dts_route: DTS-HD MA, DTS:X and DTS from HDMI to eARC on the LG C1

A kernel module for the **LG OLED C1, firmware 03.53.45** (webOS 6, kernel `4.4.84-229.kcl4tv.6`). It passes DTS from an
HDMI source (a Kodi box, a player) unchanged to an eARC receiver:
- **DTS-HD MA and DTS:X** as raw HBR bursts, through the TV's own TrueHD bypass path;
- **plain DTS** as the 48 kHz bitstream, labelled compressed.

It picks the route for each stream by itself. It works together with
[lg-hdmi-dts](https://github.com/Mokto/lg-hdmi-dts), whose EDID and audio-service patches stay in use, and replaces
that project's kmsg watcher for DTS.

> **Status: experimental, TV-tested.** On a C1 (OLED55C1PUB, 03.53.45) with one eARC receiver that decodes DTS-HD
> (2026-12-08, in the per-stream mode): DTS-HD MA 5.1 and DTS:X 7.1 passed as HBR and played losslessly (27 DTS-HD
> starts, no worker abort or error); plain DTS played with the compressed label; Dolby (TrueHD Atmos, DD+, AC-3) and
> PCM were untouched. Other receivers are untested. Any other firmware is refused at load time. The module patches the
> running kernel; a reboot always removes it. Use at your own risk.

## Requirements

- LG OLED C1, firmware **03.53.45** exactly (`insmod … dry=1` tells you, and writes nothing).
- Root (webOS Homebrew) and [lg-hdmi-dts](https://github.com/Mokto/lg-hdmi-dts) installed, with your receiver advertising
  DTS and DTS-HD (`lg-hdmi-dts.py status` shows `hdmi1_dts=True hdmi1_dtshd=True`).
- The source sends DTS / DTS-HD as passthrough (e.g. Kodi: DTS and DTS-HD passthrough on). The source is on HDMI 1
  (`port=3`; set `port` for another input).
- Neither `earc_hold.ko` nor `earc_route.ko` loaded: they use the same sites, and dts_route refuses to load next to them.

## Install and use (manual, until the boot integration exists)

On a Mac or Linux machine with clang: `make -C kmod` (or `sh kmod/build.sh --no-check`; the output goes to `build/`).
Then copy to the TV:

```sh
ssh root@TV mkdir -p /tmp/dts_route/tv
scp -O build/dts_route.ko root@TV:/tmp/dts_route/
scp -O tv/dts_route_tv.sh tv/patches_only.py root@TV:/tmp/dts_route/tv/
```

On the TV (H = `sh /tmp/dts_route/tv/dts_route_tv.sh`):

| Step | Command | What it does |
|---|---|---|
| once | `H prep`, then `reboot`, then copy again (`/tmp` is RAM) | lg-hdmi-dts's service off and its boot start disabled, so its watcher does not run |
| each boot | `H start` | lg-hdmi-dts's patches **without** its watcher (a transient unit), then `insmod dts_route.ko dry=1` (checks only), then `insmod` (armed, `enabled=0`) |
| | `H on` | `enabled=1`: DTS-HD and plain DTS, chosen per stream |
| | `H status` | parameters, `route` (0 none, 1 DTS-HD, 2 core), start counters, the last dmesg lines |
| | `H on hd` | DTS-HD only (plain DTS is left alone) |
| | `H off` | `enabled=0`: every hook passes through |
| back to stock | `H undo`, then `reboot` | lg-hdmi-dts re-enabled; the module is gone after the reboot (it cannot be unloaded) |

## What it does

Five BRK hooks, all inert unless `enabled=1` (details and evidence: [docs/DESIGN.md](docs/DESIGN.md)):

| Hook | Site | Action |
|---|---|---|
| A1 | `decoder_hdmi_audiomode_get+0x40` | HDMI type 202 @ 192 kHz → 0x3f8 (UNKNOWN_MAT): userspace runs the stock TrueHD/HBR flow; type 4 @ 48 kHz → PCM; a short "lead" after PCM to get past lg-hdmi-dts's ahdmi deferral |
| A2 | `decoder_config+0x638` | the same on the decoder's own reading (DSP gets the raw HBR mode) |
| B1 | `sndout_earc_output_type+0` | DTS-HD: libumi's `ct 1 mo 1` (PCM, mixing) becomes `ct 6 mo 0`, so the bypass stays; core: ct 1 → 2 |
| C1 | `MIXED_IP_AUDIO_SetEarcOutputFormat+0` | core: eARC label compressed (CS 06) |
| E1 | `AUDIO_SetIecOutEncodedType+0` | experiment, off by default |

A kernel thread sends lg-hdmi-dts's two DSP commands (HDMI_IN unblock, INCTRL start) through the `/proc/aaudio` cmd
files at each DTS-HD start. TrueHD, Dolby Digital (+), MAT and PCM are never translated.

## Parameters (`/sys/module/dts_route/parameters/`)

| rw | default | |
|---|---|---|
| `enabled` | 0 | runtime switch |
| `core` / `es_label` | 1 / 1 | plain DTS route / its compressed label (`on hd` sets both to 0) |
| `port` | 3 | HAL HDMI port (3 = HDMI 1) |
| `hra` | 0 | also route DTS-HD HRA (203); untested |
| `hd_lead_ms` | 450 | the lead after PCM (0 = off) |
| `b1_mo0` / `b1_hd_ct` | 1 / 6 | B1's DTS-HD rewrite |
| `fresh_ms` | 2000 | B1 / C1 act only this long after the newest DTS reading |
| `hd_hold_ms` / `e1_type` | 0 / 0 | experiments; keep 0 |
| `hold` | 0 | for an external Dolby-start helper: ignore libumi's st 2 / ct 1 writes (works with `enabled=0`) |
| `hz` / `debug` | 192000 / 1 | INCTRL rate; 0 quiet, 1 transitions, 2 every translated reading |

Read-only: `armed`, `worker`, `route`, `hd_starts`, `core_starts`, `hd_active`, `core_active`, `last_type`, `last_fs`,
and counters (`translations`, `b1_rewrites`, `c1_rewrites`, `leads`, `unblocks`, `starts`, `w_*`, `stale_drops`,
`b1_stale`, …). dmesg prefix `dts_route:`.

## Safety

- Every function is found by name and must have the measured size and instruction shape; every hooked word must be
  the stock word at the pinned address. Any mismatch refuses the load and says why in dmesg.
- `dry=1` runs every check, writes nothing and fails the load on purpose (`insmod: … Resource temporarily unavailable`
  is the expected result).
- No `rmmod` (break hooks on this kernel are not RCU-safe and the resume slots live in module text). Off =
  `enabled=0`; removal = reboot. A partial patch leaves the module loaded and inert (`armed=2`).

## Build and test (desk)

```sh
sh kmod/build.sh --no-check        # build/dts_route.ko (clang, no kernel tree)
python3 -m unittest discover test  # route-state host test: the module's own functions, compiled with stubs
sh kmod/build.sh                   # + offline checks into build/verify.txt; needs your own captures (below)
```

The offline checks compare the module against your own C1 03.53.45 captures in `$LGDTS` (default `~/.cache/lg-c1-dts`):
`kdump/kallsyms.txt` (live `/proc/kallsyms`), `kdump/aud_a60000.bin` (kernel text from `0xffffffc000a60000`) and
`stockko/btmtk_usb.ko`. These are LG's files and are not distributed here. They check: vermagic, module struct layout,
relocation types, that every import is exported, function sizes and shapes, and the hook words.

## Credits and licence

GPL-2.0-only (LICENSE). The BRK / shape machinery follows [Mokto/earc_route](https://github.com/Mokto/earc_route); the DSP
commands are those of [Mokto/lg-hdmi-dts](https://github.com/Mokto/lg-hdmi-dts)'s watcher;
[dts_restore_plus](https://github.com/josippapez/dts_restore_plus) and Glasshouse came before both. Details in NOTICE.
Not affiliated with LG Electronics or DTS, Inc.
