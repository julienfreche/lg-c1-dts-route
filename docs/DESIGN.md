# dts_route design notes

LG OLED C1, firmware 03.53.45, kernel `4.4.84-229.kcl4tv.6` (aarch64). Everything here was read from a live kernel
dump of that firmware (disassembly, rodata strings) and from TV kernel logs. LG's files are not part of this repository.
**V** = verified (disassembly or a quoted log line); **I** = inferred.

Test runs named below (2026-12-05 to 2026-12-07, one C1 with an eARC receiver that reports the stream type it gets):
**s4** = a plain DTS start; **5b / 5c / 5d** = DTS-HD MA starts on 2026-12-05 that failed (section 5); **12-07** = the
first lossless MA / DTS:X run and the plain DTS failure that led to section 6.

## 1. Approach: translate low

The C1 has no DTS decoder and the stock firmware drops DTS from HDMI. lg-hdmi-dts makes the TV advertise DTS and
DTS-HD to the source (EDID) and, from a kmsg watcher, forces the HDMI type and sends DSP commands. dts_route does the
routing inside the kernel instead, synchronously with LG's own readers:

- The HDMI HAL reports DTS-HD as type **202** at 192 kHz. dts_route reports it to LG's two kernel readers as
  **0x3f8 (UNKNOWN_MAT)**. Userspace then reads AHDMI code 0x15 and runs its stock TrueHD/HBR flow: MAT decoder, HDMI_IN
  in raw HBR mode (DSP param 0x23), eARC output type 6, and the `eren1` bypass to the eARC IEC output. The raw DTS-HD
  bursts reach the receiver untouched.
- Plain DTS (type **4** at 48 kHz) is reported as **PCM (2)**: the PCM bypass, with the eARC channel status labelled
  compressed (CS 06) so the receiver decodes it as DTS.
- A worker adds the two DSP commands that TrueHD gets from its own MAT detection: the HDMI_IN drop-flag unblock and
  the INCTRL start.

The alternative, hooking the output path and fighting the stock AC-3 decoder that userspace opens for DTS, needed many
writes into LG state and was rejected.

## 2. Sites (V)

| Hook | Symbol + offset | VA | Stock word | Reads / writes |
|---|---|---|---|---|
| A1 | `decoder_hdmi_audiomode_get+0x40` | ffffffc000b46ef0 | `b9409fe1` (`ldr w1,[sp,#0x9c]`) | port x22, type `[sp+0x9c]`, Fs `[sp+0xa0]` (Hz) |
| A2 | `decoder_config+0x638` | ffffffc000b4b070 | `b94133e2` | port x28 (not `[sp+0x128]`: GetAudioInfo overwrites it), type `[sp+0x12c]`, Fs `[sp+0x130]` |
| B1 | `sndout_earc_output_type+0` | ffffffc000b53f50 | `d10203ff` | request at x1: st +0x48, ct +0x50, cn +0x58, sr +0x60, mo +0x68 |
| C1 | `MIXED_IP_AUDIO_SetEarcOutputFormat+0` | ffffffc000b5ff10 | `a9be7bfd` | w0 = eARC format (0 PCM, 1 ES) |
| E1 | `AUDIO_SetIecOutEncodedType+0` | ffffffc000b172c0 | `a9bd7bfd` | w0 output, w1 encoded type (off by default, section 5.5) |

Each function is found by kallsyms name and must have the measured size and shape (`kmod/sites.h`). Each hooked word
must be the stock word at the pinned address, or the load is refused. earc_route's five hooked functions are
shape-checked too, so a loaded earc_route or earc_hold makes dts_route refuse. Patching goes through
`aarch64_insn_patch_text`. There is no exit function (4.4's `brk_handler` walks hooks outside RCU and the resume slots
live in module text): off = `enabled=0`, removal = reboot.

## 3. Hooks and worker

| Hook | Condition | Action |
|---|---|---|
| A1 | port = `port`; 202 (203 with `hra=1`) @ 192000 | type := 0x3f8; DTS-HD route; wake W |
| A1 | `core=1`; 4 @ 48000 | type := 2; core route |
| A1 lead | last type reported on the port was PCM, no DTS-HD route yet, reading < `hd_lead_ms` after the NO_AUDIO / DTS-HD run began | type := 1 (NO_AUDIO), section 5.3 |
| A2 | same tests (any port: a decoder for another port ends the route) | same translation, so the DSP gets param 0x23 |
| B1 | st 2, DTS-HD fresh, ct 1/2 (or ct 6 with mo ≠ 0) | ct := `b1_hd_ct` (6), mo := 0 (`b1_mo0`), section 5.2 |
| B1 | st 2, core fresh, ct 1 | ct := 2 |
| B1 | `hold` set (an external Dolby-start helper), st 2, ct 1 | the handler returns 0 without running (works with `enabled=0`) |
| C1 | core fresh, `es_label=1`, w0 0 | w0 := 1 (compressed label) |

"Fresh" = the newest DTS reading is less than `fresh_ms` (2000) old. A1 is polled 13-20 times a second during playback
(V), so this only matters when the source changes with no reading at all (HDMI → TV app).

Worker W (kernel thread): 150 ms after a DTS-HD start, then every 200 ms for up to 3 s. It reads
`/proc/aaudio/module/HDMI_IN_0/status` and `INCTRL_11/status` and writes:
- `0x43040008 1 0x100` to `dsp0/HDMI_IN_0/cmd` when HDMI_IN is in state 2 on the port with drop flag 2;
- `0x52040004 <hz>`, `0x53030004 0`, `0x10010000` to `dsp1/INCTRL_11/cmd` when INCTRL has input 0x100 in state 1 or 3;
- only `0x53030004 0` when it is in state 2 and muted.

It stops when both are running. Before every command it re-checks that the route it was started for is still current.

## 4. Route state and races

The route (none / DTS-HD / core) is one 64-bit word, `(ticket << 32) | kind`. Every A1 / A2 reading takes a ticket when
its hook runs and publishes only if no later ticket has published (lock-free LL/SC loop), so an older reading never
overwrites a newer verdict (`stale_drops`). A2 runs before the output connect, so a non-DTS decoder ends the route
before B1 sees the new output's write. `enabled=0` mid-stream ends the route at W's next poll. The host test drives
all of this, plus a pthread stress run of the publish loop.

## 5. What the TV does and why the module looks like this

### 5.1 How the C1 picks the eARC output (V)

`sndout_earc_output_type` range-checks the five fields, stores them, and reconnects only if one of them changed.
`sndout_connect_output` asks `_select_earc_use_encoded_output(dec, ct, mo)` for the encoded type E:
- **mo ≠ 0 → `_convert_earc_codec_type(ct)`**, which is never 5. For ct 6 that is 6: the TV's own **MAT encoder on the
  mixer** (`mas0`).
- mo 0: a per-codec sink-capability check. For the MAT decoder with ct 6 this gives **5 = BYPASS** on device `eren1`,
  fed by HDMI_IN's bypass.

Only BYPASS carries the source's bursts. The output device is chosen **before** `AUDIO_SetIecOutEncodedType` is called.

### 5.2 libumi's mixing write (V, 5b / 5c)

The kernel route delivered DTS-HD to the receiver through BYPASS. Then, 1.52-1.57 s after `decoder_start`, LG's libumi
wrote `st 2, ct 1, cn 0, sr 0, mo 1` (for TrueHD it writes `ct 6 mo 0` within 0.2 s). mo 1 switched the output to the
MAT encoder, and the receiver got the TV's own MAT-PCM (silence) instead. B1 now turns that write into `ct 6 mo 0`,
which equals the stored state, so the handler does not reconnect at all. (dts_restore_plus clears the same field at the
same site for its app route, and on a C4 its users restored DTS:X with `mo 0` alone.)

### 5.3 lg-hdmi-dts's ahdmi deferral and the lead (V, 5b phase 1 / 5d)

lg-hdmi-dts patches `libelement-audio-ahdmi.so` so that a PCM → NO_AUDIO edge is held back for up to ~6 polls (~300 ms).
This is what keeps the PCM decoder alive across plain DTS. A 0x15 reading inside that window reaches userspace as a
direct PCM → 0x15 change, and userspace opens no decoder for it (2 of 2 cases). The other 2 cases, which came after the
window, reopened the decoder. So after a PCM report, A1 reports DTS-HD as NO_AUDIO for `hd_lead_ms` (450 ms). This costs
up to 450 ms on a start from PCM; there is no lead after 0x3f8, TrueHD or other Dolby types (no deferral then).

### 5.4 Link resets (V for the pattern)

On source format changes the HAL resets the HDMI link (`Link Reset [AUDIO]+[DATAPATH]`), and a new type change follows
0.8-1.1 s later. This happens for TrueHD, AC-3 and PCM stops too. The stock flow rides it out (NO_AUDIO → decoder close →
new reading → reopen), and so does dts_route: the route ends at NO_AUDIO and restarts at the next 202 reading.
`hd_hold_ms` (keep the route through NO_AUDIO) must stay 0, because the close / reopen is what rebuilds the bypass.

### 5.5 E1 is harmful (V, 5c)

Forcing the IEC encoded type to 5 at `AUDIO_SetIecOutEncodedType` comes after the device choice. On a `mas0` connect it
leaves the IEC encoder with no source: the output stops. `e1_type` defaults to 0 (off).

### 5.6 Open: plain DTS right after TrueHD

dts_restore_plus issue #48 (C1): after MAT, the MS12 PCM renderer (PCMREN_P0, metadata type 3) can scale PCM-labelled
IEC bursts into noise. dts_route's core route is PCM inside the TV with a compressed label outside. It has not been
played straight after TrueHD yet.

## 6. One mode for every DTS title (2026-12-07)

What the HAL reports at the start of each format (V, dmesg):

| Source | HAL readings | Route |
|---|---|---|
| DTS-HD MA, DTS:X | 2 @ 192 kHz for 30-60 ms, then **202 @ 192 kHz**; after a link reset 202 again | DTS-HD |
| plain DTS | **3 (AC-3) @ 48 kHz for ~1.3 s**, link resets, then **4 @ 48 kHz** | core |
| TrueHD / DD+ / AC-3 / PCM / stop | 16 / 14-15 / 3 / 2 / 1 | none |

The classes never overlap: no log shows a 4 in a DTS-HD start or a 202 in a core start, and Fs separates them anyway.
With `core=1` every reading lands on exactly one branch, so the route follows the title with no manual switch. Before
this, `core` defaulted to 0. Plain DTS then reached userspace as type 4, which this TV has no path for, so nothing played
(12-07). Since then `core=1 es_label=1` are the defaults, and `route` / `hd_starts` / `core_starts` show what each title
got.

Interactions (host-tested; the core start itself is V from s4):
- plain DTS → DTS-HD: core is reported as PCM, so the lead applies (userspace last saw PCM).
- DTS-HD → plain DTS: the route ends at NO_AUDIO. The transient AC-3 reading opens an AC-3 decoder, then the 4 gives
  the PCM decoder, B1 ct 2 and the C1 label.
- Dolby never matches; C1 acts only while core is fresh.
- Pause / seek: if bursts keep flowing, the route is unchanged; a link reset restarts it with no lead.
- DTS at 44.1 / 96 / 192 kHz, 202 at 48 kHz or Fs 0, and 203 without `hra=1` never take a route.

Known cost: the transient AC-3 reading at a plain DTS start makes the receiver start AC-3 first (~3 s to DTS on the
test receiver). A1 cannot tell it from real AC-3.

## 7. Status and open points

- **TV run, 2026-12-08** (OLED55C1PUB, 03.53.45, the per-stream defaults of section 6, `enabled=1` by hand):
  - DTS-HD MA 5.1 and DTS:X 7.1 (two films, starts from the menu, cold starts mid-film, seeks) were reported as
    `A1 port 3 type 202 Fs 192000 -> 1016` and passed as HBR; the receiver decoded them losslessly. Counters at the end:
    `hd_starts 27`, `b1_rewrites 17` (libumi's `mo 1` write absorbed each time), W running after 2 rounds in every
    logged start, `w_aborts 0`, `w_errors 0`, `stale_drops 0`, `b1_stale 0`.
  - Plain DTS: `DTS core start … es_label 1`, `B1 ct 1 -> 2`, `c1_rewrites 1`; the receiver got channel status CS 06
    (compressed) and decoded DTS.
  - TrueHD Atmos, DD+, AC-3, PCM from a TV app and from the source's menu: untouched, sound.
  - `undo` + reboot gave back the previous setup.
- Tested on one TV, one firmware and one receiver. Other receivers, and other C1 firmware (the load refuses), are open.
- Open: section 5.6 (plain DTS straight after TrueHD); DTS-HD HRA (203, `hra=1`, untested); 44.1 kHz DTS.
- Not done here: loading at boot. That belongs in lg-hdmi-dts's boot hook, in place of its watcher.
