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
| Live RXDFE chains | all four (`RXDFE0..3`) | **two** (`RXDFE2/3`) — the hardware has four, stock firmware clocks two |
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
| scan-state slots | `0x71286ab0..c8` (5 words) | `0x7125331c` / `24` / `28` (3 words): `0x00050402`, `0x0a000200`, `0x00010856` | live |
| LK tbb bypass | `0x6110bcc9 = 0x57`, seven boot bytes → `0x06` | same | live (both) |
| CP entry | `0x0006e500` | **unknown** | — |
| L1C band-4 patch sites | `0x71047078..90`, `0x710493f4..940c` | `0x71047E30..48`, `0x7104B054..68` | image |
| UI auto-object (`libew_gls`) | build `38460` | `0x640c730` (`0900`) | static |
| `omc_slot` / fingerprint word | `0x898` / `0x894` (`0x0000a625`) | `0x890` / `0x88C` (`0x00028781`) | live |

The AP half of `s2/profiles/n3_0900.json` is complete: `profiles complete n3_0900` exits 0
and `profiles header n3_0900` emits the real N3 symbols, so the hook can be built. The LK
boot bytes and the band-4 expansion (check word, the eight patch sites **and their stock
words**) are filled from the plaintext `l1c_bllk` image and the live bringup sequence. The
only remaining `null` is `l1c_runtime.stock`, so `profiles cfg` refuses and bringup stays
blocked — deliberately, because a hook that cannot be configured must not be pushed.

## Hard problem 1: four antennas, two live chains

QuadFusion is four-lane end to end: IQ8X4 records (four lanes packed per 64-bit beat),
`ant_mask = 0x0f`, `quad8_weights`/`quad8_iq`/`quad8_lanes`, and a CP budget of 28–36k
cycles per 1024 samples for the combine.

**The hardware has four antennas.** DJI's FCC antenna datasheet for this product (`ZV300`,
exhibit 7755384) lists `Ant0`–`Ant3`, all 5.8 GHz and all linear: `Ant0`/`Ant1` are the
right/left external omni (2.50 dBi), `Ant2`/`Ant3` are internal (4.00 dBi). DJI's own N3 page
says **2T4R**. So "two antennas" was our runtime observation, not the board.

**The firmware clocks two.** Only `RXDFE2/3` tick (`ant_mask = 0x0c`); `RXDFE0/1` sample
counters stay at 0. But all four blocks answer with the RFIC id (`0xc4680000`), all four have
fully programmed descriptor rings (`+0xa4`/`+0xac`: `0x71210e80`, `0x71212280`,
`0x71213680`, `0x71214a80` — the last two match the known-good rings), and only `+0xb4`
differs (`0, 0, 1, 1`). No single-bit enable exists in `0x5204xxxx` or the safe
`0x5200xxxx`/`0x5204xxxx` windows; `+0xb4` reads as a "running" status. The best lead is the
G3 precedent: the O4 search *computes* a receiver count (2 at `bw=5`) and a four-byte
call-site patch restores four chains — a code path in L1C, not a register. Confirming it
statically is blocked: the N3 `l1c.img` is an `IM*H` container whose generation key is not
public (all five public o-gs keys fail `plain_cksum`).

**The payoff is modest, and that changes the priority.** The measured pair correlation is
`0.685`, so ideal two-branch MRC over the live pair is only ≈ **+0.75 dB**; the +1.25 dB
"pair vs weaker single" is AGC, not diversity. Four chains would pay off as robustness with
decorrelated external omni branches in multipath or off-axis, not as a headline SNR gain.
Also, the DMA has two word lanes: a four-chain view is always a *sequence* of captures, so
four-chain coherent fusion needs the engine's four-chain (8-bit) format, not four captures.

**The record format is not settled for Raven's path.** Our own captures are inconsistent:
`ant_mask 0x0c` is unambiguously two int16 lanes (bytes 1/3/5/7 are the sign extension of
the byte before them, 100 % of samples), while `0x0f` gave a dead low pair in one capture and
int16-looking data in another. Those captures came from OpenDJI's one-shot `CMD_IQ_CAPTURE`
on our hook, not from Raven's ring/CP path, so they do not establish what Raven's pipeline
would read. What they do show is that a `0x0f` capture can look like IQ8X4 with the unclocked
pair at zero — exactly the format Raven's four-lane kernel expects. Settling it means running
Raven's own capture path on the N3, not writing a kernel from a one-shot.

The parity order is therefore:

1. **Enable the fourth chain** (the receiver-count patch above). Raven's four-lane kernel
   then runs unchanged, with only the N3 addresses from this profile.
2. **If that fails**, the smallest possible deviation is to let the existing kernel skip the
   dead pair — a lane mask, not a new kernel. Decide that after the port runs, not before.
3. **Selection between the two chains** (the existing antenna-switch mechanism) is a third
   option, but it is diversity by selection, not the coherent combine this project is built
   around.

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

1. **AP hook on N3 `0900`.** The profile is complete enough to build it; selecting it needs
   the `--profile` flag from the profile-driven target PR. Stop: `CMD_INFO` answers, tune
   locks, `RXDFE` status words read back.
2. **L1C runtime config.** Dump base, dump control, scan slots are known; stock scan-state
   words are not (they are `null` in the profile). Stop: one continuous subframe, no
   overrun, `CMD_RESTORE_DIGITAL` puts stock back.
3. **Quiet window.** Adopt `0x73340000..0x733bffff`. Stop: 60 s with the cache on and no
   stock overwrite.
4. **Two-lane fusion on the CP.** The kernel side exists in its own PR (`RK_QUAD_LANES=2`);
   the N3 entry point and link map do not. Stop: CP job under the
   per-subframe budget with a real VTX, picture on the canvas.
5. **Native presentation.** `ANALOG` in the N3 `libew_gls` menu (`0900` auto-object
   `0x640c730`) and the `VIDEO0` plane on `zv300`. Stop: analog under the DJI OSD, stock
   digital restored on exit.
6. **Band 4 expansion.** Done on paper: the check word, the eight sites and their stock
   words are in the profile (see below). It still has to be exercised through the hook.

## What the dumps filled in

The plaintext Sparrow2 images (`artifacts/sparrow2-plaintext/`) close most of the gap. The
L1C image is addressed linearly: `l1c_bllk.bin` offset == address − `0x71000000`, and the
band-4 check word `0x0a8009eb` sits exactly at `0x47E3C`, which pins the mapping.

| Address | Stock word (from the image) | Patch |
| --- | --- | --- |
| `0x71047E30` | `0x09ea08ec` | `0x00000000` |
| `0x71047E3C` | `0x0a8009eb` | `0x0ADF08EC` |
| `0x71047E40` | `0x00575d3c` | `0x00537924` |
| `0x71047E48` | `0x0ab30a81` | `0x00000000` |
| `0x7104B054` | `0x08ec0888` | `0x00000888` |
| `0x7104B058` | `0x0a8109eb` | `0x000008EC` |
| `0x7104B064` | `0x00ff0064` | `0x00000064` |
| `0x7104B068` | `0x00320096` | `0x000001F4` |

Those stock words are what `band4_stock()` checks before writing, so the expansion is now
gated by the build it was derived from instead of landing blind.

The LK redirect is the seven data-partition tbb bytes (`0x6110bcca..d1`) → `0x06`, the same
sequence the live bringup runs after `mb 0x6110bcc9 0x57`.

## The CP idle loop, from `cp_bllk`

`cp_bllk.bin` is the CP image at `0x70000000`, and the stock idle word `0xe7fdbf30`
(`wfi` + `b .`) sits at offset `0x3BC6` — so on N3 the CP parks at **`0x70003BC6`**, not
the G3's `0x70004118`. The branch encoding, the free ITCM area for the image (the G3 uses
`0x6e500`) and the mailbox page still have to be worked out, but the one address the
loader must patch is known.

## The live read

`l1c_runtime.stock` was the last missing field: the scan-state words live in L1C **DTCM**
at `+0x5331c`, above the 64 KiB DTCM dump we have, so they had to come from a unit. With
the hook loaded, `s2_usb3_ctl r32 0x7125331c 8` reads them through `CMD_R32`:

| Address | Value | Meaning |
| --- | --- | --- |
| `0x7125331c` | `0x00050402` | `bw_cfg`, 20 MHz (`bw` 5) |
| `0x71253324` | `0x0a000200` | scan slot 0 |
| `0x71253328` | `0x00010856` | scan slot 1 |

Stable across repeated reads and identical after `CMD_RESTORE_DIGITAL`, which is why the
hook's restore constants and these agree. `profiles cfg n3_0900` now emits the 60-byte
`RKCF` blob with layout `n3` and these three words.

## One thing that will bite the next person

This unit runs the **`za530_lite`** radio variant: `ap.img` is `330,848 B`, `l1c.img`
`620,640 B`. The bringup tool's table expects `298,688 B` for `e3t_zv300` and refuses
without `--allow-size-mismatch`; that number is stale for this build. The plaintext dumps
(`ap_bllk` 330,212 B, `l1c_bllk` 322,636 B, `cp_bllk` 431,892 B) are from this unit, so
every address here describes `za530_lite`. A second N3 build with a different radio image
needs its own profile, exactly like the G3's `wm1695` next to `za530_pro`.

## The receive cycle that tears the picture

Measured on the bench unit, this is not the capture format and not the kernel — it is the
stock scheduler muting the receiver:

| Property | Measured |
| --- | --- |
| Pattern | **STRONG → WEAK → DEAD → STRONG**, not a ~110 ms on/off gate |
| Period | 0.55–0.70 s (median 557 ms; 627–710 ms in the stream) |
| Duty | STRONG 26–31 %, WEAK 31–36 %, DEAD 32–41 % |
| STRONG run | ~174 ms median |
| Edges | 169 → 4 in one 1 ms bin (**< 2 ms**) |
| Tuning | `cur_nf` (`0x71238dac`) stays `0x0a3c` through all phases — not a retune |
| What it is | RF gain mute / AGC re-acquisition; the DMA keeps running |

A 16 ms capture that straddles an edge carries a step, and that is the band tearing. The
same alternation explains why consecutive captures read 3.5 / 50–150 / 1370 RMS.

**Mechanism (found).** N3 L1C2 (`l1c_seg1`, byte-identical to the live image) runs the same
scheduler as G3 at `0x7302a11a`: mode dispatch `0x7302a250`, counters `c0`/`c1` at
`0x7124c50c/50e`, status bits 8..11 at `0x7120006e`, slot context `0x7124c4c0 + slot*0xa0`.
The ~110 ms re-arm is `c0 >= 10`; the ~507 ms phase is `c1 >= 50`.

**The G3 hold does not port.** N3 `0x7302a690 = 0x21062001` and `0x7302f8a8 = 0x71aaf204`
are different code, and `hold` returns `0xe0000005`. A single-word write of the status bits
was tested and reverted: negative, because the counters are 0 in mode 2 (idle).

**Two ways to live with it:**

- **No firmware change:** gate captures on `0x52043018 >= 0x00020000` (N3 `RXDFE2`; note it
  is *not* the G3 `0x52041018`). This is a measurement/tooling fix and removes the tearing
  from any capture, but it costs ~2/3 of the wall clock.
- **The real fix:** an L1C2 code patch at `0x7302a25e` / `0x7302a2be` (or the re-arm routine
  `0x7302a2f0`), applied at LK time like the G3 hold. That is a port blocker for a
  continuous pipeline: the CP ring would otherwise combine WEAK/DEAD samples every cycle.

## Quality: what the 16-bit path actually gives

Measured on the bench unit (VTX on R5 = 5806 MHz, `-39 dBm` at the goggles):

| Path | Result |
| --- | --- |
| One-shot 16 ms capture, `ant_mask 0x0c`, chain B | `hsync 151`, `vsync 1`, 178 partial rows decoded from 16 ms |
| Continuous stream (`s2_sdr_daemon --analog 5806 --ant ant2`, 60 frames) | `hsync 3597`, `vsync 13`, `cvbs=1`, `-39 dBm`, picture on the canvas |
| Same capture quantised to an 8-bit lane (`>>4`) | discriminator SNR 20.4 dB vs 20.5 dB — at this level the signal, not the bit depth, is the limit |

Two honest caveats:

- **The picture tears at this level.** `-39 dBm` is strong enough that the stock gain cycle
  overloads the front end; that is the same effect we measured on B8 in December, and it is
  independent of the capture format. A clean frame needs a lower RF level (distance or an
  attenuator), not a different kernel.
- **The 8-bit question is open.** Our one-shot captures show both shapes (`0x0c` int16,
  `0x0f` sometimes zeros-plus-8-bit, sometimes int16-looking), and they were taken through
  OpenDJI's capture path, not Raven's. Until the format is measured through Raven's ring/CP
  path, "the engine writes int16" is a statement about our stack, not the hardware. The
  quantization headroom is real either way (`69 dB` vs `45 dB` at this signal power), but
  the current limiter is RF level.

That is the case for an IQ16x2 kernel: it reads what the hardware actually writes, at full
precision, and leaves the overload question to the gain/AGC work.

## What is still open

- The CP half is **specified but not run**: [CP-PORT-N3](CP-PORT-N3.md) shows the entry
  `0x6e500` is still free (the image ends at `0x69714`, and the CP's ITCM region 0 is
  read-only, so no BSS or stack can live there), gives the idle park `0x70003BC6`, the
  branch word `0xbc9bf06a`, the unchanged AP pages, and the one real change — the ring
  window and CP MPU regions 13/14. What remains is code plus die measurements, not
  discovery.
- Everything else in the profile is filled, and `can_bringup()` still refuses it because
  `status` is `unported`.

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
