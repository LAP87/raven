# Goggles N3 port notes (`zv300`, fw `01.00.0900`)

**Status: investigation only.** `s2/profiles/n3_0900.json` is a skeleton with
`"status": "unported"`; `profiles complete n3_0900` exits 1, `profiles cfg` refuses, and
bringup must refuse it too. Nothing in this document has been run through Raven's build.
Every number below was read from a live N3 on `01.00.0900` (build `29024`) or from its
firmware dumps with the MIT-licensed [OpenDJI](https://github.com/LAP87/OpenDJI) tools
(`sdr/s2_ap_hook.c`, `findings/`). Raven's own measurements are all G3 `01.00.1600`.

## Why this is not a profile clone

| | Goggles 3 (`e3t_zv902`) | Goggles N3 (`e3t_zv300`) |
| --- | --- | --- |
| Firmware / build | `01.00.1600` / `38460` | `01.00.0900` / `29024` |
| Radio module | `wa521` | `za530_lite` |
| Live RXDFE chains | all four (`RXDFE0..3`) | **two** (`RXDFE2/3`) |
| `cp.img` | `509,312 B` | `411,200 B` |
| `l1c.img` | `644,736 B` | `547,616 B` |
| Stock I/Q dump destination | `0x731d8000` | `0x731d8000` |
| Quiet window used by Raven | `0x732f0000..0x733a3fff` (768 KiB) | **not quiet**; use `0x73340000..0x733bffff` (512 KiB) |

The AP side is a different firmware: every AP symbol and every L1C DTCM address moves.
The radio side is a different board: two receive chains instead of four, and a CP image
that is 96 KiB smaller. A profile file cannot bridge that; the CP kernel and the UI
plane need their own work.

## What the N3 already does

Not nothing — this is why a port is plausible at all:

- **Root ADB on `0900`** through the stock `dji_blackbox` log-export handler (session
  only; `01.00.1000` added a character whitelist). The same constraint would apply to
  an N3 Raven: no root, no port.
- **Live 15.36 MSPS I/Q** from `RXDFE2/3` through the L1C dump engine, and a 47-channel
  hardware scan.
- **FM-CVBS decode on the A55** with the decoder that Raven already vendors
  (`third_party/opendji/fm_cvbs_demod.h`): a real 5.8 GHz NTSC VTX at `-40..-45 dBm`
  produced an NTSC B/W `640×360` canvas on the N3. It tore and never locked colour
  because of the stock gain cycle, not because the decoder cannot run there.

So the missing half is exactly Raven's contribution: **combine before demodulation** and
**present on the native `VIDEO0` plane**. Both are unported on N3.

## Address map: G3 `1600` → N3 `0900`

| Item | G3 `01.00.1600` | N3 `01.00.0900` | Provenance |
| --- | --- | --- | --- |
| `STOCK_OMC_INIT` | `0x0000a625` | `0x00028781` | live |
| `AP_LOG` | `0x00006409` | `0x0000587d` | live |
| `KAL_TASK_CREATE` | `0x0001e3d1` | `0x00023391` | live |
| `VTASK_DELAY` | `0x00031809` | `0x0003a7d9` | live |
| `XTASK_GET_TICK` | `0x000350ed` | `0x0003f6e9` | live |
| `DEV_FIND_NAME` / `OPEN_ID` / `READ` / `WRITE` | `0xe311` / `0xe36d` / `0xe399` / `0xe425` | `0xe4cd` / `0xe529` / `0xe555` / `0xe5e1` | live |
| `L1C_DUMP_BASE_PTR` | `0x71202780` | `0x71201ddc` | live |
| `L1C_RXDFE_DUMP_CTL` | `0x71203634` | `0x71202e64` | live |
| `L1C_RF_CUR_NF` | `0x71248f7c` | `0x71238dac` | live |
| scan-state slots | `0x71286ab0..c8` (5 words) | `0x7125331c` / `24` / `28` (3 words) | live |
| LK tbb bypass | `0x6110bcc9 = 0x57` | same | live |
| CP entry | `0x0006e500` | **unknown** | — |
| L1C band-4 patch sites | `0x71047078..90`, `0x710493f4..940c` | **unknown** | — |
| UI auto-object (`libew_gls`) | build `38460` | `0x640c730` (`0900`) | static |
| `omc_slot` / fingerprint word | `0x898` / `0x894` (`0x0000a625`) | `0x890` / `0x88C` (`0x00028781`) | live |

The AP half of `s2/profiles/n3_0900.json` is complete: `profiles complete n3_0900` exits 0
and `profiles header n3_0900` emits the real N3 symbols, so the hook can be built. The
remaining `null`s are deliberate: the LK tbb boot bytes, the L1C scan-state stock words and
the band-4 stock words, so `profiles cfg` refuses and bringup stays blocked.

## Hard problem 1: two antennas, not four

QuadFusion is four-lane end to end: IQ8X4 records (four lanes packed per 64-bit beat),
`ant_mask = 0x0f`, `quad8_weights`/`quad8_iq`/`quad8_lanes`, and a CP budget of 28–36k
cycles per 1024 samples for the combine.

On the N3 radio only `RXDFE2/3` tick (`ant_mask = 0x0c`); `RXDFE0/1` stay idle. Three
ways forward, in order of how much they change:

1. **Two-lane kernel.** New record stride (IQ8X2), two-lane weights, half the MACs. The
   clean option, and the cheaper one: roughly half the CP budget, which leaves room for
   the AP phase step. Needs its own IQ8X2 capture check, because the record layout is
   what the packer produces, not something we choose.
2. **Run the four-lane kernel with lanes 2/3 zeroed.** Numerically fine, no benefit,
   same cycles as G3. Useful only as a bringup step to prove the pipeline on N3.
3. **Switch between the two chains** at subframe boundaries (the existing antenna-switch
   mechanism). Cheap on the CP, but it is diversity by selection, not the coherent
   combine this project is built around.

The CP budget on N3 is unmeasured. G3 numbers do not transfer: different `cp.img`,
different link map, and (probably) the same M7 clock.

## Hard problem 2: the CP image is G3-linked

`RK_CP_ENTRY 0x0006e500`, the mailbox at `0x611ff000`, the two output slots at
`0x611f0000`, the private stack page at `0x611fe000` and the MPU regions 13–15 are all
fixed by `s2/rk_cp_fusion.ld` and verified against the G3 `cp.img`. On the N3:

- the entry point has to come out of the N3 `cp_bllk` (OpenDJI has plaintext CP dumps and
  the loader map: `0x70000000` CP load address, global alias of `0x200xxxxx`);
- the mailbox page and the output slots must be re-verified: they are "free" on G3 because
  stock's CP does not use them, which is a property of that build;
- the linker script needs its own memory map, and the job ABI (`struct rk_cp_job`, 56 B)
  must land where the AP hook expects it.

Until that exists, an N3 build can only run the AP half (hook + phase), which is exactly
what OpenDJI already does.

## Hard problem 3: the quiet window moves

Raven's ring is `0x732f0000..0x733a3fff` (six 1 ms subframes at 10 MHz). On N3 `0900`
that range is **not** quiet: the AP partitions the 4 MiB SHARERAM aperture itself
(`CPIOT 0x73000000+512K`, `SHARERAM 0x73100000+1M`, `HARQRAM0 0x73200000+1M`,
`HARQRAM1 0x73300000+1M`), stock L1C keeps two live I/Q blocks in HARQRAM0
(`0x73200000`, `0x73280000`), and two independent code paths bound stock's own pool at
`0x73340000`.

OpenDJI shipped a 1.875 MiB ring at `0x731d8000` and had to move it: stock's DMA
overwrote the middle of every capture. The only 512 KiB no stock image addresses is
`0x73340000..0x733bffff` — four subframes plus a 32 KiB frame buffer, and the largest
whole-subframe ring that still leaves a buffer inside the window. An N3 port must adopt
that window (or redo the analysis); copying the G3 constant would corrupt captures in a
way that looks like bad RF.

## Suggested order

Each step has a stop criterion; do not continue past a failed one.

1. **AP hook on N3 `0900`.** The profile is complete enough to build it. `s2build` still
   hardcodes `g3_1600`, so that flag has to come first. Stop: `CMD_INFO` answers, tune
   locks, `RXDFE` status words read back.
2. **L1C runtime config.** Dump base, dump control, scan slots are known; stock scan-state
   words are not (they are `null` in the profile). Stop: one continuous subframe, no
   overrun, `CMD_RESTORE_DIGITAL` puts stock back.
3. **Quiet window.** Adopt `0x73340000..0x733bffff`. Stop: 60 s with the cache on and no
   stock overwrite.
4. **Two-lane fusion on the CP.** The kernel side exists (`RK_QUAD_LANES=2`, see
   [CP-LANES](CP-LANES.md)); the N3 entry point and link map do not. Stop: CP job under the
   per-subframe budget with a real VTX, picture on the canvas.
5. **Native presentation.** `ANALOG` in the N3 `libew_gls` menu (`0900` auto-object
   `0x640c730`) and the `VIDEO0` plane on `zv300`. Stop: analog under the DJI OSD, stock
   digital restored on exit.
6. **Band 4 expansion.** Unknown L1C band table on N3; without it the receiver tunes
   `5725–5874 MHz` only.

## Measured, but not in the profile yet

Two things are live-verified on N3 `0900` and deliberately left out of the JSON, because
the profile format wants a value at *every* site before it will touch anything:

- **LK tbb redirect.** `mb 0x6110bcc9 0x57` plus the data-partition tbb entries
  (`r5` in `{2,3,4,5,6,8,9}`) to `0x06`, the same sequence the G3 profile carries. The
  `tbb_ap_byte`/`tbb_ap_noj` pair is already in the profile; the seven boot bytes are not,
  because nobody has re-read them from an N3 `0900` boot image in this repo.
- **Band 4 expansion.** Check word `0x71047E3C == 0x0a8009eb`; eight patch sites at
  `0x71047E30`, `0x71047E3C`, `0x71047E40`, `0x71047E48`, `0x7104B054`, `0x7104B058`,
  `0x7104B064`, `0x7104B068`, with the values `0x00000000`, `0x0ADF08EC`, `0x00537924`,
  `0x00000000`, `0x00000888`, `0x000008EC`, `0x00000064`, `0x000001F4`. The *stock* words
  at those seven other sites have not been captured, and `band4_stock()` is what stops a
  patch from landing on the wrong build. Without it, the receiver tunes `5725–5874 MHz`
  only, which is the honest default.

## What is not verified

- No N3 build of the hook or the CP image has been produced here.
- The two-chain claim is measured on one N3 unit with `za530_lite`; another module variant
  could behave differently.
- The `0900` constraint is a root constraint, not an analog one: nothing above says
  anything about `1000+`.

## Credit

Numbers and tooling: OpenDJI (MIT), `sdr/s2_ap_hook.c` `TARGET_N3_0900` and the `findings/`
tree. No code was copied into this repository; the CVBS decoder that already runs on N3
is the same MIT file vendored under `third_party/opendji/`.
