# Try Raven on goggles that run tinkerglass

This is the way we run `main` on our own Goggles 3. One Python tool, `host/raven_analog/tryout.py`,
does every step. It pushes the receiver as a **RAM try** on top of the tinkerglass you already
have installed:

- nothing is written to `/system`;
- your installed tinkerglass stays as it is;
- a reboot (or `tryout undo`) puts everything back.

## Before you start

- **DJI Goggles 3 on firmware 01.00.1600 only** (`ro.dji.build.version` = `10.00.67.17`). The
  Sparrow2 hook is built for that firmware. `doctor` checks this. Do not go on if it says no.
- **Your own goggles, no armed aircraft.** Analog mode switches off the O4 link while it runs.
- **tinkerglass is installed and gives root ADB.** With boot start on, ADB is there after every boot.
  If `adb devices` shows nothing, run `.\tg adb` (Windows) or `./tg adb` in the tinkerglass checkout.

### On the PC

| What | Why |
|---|---|
| Python 3.9+ and `pip install ziglang` | the tool itself, and building the Sparrow2 hook |
| git | cloning the two repositories |
| Node.js 24+ and pnpm (`npm install -g pnpm`) | the tinkerglass CLI (`tg`) |
| Android NDK r25+ | building the receiver daemon and the mod; set `ANDROID_NDK_HOME`, or install it with Android Studio's SDK Manager |
| adb (Android platform-tools) | talking to the goggles; on `PATH` or found in the Android SDK, or pass `--adb` |

Windows, Linux and macOS all work. Run the Python commands from Raven's `host/` folder.

## The short way

```
git clone https://github.com/raven-analog/raven.git
cd raven/host
pip install ziglang
python -m raven_analog.tryout doctor
python -m raven_analog.tryout go F4
```

Put your own channel in place of `F4`. `go` does these steps:

1. **doctor:** checks the PC and the goggles (firmware, root, tinkerglass).
2. **get:** clones upstream tinkerglass (`tinkerglass-org/tinkerglass`) into `../tinkerglass-raven`
   at the commit in [`tinkerglass/UPSTREAM`](../tinkerglass/UPSTREAM), applies our small core change
   ([`tinkerglass/core.patch`](../tinkerglass/core.patch)) and runs `pnpm install`. Pick another
   folder with `--tg <dir>` or `RAVEN_TG_DIR`. That folder belongs to the tool: `get` resets it.
3. **sync:** copies the mod shell ([`tinkerglass/twotoz_analog`](../tinkerglass/twotoz_analog)) and
   this checkout's receiver (daemon, decoder, Sparrow2 sources) into it, and builds the Sparrow2 hook,
   so you run exactly what you checked out.
4. **build:** runs `tg dev build`.
5. **push:** runs `tg dev push twotoz_analog --bundle=...`, the RAM try. Your other installed mods
   stay.
6. **start:** saves the channel and switches the goggles to analog. It then waits for the picture
   and tells you whether video is locked.

When it ends with `video locked`, the picture is on the goggles.

## Channels

```
python -m raven_analog.tryout channels         # the table: A B E F R L H, channels 1-8
python -m raven_analog.tryout channel R1       # switch now (live if analog is running)
python -m raven_analog.tryout channel 5740     # or a frequency in MHz
python -m raven_analog.tryout scan             # measure every channel, strongest first
python -m raven_analog.tryout scan --all       # also bands L and H
```

- **Channel names:** a band letter plus a number, case doesn't matter: `R5` = RaceBand 5 = 5806 MHz.
  `F4` = Fatshark 4 = 5800 MHz, `E1` = 5705 MHz.
- **Range:** the receiver tunes 5470 to 5969 MHz. The table shows the few channels outside that in
  brackets.
- **Memory:** the channel is saved on the goggles in the mod's `analog.conf`, so `start` and the
  on-goggle menu use it next time.
- **Scan:** lists the channels with the most power, then names the strongest one with a signal and
  gives the `channel` command to tune it.
- **TV standard:** `--std ntsc|pal|auto` on `start` or `channel` forces it. The default is `auto`.

On the goggles themselves the RAVEN menu does the same: press the 5D button in the analog view
for the quick menu (Channel, Band, Scan, Best signal, Top bar, Receiver, Goggles menu, Exit to
digital), or open the mod's entries in DJI's menu, which show the same RAVEN menu.

### Picture shape

Press 5D and open **Receiver > Aspect ratio**. Left and right change the saved setting.

- **Auto** starts in 4:3. After 30 fields with dark bars above and below a lit picture,
  it zooms the middle three quarters to fill the screen. A channel change resets detection.
- **4:3** keeps the full picture with black bars on the sides.
- **16:9** stretches the full picture to the panel. Use this for a widescreen camera that
  squeezes its image into the analog signal without bars.

Auto uses picture content. Dark scenes can fool it and a zoom can hide text in the bars.
Choose a fixed ratio to keep every camera overlay visible. The RAVEN menu stays full size.
Picture geometry is host-tested. On-goggles verification is pending.

## While it runs

```
python -m raven_analog.tryout status           # one line
python -m raven_analog.tryout status --watch   # every 2 s, Ctrl+C to stop
```

`status` shows the frequency, signal (dBm), line sync, fields per second, blocks per second, receiver
gain, demodulator, TV standard and request errors. Healthy values with a VTX on:

- sync 100 %
- about 60 fields/s
- about 470 blocks/s
- 0 errors

## Stop

```
python -m raven_analog.tryout stop    # back to O4 (digital); the mod stays in the menu
python -m raven_analog.tryout undo    # drop the RAM try completely (a reboot does the same)
```

## When something goes wrong

- **`doctor` shows `[!!]`:** each line says what to do. The firmware line is a hard stop.
- **`receiving, but no video on this channel`:** the receiver works, but there is no video on that
  channel. Check that the VTX is on, then run `scan` and switch with `channel`.
- **Picture stops, `status` shows 0 blocks/s:**
  - The Sparrow2 radio chip probably reset, and the daemon does not reload it yet.
  - Run `stop`, then `start`.
  - Please send us the log: `adb shell cat /dev/raven-analog/rk_analogd.log`.
- **`tg dev push` fails:** run `doctor` again, then `.\tg status` / `./tg status` in the tinkerglass
  checkout.
- **Antivirus blocks `adb.log` (Windows):** set `ANDROID_ADB_LOG_PATH=NUL` before running the tool.

To report a result, the output of `status` plus `rk_analogd.log` is enough.

## Updating

```
cd raven && git pull
cd host
python -m raven_analog.tryout go      # get + sync + build + push + start, on the saved channel
```

## What is where

Everything is in this repository (`raven-analog/raven`). The tool downloads upstream
tinkerglass, which provides the `tg` CLI and the goggles runtime.

| Where | What |
|---|---|
| `device/`, `s2/`, `third_party/opendji/sdr/` | the receiver: daemon `rk_analogd`, CVBS decoder, Sparrow2 hook |
| `tinkerglass/twotoz_analog/` | the mod shell: menu entries, the Raven UI, VIDEO0 viewer, Sparrow2 loader and stock recovery |
| `tinkerglass/core.patch` | two small tinkerglass core changes the viewer needs (`tg_ui_present_video`, and DJI's GUI blended with alpha 0 over VIDEO0) |
| `tinkerglass/UPSTREAM` | the tinkerglass commit the patch is for |
| `host/raven_analog/tryout.py` | the tool |

With the patch applied it is a modified version of tinkerglass (AGPL-3.0-or-later), not upstream
tinkerglass; see [`NOTICE`](../NOTICE).
