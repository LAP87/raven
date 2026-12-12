# Pipeline simplification plan: Raven main (Classic) → Raven 1.9 (target)

Status: 2026-12-11. Baseline: `main` at `ad623d5` (PR #42). Phases A and B are implemented, and
all four steps of Phase C are in source (see their sections): C1, the fixed-point pixel stage;
C2, the 3.84 MS/s fixed-point sync stage; C3, ring ownership (C1-C3 off by default, every old path
kept); and C4, which deletes the old paths so the C3 path is the only one. All of it is
source-code verified, host-tested, the NEON code ARM-emulated (qemu-user, equality only, no
timing) and compiled for aarch64. None of it has run on the goggles yet, and the C3/C4 daemon loop
has not run anywhere (no host harness for the daemon). **C4 must not be merged before the step 5
gate on the goggles:** the A/B against the float path needs the C3 build (PR #48), which still
has every old path. Phase D (IQ8X4 Quadversity Fusion, on the M7 until 2026-12-12, now on the goggles' A53: see Phase D step 2 below) is in source too: the fusion
kernel is host-tested and its Thumb-2 code ARM-emulated. Its capture follows upstream
tinkerglass's report (2026-12-11 update): the stock dump word `0x00103100` with mask 0x0f already
writes IQ8X4, once the four antennas are aligned to one path mode (`rk_cal_align`). Not yet seen on
our unit (see its section). Evidence levels follow [AGENTS.md](../AGENTS.md): figures marked *calculated* are
arithmetic from the source, not measurements, and *measured* figures come from
[NEON-AUDIT.md](NEON-AUDIT.md) §11–14.

This plan maps the current 17-stage Classic path onto the 10-stage target from the owner's
pipeline diagram. It puts every change in the issue that already owns it (#6, #11, #15, #17,
#20, #21, #22, #43). It does not add a second decoder or transport.

```
NOW (main)                                         TARGET (Raven 1.9)
IQ capture ─┐                                      IQ8X4 capture
Antenna select ├─ s2: classic4_ring                M7 Quadfusion + FM      (s2: quad_ring on IQ8)
M7 FM ──────┘                                          │
USB FM_S8                                          USB FM_S8               (unchanged)
48-block ring ─┐                                       │
Prep-thread    │                                   Bounded ring            (one sample store,
Float/Q13      ├─ device/rk_analogd.c                                       consumer-released)
Jobqueue ──────┘                                       │
Sync detection ─┐                                  NEON CVBS               (int16 sync at 3.84 MS/s,
384-line queue  ├─ device/rk_cvbs_demod.c                                   full-rate luma/chroma)
Decode-thread   │                                      │
Packed YUV ─────┘                                  Native NV12             (written by the decoder)
NV12 conversion ── rk_analogd.c scale_yuv_line         │
Stripe copies ──── rk_analogd.c beam_offer_row     Bicubic scaler          (one scaler, both paths)
Scaler ─────────── mod/video0_plane.h                  │
OLED                                               Beam racing → OLED      (default, with fallback)
```

Everything from **USB FM_S8** down is shared by Classic and Quadversity Fusion. Classic stays a
selectable mode and the fallback (AGENTS.md, "Mode Selection"), so phases A–C below speed up
both modes. Only phase D touches the M7.

## 1. What the code does today (source-code verified)

| Stage in the diagram | Where | What it costs or holds |
|---|---|---|
| IQ capture, antenna select, M7 FM | `s2/rk_s2_hook.c` stream loop (~1480–1545), `classic4_select` / `classic4_ring` in `s2/demods/fm_quad/quad.c` | The packaged hook is built with `-DRK_CLASSIC_ONLY` (`mod/mod.json` line ~88), so `quad_ring` is compiled out. The daemon always reports `demod=classic` (`rk_analogd.c` `write_status`). |
| USB FM_S8 | `reader_main`, `stream_request`, `cap_read_exact` | 64 URBs × 4 KiB, or 16 loaned 32 KiB URBs (`g_wide_rx`). Every block that isn't loaned is `memcpy`'d into the ring. |
| 48-block ring | `g_sring[48][32 KiB]` | 1.5 MiB, about 102 ms of signal. |
| Prep thread | `prep_main` | Gap and epoch accounting, RX-away fence, AGC, beam skew, then `rk_cvbs_s4_prepare`: FM_S8 → float `df[]` (or Q13) into a job. |
| Float/Q13 | `rk_s4_fm`, `rk_fm_s8_q13`, `rk_process_df`, `rk_process_q13`, `process_baseband_sample` | Two full decoder paths. Float is the live default: on the A53, Q13's sync loop is *slower* than float (measured, NEON-AUDIT §11). |
| Jobqueue | `rk_job_queue.h`, `g_jobs[4]` | 4 × 130,944 floats = about 2.0 MiB. Each sample is written as float, then read back. |
| Sync detection | `rk_process_df` (float, 16-sample fast blocks) / `rk_process_q13` | Full-rate scalar state machine: 32–54 % of decoder CPU on E3T (measured). |
| 384-line queue | `struct rk_line_rec` (`float buf[2048]`), `rk_line_begin` → `memcpy` | About 3.1 MiB. Each line's samples are copied as float: about 61 MB/s written plus 61 MB/s read (*calculated*: 976 samples × 4 B × 15,734 lines/s). |
| Decode thread | `rk_line_decode` (`decode_scanline`) | Per-pixel float luma and chroma with a 1-pole chroma IIR. The largest stage (~50 %, measured). |
| Packed YUV | `d->fb[640 × 288]` (u32 per pixel) | 737 KB. At 59.94 fields/s, 36.8 MB/s written and read again (*calculated*). |
| NV12 conversion | `scale_yuv_line`, `g_chroma_rows` | Scalar deinterleave plus a vertical chroma average: 2 SIMD instructions (NEON-AUDIT F6). By default it scales **to 360 rows** (nearest neighbour), not to the native 240/288. |
| (hidden) frame copies | default path, `g_direct_field = 0` | `g_line_canvas` → `g_disp[nx]` (`demod_main`) → shared canvas (`render_canvas`) → viewer `nv12` (`present_video`). That is three whole-frame copies of 345.6 KB, about 62 MB/s together (*calculated*). The daemon then draws its toolbar **into the video pixels** (`fill`/`shade`/`text`). |
| Stripe copies | `beam_offer_row` → `rk_beam_stripe` (`s2/rk_beam.h`) | Only with `<ipc>/beam_racing=1` (opt-in). Copies each 8-row stripe a second time. |
| Scaler | `v0_scale_nv12_rows` (`mod/video0_plane.h`) | Nearest neighbour, ×3 horizontally (`vst3`) and repeated rows, about 1.1 ms per field (measured, §14). It ignores field parity. |

Daemon threads: main, reader, prep, demod (sync), decode, so 5. Big static buffers in the data
path: about 10 MiB (ring 1.5, jobs 2.0, line queue 3.1, `g_df`/`g_df2` 1.5, `g_line_canvas` +
`g_disp[3]` 3.7, `fb` 0.7).

## 2. Target (what each box on the right means in code)

| Target box | Implementation | Replaces |
|---|---|---|
| IQ8X4 capture | New native 4 × signed-8-bit I/Q capture capability on `g3_1600` only, with an explicitly verified exclusive ring (#17 P0) | `classic4_ring` single-lane capture (kept as Classic) |
| M7 Quadfusion + FM | `quad_ring`/`quad_weights` adapted to 8-byte IQ8X4 records; the existing `quad_fm.S` MAC and `quad_angle` discriminator | antenna select + M7 FM (Classic remains selectable and is the fallback) |
| USB FM_S8 | unchanged: `RK_FMT_FM_S8`, `rk_blk_hdr`, 32 KiB blocks, persistent stream | — |
| Bounded ring | `g_sring` + URB loans as the **only** sample store. Slots are released by the decoder's low-water mark, not by a prep stage. Gap, epoch and restart accounting become a small `rk_block_cursor` called by the decoder. | 48-block ring, prep thread, float/Q13 job buffers, job queue |
| NEON CVBS | One fixed-point decoder: FM_S8 → int16 once (NEON, existing `rk_fm_s8_q13`), a 4:1 boxcar-filtered int16 sync path at 3.84 MS/s with a fractional edge, NEON grouped idle runs, and full-rate luma/chroma reading the int8 samples **straight from the ring** through line descriptors | float path, Q13 full-rate sync, 384 copied float lines, packed YUV `fb` |
| Native NV12 | The decoder writes Y and UV rows directly into the shared field slot (`rk_canvas_shared.frames[]`) at native 240/288 height, and UV rows only once both luma rows are done | `scale_yuv_line`, `g_chroma_rows`, `g_line_canvas`, `g_disp[3]`, the 360-row resample, `render_canvas` copy, viewer `nv12` copy |
| Bicubic scaler | One separable Catmull-Rom scaler with fixed-point taps: 640 → 1920 is an exact ×3, so it has 3 horizontal phases; vertical 240 → 1080 (×4.5) / 288 → 1080 (×3.75) with a half-line offset by field parity. Same function for whole fields and growing rows. | `v0_scale3_nv12`, `v0_scale_nv12_rows` (kept only as A/B) |
| Beam racing | Existing `video0_beam.h` / `rk_beam.h` pacing, but it reads the growing field slot through a ready-row watermark instead of copied stripes. It becomes the default, with whole-field present as the safe fallback. | stripe copies, opt-in `beam_racing` |

Target daemon roles: **USB reader**, **CVBS → NV12**, plus main for control and status. CVBS may
stay as two threads (sync / pixels) if the measurement in phase C says one core can't keep
15.36 MS/s with headroom. In that case the pixel thread gets **line descriptors** (ring sample
index, length, levels, row, field), not copied samples. Presentation and the scaler stay in
`analog_view`.

## 3. Phases

Each phase lands as its own PR, keeps the old path behind an `<ipc>` switch until the gate
passes, then deletes it. The NEON regression harness (`neon_regress host|device`) is the
equality and speed gate for every decoder change.

### Phase A: one display path, native NV12 end to end (#20, #22). Daemon and viewer only.

Lowest risk, independent of the decoder work, and it removes three frame copies at once.

1. Make `direct_field=2` + `native_height=1` the only production path (`rk_analogd.c`
   `load_config_files` ~2459–2474). Delete the `g_direct_field == 0/1` branches in
   `scale_decoded_line`, `reset_scaled_field`, `demod_main` and `render_canvas`, plus
   `g_line_canvas`, `g_disp[3]`, `display_acquire`/`release` and the ARGB `g_file_canvas`
   production use.
2. Move the daemon's toolbar and "NO VIDEO" out of the video pixels. Today `fill`/`shade`/`text`
   write into the published slot. Publish the OSD values (freq, dBm, std, lock, antenna) in the
   canvas header or status, and let `analog_view` draw them **after** scaling, in the VIDEO0
   buffer (as `draw_fps` already does), or on DJI's own OSD. Published rows are then immutable
   (#21).
3. `analog_view`: scale straight from the pinned shared slot (`native_frame->pixels`) into VIDEO0.
   Delete the `memcpy` into the static `nv12` in `present_video` and the ARGB `convert_frame`
   (keep a test-pattern generator for colour bars only).
4. Gate: same picture on the goggles (OSD readable, no tearing), `view.stats` present time ≤ today,
   57–61 fields/s on VIDEO0 kept; `bench` copy counters show the 3 frame copies gone.

**Done (2026-12-11; host-tested, not yet run on the goggles).** What landed, and where it differs
from the list above:
- `rk_analogd.c`: one field path. The line sink writes native-height NV12 into a reserved slot,
  `demod_main` hands the finished slot to `render_canvas`, and `render_canvas` publishes it
  unchanged with the OSD values. `g_line_canvas`, `g_disp[3]`, `display_acquire`/`release`, the
  360-row resample and the ARGB sink are gone. `direct_field`/`native_height` are no longer read.
  The status still prints `direct_field=2`, `native_height=1`, `stage_frame_copy_bytes=0` for
  `bench.py`.
- The OSD is data: `s2/rk_osd.h` (`struct rk_osd_state` in the shared canvas, seqlock) plus one
  layout function. The viewer rasterises it only when the values change. `video0_plane.h`
  composes it into each row in cached memory while scaling, so VIDEO0 is still only written.
  This covers whole fields and beam stripes. The rk_ui fallback (`--fullscreen`) composes it on
  its cached copy.
- **Changed from the plan:** the ARGB file canvas stays for a daemon started without a viewer
  (headless launcher, a mismatched daemon/viewer pair). The daemon then decodes into the same
  slots in private memory and writes an ARGB preview with the OSD at most 10 times a second. The
  viewer's `convert_frame` stays for that file and the colour bars. The rk_ui path keeps its one
  copy, because `rk_ui_present_video` needs a contiguous buffer.
- **Added:** `RK_CANVAS_SLOTS` 3 → 4. With every field going through reserved slots, the
  decoder's working field, the ready field, the published front and an older field the viewer
  still pins can all be held at once. Without the fourth slot a field had to be rebuilt from
  `fb` at the end (or dropped, `canvas_no_slot`).
- Tests: `host/tests/test_display_path.py` (OSD seqlock and raster, scaler composition, beam
  stripe rows). The on-goggle check is in `mod/ON-DEVICE-CHECKS.md` ("Phase A display path").

### Phase B: the decoder writes native NV12 (#6 P0, #21)

1. Replace the packed `u32 fb` row in `rk_line_decode` with direct Y and UV writes into the field
   slot row the sink owns (`struct rk_cvbs_line` gets the slot's `y`/`uv` row pointers instead of
   `fb`). Keep a one-row chroma history (the previous luma row's U/V) in the decoder, not
   `g_chroma_rows[360][640]`.
2. Missing-row policy, now in `finish_direct_field`, which rebuilds rows from `d->fb`: a row
   that was never decoded is filled from the line above, or with black on a restart. Decide
   which with #18/#21 and document it. Then delete `fb` from the production path. The test
   harness keeps a row dump.
3. Gate: `neon_regress host` with a row-dump comparison against the packed path. Y must be
   identical; UV may differ only by the documented siting change. Copy bytes per field drop by
   about 0.6 MB (*calculated*).

**Done (2026-12-11; host-tested, not yet run on the goggles).** What landed, and where it differs
from the list above:
- `rk_cvbs_demod.c`: new `rk_cvbs_set_nv12_target(target)`. On the thread that decodes a line,
  `target(l, &y, &uv)` returns that line's luma row and the field's chroma row (`row / 2`);
  `rk_line_decode` writes them as it computes each pixel (`rk_nv12_put`) and does not write `fb`.
  A target that returns 0 (no slot) skips the pixels but still measures the burst. The one-row
  chroma history (`g_uv_hist[640]`, tagged with row, field and height) holds the even row's
  pixel-pair chroma; the odd row of the same field writes the rounded mean. **Changed from the
  plan:** `struct rk_cvbs_line` keeps `fb` and gains no pointers; the destination comes from the
  target callback, so the ARGB/packed `fb` path stays as the test reference (and for
  `fm_cvbs_blit_640x360`). The `fb` array itself is still in `fm_cvbs_demod_t` (third-party
  struct), just not written by the daemon.
- **No chroma siting change:** the numbers are exactly those of the Phase A sink (luma byte,
  rounded pair mean, rounded mean of the row pair). The only difference is a chroma row with one
  of its two luma rows missing in this field: it now carries that row's own chroma, where the
  old sink mixed in the partner row from an older field.
- `rk_analogd.c`: `nv12_line_target` gives the decoder the reserved slot's rows;
  `scale_yuv_line`, `g_chroma_rows[360][640]` and `g_field_known` are gone, and the line sink
  only offers beam stripes. **Missing-row policy (decided):** a row not decoded in this field (a
  lost block, no slot at the time) is copied from the previous finished field, which the decoder
  holds (`RK_CANVAS_HOLD`, bit 1 of the daemon's slot reservation) until the next field is
  finished; with no previous field of that height (start, retune, antenna or standard change)
  it is black. This keeps what the old `fb` gave (the last decoded content of the row) without
  the packed buffer; the line above was rejected because a lost block (~34 lines) would smear
  one line down the picture. New status counters: `nv12_rows_from_prev`, `nv12_rows_black`.
- Saved per NTSC field (*calculated*): the 614 KB packed `fb` write and its read in the sink, plus
  the 230 KB chroma-history buffer. Still 4 slots: the held previous field is always the ready
  field or the published front.
- Gate: `device/tests/rk_cvbs_regress.c` hashes every field's NV12 rows (`nv12=` in the field
  line): `out=packed` derives them from `fb` the way the Phase A sink did, `out=nv12` lets the
  decoder write them. `host/tests/test_neon_regress.py::test_decoder_writes_the_same_nv12_rows_as_the_packed_path`
  requires equal hashes for every synthetic case, float and Q13, whole and split jobs, known
  gaps, the queued decode and the decode thread (it fails if one rounding is changed). The slot
  hold is in `test_shared_canvas_reservations_exclude_front_reader_and_other_producer`. The
  on-goggle check is in `mod/ON-DEVICE-CHECKS.md` ("Phase B native NV12 decoder").

### Phase C: one fixed-point NEON CVBS on a bounded ring (#6, #11, #15, #21)

This is the big one. It also takes the most care: today float beats Q13 on the A53, so float is
deleted only after the new path measurably beats it.

1. **Sync at 3.84 MS/s.** NEON 4:1 boxcar of the int16 FM samples (already computed by
   `rk_fm_s8_q13`) → int16 sync stream. Run the existing pulse state machine on that, with level
   tracking in fixed point and the edge refined to a fractional full-rate position (linear
   interpolation on the full-rate samples around the crossing). Keep: flywheel, broad-pulse
   0.5H V-sync validation, PAL/NTSC field-length detection (`rk_std_from_field_length`), job-
   boundary independence (F11). Grouped idle runs: NEON min-test of 16 decimated samples against
   the threshold, as the Q13 path does today with 4.
2. **Line descriptors instead of line copies.** At each H-sync the sync stage emits
   `{abs_sample, line_len, blank, sync, row, field, flags}` (about 32 B) into a small ring
   (replacing `rk_lq` of 384 × 8 KB). The pixel stage reads the FM_S8 bytes for that line from
   `g_sring` (two segments at most, at a block boundary). It applies the luma LPF and the
   chroma demod in int16 NEON and writes NV12 (phase B). Chroma: burst correlation and U/V
   mixing in fixed point. The 1-pole U/V IIR stays scalar or is replaced by an FIR with a
   documented quality check (#6 "Classic simplification audit" P1).
3. **Ring ownership.** A ring slot is released when the oldest undecoded descriptor has moved
   past it (`release_rx_slots` driven by the pixel stage). This removes `prep_main`,
   `g_jobs`/`rk_job_queue.h` and `struct rk_s4_job`. The gap/epoch/restart, RX-away and AGC
   logic from `prep_main` moves into a `rk_block_cursor` the sync stage calls per block (same
   counters: `st_gap_*`, `st_resync`, `st_rx_away`). Backpressure stays field-granular:
   `SB_SKIP`/`SB_KEEP` skip to the newest blocks as a known gap, and `SB_SHED` sheds whole
   fields.
4. **Delete** (after the gate): `rk_process_df`, float `rk_s4_fm`, the float
   `process_baseband_sample` hot use, `g_df`/`g_df2`, `rk_decim2` + `<ipc>/decim`,
   `rk_gate_classify` + `<ipc>/cvbs_gate` (legacy gate, already off by default), and
   `<ipc>/cvbs_q13`/`cvbs_q13_gate`. Keep a scalar reference build for the harness only
   (`RK_NO_NEON`).
5. Gate (the #43 acceptance): `neon_regress device` on E3T, all inputs, whole and fragmented,
   with gaps. Sync events at the same positions (±1 full-rate sample), luma within ±1 code of
   the float reference (or a documented filter change), colour locks on bars. Worst-case
   (no-carrier) throughput ≥ 15.36 MS/s × 1.3 on the cores it uses; the float path today does
   7.4 MS/s single-thread (measured). Live: 59.94/50 unique fields/s, `st_shed` 0, `st_skipped`
   0 for 10 min with a VTX, and static with the VTX off.

**Order inside Phase C (2026-12-11).** The deletion in step 4 waits for on-goggle numbers, so
the phase lands in steps that each keep the old path selectable:
- **C1, pixel stage (done in source, below):** line descriptors instead of line copies, and the
  fixed-point NEON pixel stage reading FM_S8 bytes (step 2 above). The sync stage is unchanged.
- **C2, sync stage (done in source, below):** step 1 (3.84 MS/s fixed-point sync, fractional
  edge). After it the float `df` and `line_buf` are gone from the fx path.
- **C3, ring ownership (done in source, below):** step 3. The decoder's history becomes the
  daemon's ring, and the prep thread, the job queue and the two byte copies of C1 go.
- **C4, delete (done in source, below; merge only after the step 5 gate on the goggles):** step 4.

**C1 done (2026-12-11; host-tested, NEON ARM-emulated, not yet run on the goggles).**
- `rk_cvbs_set_fx(1)` (daemon: `<ipc>/cvbs_fx`, status `cvbs_fx=`; harness `fx=1`). Off by
  default until the goggles have measured it.
- `rk_cvbs_s4_prepare` keeps an FM_S8 job's bytes (`job->fm8`); `rk_cvbs_s4_run` writes them into
  `g_hist`, a 1 MiB history indexed by stream sample index (`hist_w`, `hist_valid` after a gap).
  It waits for the decode thread when a queued line would be overwritten (`rk_hist_room`). The sync
  stage tracks each line's first sample (`g_st.line_start`), and a line record is a descriptor:
  start, length, levels, row. The float copy (`g_lq_buf`, 3.1 MiB, now apart from the records) is
  written only by the float pixel stage.
- `rk_line_decode_fx`: the line's bytes are converted to Q12 radians and declicked (the same
  click test). They are low-passed with the first 8 taps of the 1-pole video filter (the rest
  weighs 0.307^8 = 8e-5; a documented filter change that makes it vectorisable). The burst is
  measured from integer sums. The 640 pixels use the float path's positions and filters in
  integer arithmetic: three interpolated samples per pixel (NEON: one 48-byte `tbl` gather per
  sample set and 8 pixels), the comb, the burst-rotated chroma, the 0.7/0.3 chroma filter
  (scalar), the BT.709 matrix with per-line integer coefficients, and NV12 rows written 16 pairs
  at a time.
- Accuracy (harness, all synthetic inputs, float and Q13 sync, whole and split jobs, gaps, queued
  decode and decode thread): the same rows, and every Y/U/V code within 1 of the float pixel
  stage. The x86, aarch64 NEON and aarch64 plain-C builds give the same bytes (qemu-user). Each
  hand-written NEON stage was checked to be in use by breaking it.
- Speed: **not measured on the A53.** On x86 (scalar code, no NEON) the fixed-point decode costs
  1.2x the float decode. The A53 number comes from `neon_regress device` (`fx_vs_float`
  `decode_ticks_fx` vs `decode_ticks_float`). Memory traffic saved per line (*calculated*): the
  3.9 KB float copy written and read again (about 61 MB/s each way at 15,734 lines/s), now
  about 0.8 KB of bytes read from the history. Added: two byte copies per sample (job, history),
  about 15 MB/s each, which C3 removes.
- Tests: `test_fixed_point_pixels_match_float_within_one_code`; `neon_regress host` checks
  `fx_vs_float` for the new fx plans; the on-goggle check is in `mod/ON-DEVICE-CHECKS.md`.

**C2 done (2026-12-11; host-tested, NEON ARM-emulated, not yet run on the goggles).**
- `rk_cvbs_set_fx(2)` (daemon: `2` in `<ipc>/cvbs_fx`, status `cvbs_fx=2`; harness `fx=2`). It
  needs the raw path (#18, the default): with the legacy gate on (`cvbs_gate=1`) the daemon runs
  C1 and reports `cvbs_fx=1`. Off by default.
- Prepare only copies the job's FM_S8 bytes (no float FM, no Q13, no gate). `rk_fs_run` converts
  them to Q12 radians once (the pixel stage's conversion and declick; NEON widening and the
  16-code click check), averages every 4 samples (a boxcar, 3.84 MS/s) and runs the float sync's
  state machine on the means in integer arithmetic: the 450 kHz sync low-pass at the group rate
  (pole^4), the sync and white level trackers with the per-sample constants raised to 4 samples
  (Q20 levels, Q24 coefficients), the same threshold (locked 50 % point or 14.5 % of the span),
  the leaky pulse integrator in full-rate units (+4 / -8 per group), H-sync acceptance windows,
  the flywheel, broad-pulse V-sync and the field-length standard vote. The H-sync edge is the
  threshold crossing interpolated between two group centres, less the filter delay
  (`RK_FS_DELAY` = 3.15 samples, calibrated so the edges equal the float sync's). A group cut by a
  job boundary waits for the next job (#21 F11); a gap drops it.
- The common group (no pulse, above the threshold, flywheel not due) stays in registers and only
  filters, tracks levels and counts (`rk_fs_groups`); everything else goes through `rk_fs_event`.
- Line levels: the sync stage hands the pixel stage a descriptor whose sync-tip and back-porch
  means come from its group history (for the locked threshold), and the pixel stage measures them
  again on its own samples (`relevel`, the same windows and blend as the float path).
- Accuracy (harness, all synthetic inputs): clean NTSC/PAL bars give the float sync's edges
  exactly on every line, and the same rows within one code except the first two rows of the stream
  (level warm-up). Clipped NTSC: 97 % of edges equal, the rest within 1. On the fading PAL channel
  the share of edges more than 2 samples off the true line start is 6.6-7.1 % vs 7.3-8.7 % for
  the float sync (no worse), and the pixel error against the clean decode is the same. Noise does
  not lock. The output does not depend on job size, USB fragmentation, queued or threaded decode;
  gap handling is the same whatever the cuts. x86, aarch64 NEON and aarch64 plain-C give the same
  bytes (qemu-user).
- Speed: **not measured on the A53.** Instruction count on x86 (callgrind, scalar code, bars PAL):
  FM + sync is about 28 instructions per sample, against about 37 for the float FM and float sync
  (`rk_s4_fm` + `rk_process_df`). The NEON conversion is not in that count. The A53 number comes
  from `neon_regress device` (`c2_vs_float_sync`: `fm_sync_ticks_c2` against
  `fm_sync_ticks_float`).
- Tests: `test_c2_sync_stage_takes_the_float_syncs_edges`; `neon_regress host` checks
  `c2_vs_float_sync` for the fx=2 plans (`c2_check`: edges against the float sync and the true line
  starts, rows, pixels). The harness dumps edges with `edges=FILE`.

**C3 done (2026-12-11; host-tested, ARM-emulated; the daemon loop compiled only, not run).**
- Decoder (`rk_cvbs_stream.h`): `rk_cvbs_feed(d, p, n, begin, gap)` runs the C2 sync stage on one
  receive block where it lies and records it in a 64-entry block map (stream index, length,
  pointer). The pixel stage reads a line's bytes from the map by pointer (two blocks at most for
  the daemon's 32 K blocks; a copy into its line buffer only where a line crosses a block).
  `rk_cvbs_feed_released()` gives how many fed blocks no line needs any more: a block is kept
  while the line in progress or the oldest queued line starts in it (less the 16-sample filter
  warm-up). `rk_cvbs_feed_flush()` ends the line in progress (as a zero-length gap), decodes the
  queue and releases everything. No `job->fm8` copy, no `g_hist` copy.
- Daemon (`cvbs_fx=2`, raw path, no decimation, `<ipc>/cvbs_feed` not 0; status `cvbs_feed=1`):
  no prep thread and no job queue. `direct_main` (on the demod thread) walks `g_sring` with `prep_main`'s rules (restarts,
  known gaps, the RX-away fence, AGC level, beam skew, `SB_SKIP`/`SB_KEEP`, the `SB_SHED` load
  shed) and feeds each block. `g_sr`, the reader's free-slot pointer, now trails the cursor by
  the decoder's held blocks (`direct_release`). When the stream stops and everything is consumed,
  it flushes, so every slot comes back (`pause_video` waits for that as before). USB buffer loans
  (`usb_loan`) are turned off in this mode: held slots would starve the 16 loan URBs, so the
  reader keeps its one copy into `g_sring`. Thread layout: reader, demod (sync), decode, main.
  The `cvbs_fx=0/1` path is unchanged.
- Accuracy (harness `feed=1 [blk=N] [ring=K]`, which runs the daemon's ring and overwrites each
  slot the moment it is released): bit-identical to the C2 job path on every input, for whole and
  random block sizes, rings of 16-160 slots, gaps, queued decode and the decode thread; x86 =
  aarch64 NEON = aarch64 plain C. Ignoring the queued lines in the release rule is caught (the
  output changes) with the queued decode and the decode thread. ASan and UBSan are clean on every
  path; UBSan found a left shift of a negative value in C2's level tracker, fixed here (same
  result). Limit: a block must hold at least a line / 64 samples (16); smaller blocks cut every
  line (harness-only; the daemon's blocks hold up to 32,736).
- Speed: **not measured.** On x86 single-thread the instruction count is unchanged (the harness
  copies each block into its ring as USB does). Removed per sample (*calculated*): two byte copies
  (~15 MB/s each), a thread hand-off per job, and the prep thread's wake-ups. Measure on the
  goggles: `st_demod_pct`, `st_prep_pct` (0 when fed in place), `st_dec_pct`, `st_shed`,
  `st_skipped`, `st_drops`, with `cvbs_fx=2` fed in place (C3, the default for `cvbs_fx=2`)
  against `cvbs_feed=0` (the C2 job path, kept for this A/B).
- Tests: `test_c3_feeding_ring_blocks_in_place_equals_the_job_path`; `neon_regress host` and
  `device` check the feed plans against the job path (device: `c3_feed_vs_jobs`, per-job time).

**C4 done in source (2026-12-11; host-tested, ARM-emulated; the daemon compiled only, not run;
do not merge before the step 5 gate).** The C3 path (fixed-point C2 sync and C1 pixels, fed the
receive blocks in place) is now the only decoder path. Run the step 5 A/B on the goggles with the
C3 build (PR #48) first: after C4 there is no float path left to compare with.
- Decoder (`rk_cvbs_demod.c`, 3,124 → 1,643 lines): deleted the float FM and sync
  (`rk_s4_fm`, `rk_process_df`, `rk_line_fm`, `process_baseband_sample`, `g_df`), the Q13 path
  and its gate (`rk_q13_*`, `rk_gate_classify`, `rk_gate_run`, `rk_gate_apply`), the 2x
  decimation (`rk_decim2`, `g_df2`), the job API (`rk_cvbs_s4_prepare`, `rk_cvbs_s4_run`,
  `rk_cvbs_process_s4`, `struct rk_s4_job`/`rk_s4_prep`/`rk_s4_seg`), the C1/C2 sample history
  (`g_hist`, 1 MiB), the float pixel stage (`rk_line_decode`) with its line copies (`g_lq_buf`,
  3.1 MiB), the legacy quality gate and its `raw` switch (#18: raw is the only behaviour), the
  click-gate fraction (`rk_cvbs_stream_tune` keeps only the click radius) and the ARGB output
  (`rk_cvbs_set_line_sink` has no `yuv` flag: fb rows are packed YUV). `rk_cvbs_stream.h` keeps
  the feed API, the line sink, the NV12 target, the decode thread and the profile.
- Daemon (`rk_analogd.c`, 2,718 → 2,407 lines): `prep_main`, the old `demod_main` (jobs),
  `g_jobs` and `rk_job_queue.h` are deleted; the demod thread is the former `direct_main`. Deleted
  the switches `<ipc>/cvbs_q13`, `cvbs_q13_gate`, `cvbs_gate`, `cvbs_fx`, `cvbs_feed`, `decim` and
  `usb_loan` (with the RX loan path and `rk_usb_rx_span.h`: held ring slots would starve the loan
  URBs, so C3 already ran without it). Status keys gone: `q13_gate`, `cvbs_q13`, `cvbs_fx`,
  `cvbs_feed`, `raw`, `quality_skipped`, `st_prep_pct`, `st_gate_pct`, `st_gate_lines`,
  `usb_loan`, `usb_loan_blocks`, `jobs_evicted`, `gap_jobs`, `prep_cpu_us`. `st_prep_blocks` now
  counts the blocks fed. `low_latency_jobs` (futex wake instead of a 250 us poll on `g_sw`)
  stays. Binary: `device/build.sh` (clang + lld) 207,832 → 154,816 bytes; static RAM (bss,
  zig build) 13.9 MB → 5.1 MB.
- Harness (`rk_cvbs_regress`): feed only (`blk=`, `ring=`, `split=` for random block sizes);
  `mode=`, `gate=`, `fx=`, `feed=` and `job=` are gone.
- Checks without a float reference: the C3 output, which C1-C3 checked against the float path, is
  recorded in `host/tests/data/c4_golden.json` (field hashes, NV12 hashes, the edges' SHA-256 and
  the summary for every input, whole and with gaps). `neon_regress host` requires it bit for bit,
  the edges against the true line starts of the generated inputs (clean bars and clipped NTSC:
  every edge within 2 samples; fading PAL: at most 8 % off), the same fields for every block size,
  ring and gap plan, queued decode and repeatability. `neon_regress device` requires the plain-C
  and hand-NEON builds to give the golden output, the release build within one code of plain C,
  and the decode thread to match; it reports the per-block feed time and MS/s. Checked here: the
  C4 decoder reproduces the golden output on x86, aarch64 NEON and aarch64 plain C (qemu-user),
  with whole, random (seeds 3, 7, 11), 64- and 4096-sample blocks, rings of 48-1024, gaps, queued
  decode and the decode thread; ASan and UBSan clean. A sync delay 2 samples off is caught (golden
  and ground truth), and so is a release rule that ignores queued lines (queued decode differs).
- Tests: `test_golden_output_is_complete_and_matches_the_cases`,
  `test_a_wrong_edge_or_pixel_breaks_the_golden_check`, `test_sync_edges_sit_on_the_true_line_starts`,
  `test_output_does_not_depend_on_block_size_ring_or_decode_thread`, `test_q12_declick_matches_a_reference`
  (the click table is a threshold, as the NEON skip assumes); the SIMD audit now also runs with zig
  when the NDK is missing. The suite's decoder tests feed blocks (`rk_cvbs_feed`); the inverted FM
  sign gives the same picture bit for bit.

### Phase D: IQ8X4 Quadfusion on the M7 (#17, Phase 1.9)

The owner's sequencing (#17, #22) puts this after Phase 1 (A–C) and Phase 1.5 (#25). Planned
here so A–C don't block it. **In source (2026-12-11), not run on the goggles.** What the evidence is,
per part:

1. **IQ8X4 fusion kernel** (source-code verified, host-tested, ARM-emulated: equality only, no
   timing). `quad8_fm` / `quad8_fm_dup` in `s2/demods/fm_quad/quad_fm.S`: `LDRD` one 8-byte record,
   four `SXTB16` give the int16 lane pairs I0|I1, Q0|Q1, I2|I3, Q2|Q3, and the packed MAC stays
   `SMUAD`/`SMLAD` against the weights regrouped into the same lane pairs (`quad8_lanes`). The
   output is scaled `>> 6` (int8 × L1 ≤ 8192 ≤ 2^20), which is exactly `quad_fm`'s `>> 14` on the
   same samples widened to IQ16 (`x << 8`), and the unchanged `phase` macro and `quad_angle` table
   make FM_S8. `quad8_weights` widens its 32 probes to the IQ16 scale and runs the shared M2M4
   estimator (`quad_weights_probes`, split out of `quad_weights`, bit-identical on 20,000 random IQ16
   blocks against the old code). `quad8_ring` is `quad_ring` for 8- or 16-byte records.
   - Checks: under qemu-arm (Thumb-2, `test_quad8_kernel_matches_on_arm`) `quad8_fm(_dup)` ==
     `quad_fm(_dup)` on widened samples, bit for bit, over 200 random and full-scale (−128 bytes,
     L1 = 8192 weights) cases; `quad8_ring` == `quad_ring` on the widened ring (weights, level, output,
     position); and the scalar model `host/tests/data/quad8_ref.c` == the assembly. Three sabotaged
     kernels (a swapped weight lane, `asr #7`, a wrong `ror`) each fail ~400 of 400 checks.
   - **Fusion gain** (host, synthetic FM on 4 chains, amplitudes 24/20/16/8 LSB, noise σ 10): 3.43 dB
     over the same path fed with the strongest chain only; the MRC limit is 3.52 dB. It stays
     3.3 dB at 1/4 and 1/8 of that amplitude (3 LSB peak), so 8-bit quantisation costs nothing at
     these levels; at −3 dB SNR per chain (below the FM threshold) fusion is −0.2 dB against one
     chain. The IQ16 path behaves identically by construction (same estimator on widened probes).
   - **M2M4 thresholds: not re-tuned.** The probes are normalised before the moment estimates, and
     widening makes them the IQ16 probes, so every threshold sees the same numbers. Re-tune only if
     the goggles show a reason.
2. **Capture: stock dump word + path-mode alignment** (source-code verified; reported by another
   implementation; not run on our unit). Updated 2026-12-11 from upstream tinkerglass
   (`tinkerglass-org/tinkerglass` main `7e2587e`, `mods/analog/hook/hook.c` and `README.md`,
   measurements on fw 1600 dated 2026-12-09). The first Phase D commit assumed an unknown IQ8X4
   format word and gated the stream on one (`RK_FM_CMD_IQ8X4_CFG`, `<ipc>/s2_iq8x4_cfg`); both are
   gone. What upstream reports:
   - With ant mask 0x0f (three or four antennas) the dump engine writes 8-bit I/Q of all four
     antennas into the bytes a pair of 16-bit samples takes, `[I0 Q0 I1 Q1 I2 Q2 I3 Q3]` a sample,
     under the **stock word `0x00103100`** (upstream `pk_ring_arm`). The bytes are about the 16-bit
     values `>> 4`. At bw=4 that is 8 B a sample (stride 2 words); at bw=5 the ring runs at
     30.72 MS/s and upstream averages two consecutive records byte by byte (`SHADD8`).
   - The records are clean only when **all four antennas are in one path mode**. The radio's
     start-up I/Q calibration sets a mode (2 or 3, the whole part of a ~4-sample delay; the rest is
     a 4-tap filter) per antenna, and it differs between antennas and starts. Upstream moves every
     mode-3 antenna to mode 2 with its filter one tap later (the same delay), in the L1C table
     (`0x7120eb50 + 2·0x70 + a·0x1c`) and in the result copy the firmware copies back
     (`0x73194b30 + a·0x24`). RAM only; a radio start restores the calibration.
   - Ported as `rk_cal_align` in `s2/rk_s2_hook.c` (G3 layout only; upstream file SPDX MIT,
     LAP87 and contributors, NOTICE updated). The hook runs it before it arms a Quadversity ring,
     then the existing rate (`quad8_stride_from_cycles`) and byte-layout (`quad8_layout_matches`)
     checks; any doubt ends with `RK_FM_STATUS_LAYOUT` before data, and rk_analogd falls back to
     Classic. `RK_FM_CAP_IQ8X4` is now reported by every G3 IQ8X4 build. Command 27 is retired.
   - `quad8_layout_matches` now accepts a 16-byte record with two different samples (bw=5); the
     kernel uses the first of the two (no averaging). rk_analogd always sets bw=4, so the stream is
     stride 2; averaging at bw=5 is left for when a reason shows.
   - The check on our unit: `echo iq8x4-probe >> /dev/raven-analog/analog.cmd` (one 256 KiB
     `CMD_IQ_CAPTURE`, mask 0x0f, stock word; any word can still be given), pull `iq8x4.raw`, run
     `python -m raven_analog.iq8x4 classify iq8x4.raw`: verdict `iq8x4` confirms the report. The
     probe does not align path modes, so its coherence test takes the best of lags −2..2.
   - **Ring** (#17 P0): upstream reports stock writing 16-bit I/Q to `0x73200000..0x73277fff` at
     10 MHz and `0x73200000..0x732effff` at 20 MHz, plus from `0x733c0000` up; a ring across those
     gave samples 16 times too loud and torn lines every 4 ms. Since 2026-12-12 our quiet ring is
     upstream's window, `0x732f0000..0x733a3fff` (six 1 ms subframes at 10 MHz, three at 20 MHz),
     output `0x733a4000..0x733b3fff`, MPU R13 cacheable `0x732c0000..0x733bffff`: clear of both
     stock areas and of `0x733c0000` (the old `0x73280000` ring overlapped the 20 MHz area). A
     ring that stock writes still shows up as hook overruns or a layout reject.
   - **20 MHz Classic** (2026-12-12, source-code verified, compiled, host-tested; not run on the
     goggles): rk_analogd tunes at bw 5 by default (`set-bw 10|20`, status `bw_mhz`) when the
     hook reports `RK_FM_CAP_BW20`; Quadversity and scans stay at bw 4. At bw 5 the hook streams
     FM_S8 through the Classic path only: 16-byte records (30.72 MS/s), the lane's two samples
     averaged (`classic_fm_avg2`, `shadd16`) to 15.36 MS/s, so the daemon's decoder is unchanged;
     antenna picked each ms (auto) or fixed. `CMD_SET_BW` swaps the L1C receiver-count word
     (`0x7302f8a8`: `0xfe1ff7fb` ↔ `0xbf004608`) so all four receivers stay on at 20 MHz, back at
     bw 4 and on restore, and lets a held search go so the next hold waits for fresh windows.
     All from upstream tinkerglass hook.c (MIT, LAP87 and contributors; reported by another
     implementation: the averaged 20 MHz had less grain than 10 MHz at -68 to -74 dB, plain
     20 MHz decimation was erratic).
   - **Quadversity on the goggles** (2026-12-12, owner decision; source-code verified, compiled,
     host-tested; not run on the goggles): the hook streams IQ8X4 records (`RK_FMT_IQ8X4` = 9,
     4092 a block; at bw 5 the byte-wise pair mean, `quad8_copy`) and reports
     `RK_FM_CAP_IQ8X4_RAW` instead of `RK_FM_CAP_IQ8X4`. rk_analogd's reader combines them
     (`device/rk_quad8.c`: `quad8_weights` from `quad.c` + the scalar model of the M7 `quad8_fm`,
     host-tested bit-exact against the M7 path, `host/tests/test_quad8_a53.py`) into FM_S8 slots of
     up to 8 blocks, so the demod thread is unchanged. Both bandwidths. The release hook went from
     24,376 to 23,312 B (1,264 B free). Open: 8 B a sample is 122.9 MB/s over USB, against
     114.5-117.9 MB/s measured on our unit (upstream tinkerglass reports 123 MB/s without loss);
     the loss shows as `quad_lost_permille`, and over 10 % for 3 s falls back to Classic. If our
     link stays short, a 6-bit record (6 B a sample, 92 MB/s) is the next step.
   - **Fusion on the AP, phase on the goggles** (2026-12-12, for a side-by-side test with the
     above; source-code verified, compiled, host- and qemu-arm-tested; not run on the goggles).
     `set-quad-path ap|e3t` in `analog.cmd` (default `ap`; `analog.status` `quad_path`). With `ap`
     the hook runs the M7 estimator and combiner (`quad8_iq_ring` in `quad.c`, Thumb-2 kernels
     `quad8_iq` / `quad8_iq_avg` in `quad_fm.S`: the `quad8_fm` loop with the phase step replaced by
     a store of the combined vector) and streams `RK_FMT_QIQ16` = 10: 8184 words a block,
     `Im << 16 | Re` int16, 4 B a sample (61.4 MB/s) instead of 8 (122.9 MB/s); caps bit
     `RK_FM_CAP_QIQ16`. rk_analogd only takes the phase (`rk_qiq16_block` in `rk_quad8.c`), which
     leaves room for a channel filter before it later. Checks: qemu-arm runs the asm against the C
     model and its phase against `quad8_fm` (`host/tests/data/quad8_arm_check.c`); the full route
     equals the M7 discriminator bit for bit (`test_ap_fusion_then_e3t_phase`). To fit both paths
     the release hook drops the two-chain selector (`classic_ring`/`classic_score`, CAP_DUAL) from
     IQ8X4 builds: 23,624 B (952 B free).
3. **Package and mode** (source-code verified; daemon compiled for aarch64, UI syntax-checked
   against stub headers only). `mod/mod.json` builds the hook with `-DRK_QUAD_IQ8X4` instead of
   `-DRK_CLASSIC_ONLY`: Classic + the IQ8X4 quad path (the bench power meters are kept). The
   Classic code paths are unchanged, but the shipped hook is a different binary: for an A/B, or if
   Classic misbehaves, `RAVEN_S2_CLASSIC_ONLY=1 ./mod/package.sh ...` builds the old Classic-only hook
   (byte-identical to the C4 one). `rk_analogd`: `set-demod quadversity` / `set-demod classic`;
   status `demod=quadversity|classic|classic-fallback`, `quad_fallback=layout|stream|unsupported`,
   `quad_active`. Fallbacks: `unsupported` (the hook lacks `RK_FM_CAP_IQ8X4`: not a G3 IQ8X4
   build), `layout` (the hook's rate/layout check refused), `stream` (three seconds
   in a row with ≥ 4 hook overrun flags, `QUAD_OVERRUNS_PER_S` / `QUAD_OVERRUN_STRIKES`). Quadversity
   does not combine with the persistent FM session (Classic-tested path). Mod: the channels popup
   has a **Receiver Mode** row (Classic / Quadversity, saved in `analog.conf`, switches a running
   receiver), the subtitle shows the mode the receiver reports (`Classic (FALLBACK)`), and the view
   start asks for the saved mode.
4. **ITCM** (measured from the build): the release hook (`RK_QUAD_IQ8X4 RK_G3_SHARED_SCRATCH`) is
   23,908 B of 24,576 (with `rk_cal_align`; 23,836 B before it) (Classic-only 20,035 B, the IQ16 quad build 22,716 B). IQ8X4 alone added
   2,388 B, so the quad path's record format is a build choice: `RK_QUAD_IQ8X4` compiles the IQ8X4
   path and drops the IQ16 quad kernels (the plan's step 4); without it the IQ16 quad build is as
   before. `QUAD_ALL` builds both (host and qemu tests). The async-USB and persistent comparison
   builds do not fit next to IQ8X4 (overflow 0.8 / 1.5 KiB): `package.sh` builds them Classic-only.
   `g3_1400` and `n3_0900` still build in every configuration (IQ8X4 is refused at run time off G3).
5. **Gate (not run):** on the goggles, confirm the IQ8X4 bytes with `iq8x4-probe` (2), then the Gate D checks in
   [HARDWARE-VALIDATION.md](HARDWARE-VALIDATION.md): `CMD_PROF_STATS` cycles per sample within
   budget at 15.36 MS/s (*calculated* from the source: ~17 instructions of load, unpack and MAC
   plus the 14-instruction discriminator, ~31 per sample against ~25 in the IQ16 kernel and a
   budget of ~40 cycles per sample at 620 MHz together with the cache, ring and USB work; the
   M7's dual issue is not counted; not measured), zero
   `st_gap_overrun` from the hook, the fusion gain measured against Classic on the same flight, and
   stock recovery unchanged.

### Phase D speed-ups taken from upstream tinkerglass (2026-12-11)

Checked against `tinkerglass-org/tinkerglass` main `7e2587e` (`mods/analog`). Every figure below is
upstream's, on fw 1600 (*reported by another implementation*); ours are source-code verified and
host/ARM-tested only, not run on the goggles.

| Change | Where | Upstream's evidence | Ours |
|---|---|---|---|
| Slow DC tracking on by default (`dc_slow=1`; `set-dc-cal 0` = stock) | `device/rk_analogd.c` `g_dc_slow_cfg` | the fast DC estimate removes 14 % of an FM signal on average, up to 55 % | the hook's `CMD_DC_CAL` existed (opt-in); restored on `go_digital` |
| USB TX pool in the release hook, 32 KiB by default (`<ipc>/usb_tx_pool` overrides, `RAVEN_S2_USB_TX_POOL=0` builds without) | `mod/mod.json`, `g_usb_pool` | 2 KiB → 32 KiB transfers, 31 → 94 MB/s | already verified on our unit for transport and persistent FM ([USB-TX-POOL.md](USB-TX-POOL.md)); FM_S8 needs 15 MB/s, so the gain is 16× fewer transfers (interrupts, ZLPs) on the M7 |
| IQ8X4 bias correction: bytes sit ~0.47 LSB low (the dump's `>> 4` rounds down) | `quad8_weights` (+120/256 on the probes), `quad8_lanes` `lanes[4]`, `sample8` `QADD16` | measured on recordings 2026-12-10 | host: weak floor-quantised scene, FM error 76.0 → 71.3; qemu: kernel == model incl. saturation; +2 instructions a sample |
| `PLD` once per two samples, ~12 records ahead | `quad_fm.S` `kernel` (all kernels) | 21.5 → 19.5 cycles a sample (bw=5) | ARM-emulated for equality only (a hint: no effect on results) |
| Whole D-cache clean + invalidate by set/way for spans past 2× the cache's lines | `rk_m7_cache.h` `rk_dcache_inv` | 13.8 → 12.4 cycles a sample at bw=4 | source-code verified |

Not taken: ~~**search hold** stays opt-in~~ (reversed 2026-12-12: on by default now that the
daemon has its own gain control, which opens a new held window with each gain write; the hold
applies only with `set-gain auto` or a fixed dB, not `set-gain stock`; `set-search-hold 0` turns it
off). ~~**E3T-side MRC** (upstream sends raw IQ8X4 at ~123 MB/s
and combines on the A53): our M7 fusion sends 15 MB/s and needs no wide USB.~~ (reversed 2026-12-12,
owner: combining moved to the A53 to free the hook's ITCM; same estimator and discriminator.) **Upstream's decoder**:
the OpenDJI design C4 replaced.

Release hook: 24,336 B of 24,576 (240 B left) then; 23,312 B after 2026-12-12 (IQ8X4 combining on the A53). The packed-stores bench variant no longer fits with
the pool (36 B over) and builds without it.

## 4. Result if all phases land

| | Now | Target |
|---|---|---|
| Stages (diagram) | 17 | 10 |
| Daemon data threads | reader, prep, sync, decode (+ main) | reader, CVBS (1–2) (+ main); C3/C4: reader, sync, decode (+ main) |
| Decoder paths | float + Q13 + decim + legacy gate | one fixed-point NEON (C4, in source) |
| Per-sample float writes/reads | job `df[]` + line copies (~120 MB/s) | none (int16 in registers/L1) |
| Whole-frame copies per field | 3 (default path) + stripe copy (beam) | 0 (decoder writes the slot, viewer scales from it) |
| Data-path RAM | ~10 MiB | ~2.6 MiB (ring 1.5 + 3 NV12 slots 1.0 + descriptors) |
| Scaler | nearest, parity-blind | bicubic, parity-aware, shared by beam and fallback |
| M7 | Classic (single lane, power-meter switch) | IQ8X4 coherent fusion + FM; Classic as fallback |

These are *calculated* targets. Each phase's gate is what counts.

## 5. Order and owners

1. Phase A (#20/#22): can start now, no decoder risk.
2. Phase B (#6 P0): done in source (host-tested); makes phase C's output contract final.
3. Phase C (#6/#11/#21): C1 (descriptors and the fixed-point pixel stage), C2 (the sync at
   3.84 MS/s), C3 (ring ownership) and C4 (the old paths deleted) are in source. Next: the step 5
   gate on the goggles with the C3 build (PR #48), then merge C4.
4. Bicubic scaler (#22): after A. It needs only the native-height slot and the ready-row watermark.
5. Phase D (#17): in source (2026-12-11), capture per upstream tinkerglass (stock word, mask 0x0f,
   path-mode alignment). Next on the goggles: `iq8x4-probe` + `raven_analog.iq8x4 classify`, then
   Gate D.

Must remain (AGENTS.md): `quad_fm.S` / `classic_fm`, coherent pre-detection combining, the FM_S8
wire format and `rk_blk_hdr`, stock recovery, the quiet DMA ring + `rk_cache_off()` on every exit,
the Classic mode, and the `g3_1400` / `n3_0900` builds.
