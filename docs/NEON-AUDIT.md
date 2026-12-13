# NEON audit and numerical/performance regression (#23): first pass

Status: 2026-12-10. PC work, the first #23 changes (§7-10), and the first run on the goggles (§11). §1-10 were PC work; §11 is the first run on the goggles.
Claims are graded: **proven** (run or tested), **hypothesis** (expected, not measured on E3T),
**refuted**. #23 asks for measured E3T speed-ups; this pass builds the tools and the baseline
the measurements need, and lists where the work belongs. It changes no decoder behaviour.

> **Since Phase C4 (2026-12-11, `docs/PIPELINE-SIMPLIFICATION-PLAN.md`):** the float, Q13, decimated
> and legacy-gate paths this audit measured are deleted; the decoder has one fixed-point path fed
> the receive blocks in place. The harness options `mode=`, `gate=`, `job=` and `fx=` and the IPC
> switches `cvbs_q13`, `cvbs_q13_gate`, `cvbs_gate`, `decim` and `usb_loan` named below no longer
> exist. `neon_regress` now checks a recorded golden output and the true line starts instead of a
> float reference. The sections below are the record of what was measured then.

## 1. What was added

| Piece | What it does |
|---|---|
| `RK_NO_NEON` in `device/rk_cvbs_demod.c` | Turns off the hand-written NEON paths. With `-fno-vectorize -fno-slp-vectorize` too, the same source builds as a plain-C reference. The release build is unchanged. |
| `device/tests/rk_cvbs_regress.c` | Harness: one FM_S8 file through the decoder's own stream API (`rk_cvbs_s4_prepare` + `rk_cvbs_s4_run`, as `rk_analogd` calls them). Prints one hash per decoded field, p50/p95/p99/max per-job times for both halves, and the decoder's own per-stage counters. Options: decoder path, colour, standard, job size, USB-style fragmentation, known gaps. |
| `host/raven_analog/neon_regress.py` | `inputs` (shared FM_S8 inputs), `host` (build and run on a PC), `device` (NEON vs plain C on the goggles, from a RAM folder), `audit` (SIMD instructions per function in a release binary). |
| `host/tests/test_neon_regress.py` | Runs the PC regression, checks that the plain-C reference really has no SIMD arithmetic, and records two decoder findings (§5) as tests. |

### Shared inputs (generated, deterministic, no RF capture)

| Input | Content |
|---|---|
| `bars_ntsc`, `bars_pal` | 75 % colour bars with burst, a white box moving every field (a field out of order changes its hash), 8 fields |
| `fade_pal` | PAL bars through a real FM channel: phase modulation, complex noise, discriminator. CNR 30 dB, falling to 6 dB, so FM clicks appear |
| `clip_ntsc` | NTSC bars with 2.5× deviation: the FM_S8 codes saturate at ±127 |
| `noise` | Discriminator output with no carrier (VTX off) |

Each input runs through the float path (the live default: `<ipc>/cvbs_q13` is off by default), Q13
and Q13 with the native gate. Each is fed as whole jobs and as jobs split into 1-20000-sample
segments, and with two known gaps (2401 samples mid-job, then 150000).

## 2. How to run

```
python -m raven_analog.neon_regress host                 # this PC: plain C only
python -m raven_analog.neon_regress device --json r.json # goggles: NEON vs plain C, same input
python -m raven_analog.neon_regress audit build/audit/rk_analogd build/launcher/bin/analog_view
```

`device` builds both variants with the NDK and the release code-generation flags of
`device/build.sh` (`-mcpu=cortex-a53 -O2 -fno-math-errno`). It runs them from `/dev/rk-regress`
(tmpfs, refused otherwise) and deletes that folder afterwards. It needs root ADB, as the launcher
does, and the receiver does not need to run.

## 3. Results on this PC (proven, x86, plain C only)

- Every path locks and decodes 8 fields on the bars, the clipped input and the fade (`fade_pal`
  still decodes at 6 dB CNR). Colour locks on both bars inputs.
- **Fragmentation does not change the output:** identical field hashes whether a job reaches the
  decoder as one segment or as up to 64 USB-sized pieces, for all three paths. Same output on
  repeated runs.
- Decoding continues after both known gaps (≥ 5 fields).
- CPU share per stage (PC, ranking only, **not** E3T numbers):

| Path (bars NTSC) | FM | gate | sync | decode | PC throughput |
|---|---|---|---|---|---|
| float (live default) | 7 % | 21 % | 24 % | 49 % | 107 MS/s |
| Q13 | 15 % | 18 % | 27 % | 40 % | 93 MS/s |
| Q13 + native gate | 12 % | 11 % | 30 % | 47 % | 101 MS/s |

  On the fade, Q13's sync share rises to 36-40 %: the noisier the input, the more samples drop
  out of the 4-sample fast path into the per-sample path.

The PC cannot run NEON (no aarch64 emulator here), so NEON-vs-plain-C equality is **not yet
shown**. The NEON paths in the decoder are integer arithmetic and an exact early-exit test, and
both builds use the same floating-point contraction, so the expected tolerance is **zero**: any
hash difference on the goggles is a bug (hypothesis until `device` runs).

## 4. The release binaries (proven, from disassembly)

`rk_analogd` built by `device/build.sh` (34,151 instructions: 1,156 SIMD arithmetic, 1,373 vector
moves). `analog_view` from the launcher build (11,802: 156 SIMD arithmetic). Hot functions:

| Function | Insns | SIMD arith | Scalar float | What it is |
|---|---|---|---|---|
| `decode_scanline` | 1272 | 249 | 454 | per-pixel luma/chroma, compiler-vectorised in parts |
| `rk_s4_fm` | 1412 | 228 | 305 | FM_S8 → float discriminator + declick + line power |
| `rk_gate_classify` | 1440 | 35 | 226 | per-line gate statistics |
| `process_baseband_sample` | 548 | 9 | 128 | per-sample sync state machine |
| `rk_process_df` | 328 | 16 | 105 | sync loop fast path |
| `rk_cvbs_s4_prepare` | 464 | 25 | 32 | holds the inlined Q13 prepare (hand NEON widening) |
| `scale_decoded_line` | 820 | 0 | 192 | row placement into the canvas |
| `scale_yuv_line` | 608 | 2 | 0 | packed YUV → NV12 (229 vector moves: the row copies) |
| `memcpy` (own, freestanding) | 180 | 0 | 2 | 8-byte words, 32 B per iteration |

- **Hand-written NEON is rare.** The decoder has two NEON spots: the FM_S8 → Q13 widening, and
  the 4-sample minimum test in the Q13 sync fast path. The viewer has its frame conversion and
  the VIDEO0 row helpers. Most SIMD in the release daemon comes from compiler
  auto-vectorisation.
- The plain-C reference build has **zero** SIMD arithmetic (only zeroing and block copies on q
  registers). A test checks this, so the comparison really is NEON against plain C.

## 5. Findings, and which issue owns each

| # | Finding | Grade | Owner |
|---|---|---|---|
| F1 | **Auto standard never detected PAL in stream mode** (the NTSC line clock wraps at 263, so a PAL V-sync never came above line 285). **Fixed (§8):** detection from the field length. | proven on synthetic PAL; real PAL camera not tested | #21 |
| F2 | **A nominal burst sits at the colour killer's lower edge.** 20 IRE burst after the baseband LPF: `burst_amp2` 0.013 (PAL), 0.016 (NTSC), against a window starting at 0.014. So PAL bars at nominal burst get no colour. The inputs here use a 30 IRE burst to exercise chroma. | proven on synthetic; hypothesis for real VTX levels | #6 |
| F3 | **No static with VTX off** (the gate blanked every line). **Fixed (§9):** raw mode draws the noise. | proven on synthetic | #18 |
| F4 | **The Q13 path wrote a float copy of every sample** (`g_df`) when the native gate was off, the "float mirror array" #23 rules out. **Done (§7):** removed. | proven | #23 |
| F5 | **The click check after the NEON widening was a per-sample scalar loop.** **Done (§7):** a 16-wide NEON test skips blocks without a click. | proven on the PC; E3T gain not measured | #23 |
| F6 | **`scale_yuv_line` is not vectorised** (2 SIMD instructions): a stride-2 deinterleave of packed YUV, then a vertical chroma average. It is the packed-YUV intermediate #6/#20 want removed ("delete passes first"), so it should be deleted by writing NV12 straight from the decoder, not vectorised. | proven (disassembly) | #6, #22 |
| F7 | **The gate (`rk_gate_classify`, 11-21 % of decoder CPU)** is mostly scalar float. **Removed from the default path (§9)**, kept behind `<ipc>/cvbs_gate` for A/B. | proven | #18 |
| F8 | **Necessarily scalar:** `process_baseband_sample` and the sync loops (`rk_process_df`, `rk_process_q13`) are recursive filters plus a pulse state machine, in chronological order. They stay scalar and bounded; Q13 already steps 4 samples at a time in idle video. | proven (source) | #21 |
| F9 | **`decode_scanline` is the largest stage** (2026-12-10: moved to its own thread, §13; a fixed-point scanline is still open) (~40-50 % on the PC). It is per-pixel float with a 1-pole chroma IIR across pixels. A fixed-point NEON scanline (luma and the burst correlation vectorised, the chroma IIR kept exact or reformulated with proof) is the main E3T win, but it is #6's decoder work, measured with this harness. | hypothesis (needs E3T) | #6 |
| F10 | **The daemon's own `memcpy` copies 8 bytes at a time** (freestanding build, `-fno-builtin`); `memmove` copies bytes. A 16-byte q-register copy may help the row copies. Measure on E3T before changing (#23: no custom copies without evidence). | hypothesis | #11 |
| F11 | **The decoder's output depended on where jobs end** (the sync loops' fast paths restarted their blocks at every job). **Fixed (§10)** for the float and Q13 paths; the optional 2x decimator (`<ipc>/decim`, off by default) still clamps its filter at each job edge. | proven (harness) | #21 |

## 6. Not done yet

- **On the goggles:** `neon_regress device` (NEON vs plain C equality, per-stage A53 timings,
  p50/p95/p99/max), CPU frequency, PMU cycles if readable, and the 60 s / 10 min runs.
- **The VIDEO0 scaler** (`mod/video0_plane.h`, the beam path) is not in the harness yet: it needs
  the display headers. Next step for #22.
- **Optical latency, beam misses, UI/DVR load:** need the full pipeline on the goggles (#20).
- **F1** (§8), **F3/F7** (§9), **F4/F5** (§7) and **F11** (§10) are done; F2, F6, F8-F10 go to their owners.

## 7. First change: Q13 prepare without the float copy, click check in NEON (F4, F5)

- **One Q13 gate.** The Q13 path always classifies lines on the Q13 samples (`rk_q13_line_gate`),
  never on a float copy. The old switch (`rk_cvbs_set_q13_gate`, `<ipc>/cvbs_q13_gate`) is kept so
  callers still link, but does nothing; `q13_gate=` in the status now shows 1 whenever Q13 runs.
  Why this is safe: with FM_S8 there is no line power (all lines equal, so the power gate never
  fires), and the 8-sample sums, bin edges and threshold are the float gate's exactly. Checked:
  the old code gave identical field hashes with the switch on and off on every input.
- **Click check in NEON** (`rk_q13_declick`): `|code| >= first_click` tested 16 codes at a time
  (`abs`, `cmhs`, `umaxv`); a block with no click is skipped, one with a click goes through the
  same per-sample code as before. Same output sample for sample by construction, and tested
  against a Python model (lengths around the block size, thresholds 0/1/40/128/129, code -128,
  declick on and off).
- **Proof of equal output (proven, PC):** old (with and without the native gate) against new, all
  5 inputs × fragmentation 0/7/3 × with and without gaps: 60 comparisons, 0 field-hash
  differences.
- **Speed (PC, plain C path, so without the NEON test):** prepare p50 per job, PAL bars:
  old Q13 317 µs, old Q13 + native gate 210 µs, new 179 µs (fade: 317 / 208 / 179). On the PC the
  gain comes from the dropped float copy and the per-line loop; the NEON skip only runs on E3T.
  **The E3T gain is not measured** (`neon_regress device`).
- The release `rk_analogd` changes (154,896 → 155,520 bytes); the float path, the live default,
  is not touched.

## 8. PAL auto-detect from the field length (F1, #21)

- **Cause:** in stream mode the decoder starts as NTSC and its line clock wraps at line 263. A PAL
  field is 312.5 lines, so its V-sync arrives near line 50 of the next NTSC count, and the only
  rule that switched to PAL (an accepted V-sync above line 285) could never fire.
- **Fix** (`rk_std_from_field_length` in `device/rk_cvbs_demod.c`): every V-sync train votes from
  the time since the previous one, independent of the line count. 16.68 ms ± 0.6 ms is NTSC,
  20.00 ms ± 0.6 ms is PAL, anything else clears the votes. Three agreeing fields that disagree
  with the current standard switch it (both ways), and the next V-sync is accepted wherever the
  old line clock stands. Only with `set-std auto`; a forced standard is untouched.
- **Proven (PC, synthetic):** PAL bars and the PAL fade in auto now end as PAL, in the float and
  Q13 paths, whole and fragmented. Fields 0-1 are decoded as NTSC, fields 2-3 are transition
  fields, colour from field 3 on, then full 288-row PAL fields; under 0.1 s. NTSC in auto, every
  forced standard and the no-carrier input are unchanged: old vs new in 64 runs (float/Q13,
  fragmentation 0/7, with and without gaps), 0 field-hash differences. Test:
  `test_auto_standard_detects_pal_and_keeps_ntsc` (replaces the strict xfail).
- **Not tested:** a real PAL camera, and PAL → NTSC on real signals (the same rule; covered only
  by code reading). Check on the goggles with a PAL camera and `set-std auto`.

## 9. Raw video: no quality gate (#18, decoder and daemon part)

- **Default is raw** (`rk_cvbs_set_raw(1)`): every received sample is demodulated and drawn.
  - No line is skipped for signal quality: the per-line classifier (`rk_gate_classify`: click
    count, histogram sync level, broken-line runs) no longer runs, the job is decoded as one
    contiguous stretch (`rk_decode_all`).
  - Jobs shorter than a line are decoded instead of dropped (with 700-sample jobs the old code
    showed no picture at all).
  - Rows are drawn before the first accepted V-sync, on the flywheel's line count, so no carrier
    shows static instead of a blank screen. A real picture may sit at the wrong height for up to
    one field before the first V-sync places it.
  - The daemon's RX-away fence is off by default (`g_fence_drop = 0`): a level drop does not prove
    the receiver left the channel (fading looks the same), and the fence turned received samples
    into a fake gap.
- **Kept:** the sync detector, flywheel, V-sync acceptance rules, real gap accounting
  (`st_gap_overrun/other`), declick (a per-sample presentation filter that never removes a line;
  still on by default, `set-declick 0` for the pure raw baseline).
- **A/B switches (not for normal use):** `<ipc>/cvbs_gate` = 1 brings back the legacy gate,
  `<ipc>/rx_fence` = 40 the old fence. Status: `raw=`, `quality_skipped=` (samples the legacy gate
  skipped: must stay 0 in raw), `rx_fence=`.
- **Proven (PC, synthetic):**
  - Legacy gate (`gate=1`) equals the old code exactly: 160 runs (5 inputs, float/Q13, auto/PAL,
    whole and 700-sample jobs, fragmentation, gaps), 0 field-hash differences.
  - Raw: no carrier gives full 240-row fields of static; 700-sample jobs decode the same 8 fields
    as whole jobs; `quality_skipped` is 0 for every input and plan; all real-signal inputs lock as
    before (the fade at 6 dB CNR was never gated even by the old code: the legacy gate only ever
    removed the no-carrier input here).
  - PC throughput without the gate: +10-23 % (e.g. NTSC bars float 93 → 114 MS/s, Q13 83 → 102).
- **Observation:** on pure noise about 60 % of the static rows pass the colour killer (colour
  static). For #6 (colour killer on noise).
- **Not done here (other owners or need the goggles):** field shedding `SB_SHED` (#11), antenna
  switch guard and gap reason split (#5/#15), beam aborts on gaps (#22), publication counters
  (#20), job-boundary determinism (F11, #21), and the live A/B on the goggles.

## 10. Output independent of job boundaries (F11, #21)

- **Cause:** both sync loops have a fast path for idle video that works in fixed blocks of the
  sample stream, and those blocks restarted at every call, i.e. at every job:
  - float (`rk_process_df`): the sync/white level trackers are updated once per 16-sample block;
    a block cut by the job end was dropped without its update;
  - Q13 (`rk_process_q13`): samples go in groups of 4 (fast group or 4 per-sample steps), the
    level update every 4 groups; a < 4-sample job tail always went through the per-sample path.
  The same signal split into different job sizes gave different field hashes in every field.
- **Fix:** the open block crosses the job boundary instead.
  - Float: `g_st.fast_phase` carries the samples into the current 16-sample block; a block ends
    only at 16 samples, a sync event, or the end of the line (as before), never at a job end.
  - Q13: `g_st.q13_groups` carries the group count of the current fast run, and a job tail of
    < 4 samples waits in `g_st.q13_tail` and is completed by the next job's first samples
    (`rk_process_q13` wraps `rk_process_q13_core`). Held-back samples are decoded before a gap
    (`rk_cvbs_skip` flushes them) or when the next job is float; `stream_begin` drops them.
    So up to 3 samples (0.2 µs) are decoded one job later.
- **Proven (PC, synthetic):** every input, float and Q13, auto and PAL: jobs of 1, 3, 300, 700,
  4097, 5000 and 65535 samples and random fragmentation give exactly the fields of whole jobs:
  90 runs without gaps and 100 with three gaps (2401, 3 and 150000 samples), 0 differences.
  `neon_regress host` now checks 700- and 4097-sample jobs for every case and mode; test
  `test_output_does_not_depend_on_where_jobs_end`.
- **Effect:** with whole jobs the output changes slightly on real-signal inputs (the old whole
  jobs had boundaries too): bars still lock in both paths, same field counts, no-carrier output
  unchanged. PC speed: −3 % (float 114 → 111 MS/s, Q13 98 → 95, best of 3), within run-to-run
  spread here; measure on the goggles.

## 11. On the goggles (2026-12-10, proven)

Run: `neon_regress device` on our unit (fw 01.00.1600, tinkerglass `v0.3.0-d6e7c46d` boot install
running, receiver idle), decoder at `job-boundaries` (#35-#39). All four A53 cores at 1.2 GHz
(`userspace` governor). The goggles had been up 4 minutes, load average 10 (DJI services
starting), so the speeds below are pessimistic. RAM folder `/dev/rk-regress`, removed afterwards.

**Harness fixes needed for the device:**
- Static NDK r26 executables refuse to start on the goggles ("TLS segment is underaligned:
  alignment is 8, needs to be at least 64"); the harness is now linked dynamically (PIE).

**NEON correctness:**
- **Hand-written NEON is exact (proven).** A build with only the hand-written NEON (`HAND`: no
  auto-vectorisation) gives bit-identical fields to the plain-C reference in all 70 runs: the
  FM_S8 → Q13 widening, the Q13 sync early-exit and the #23 click check.
- **The release build differs from plain C by rounding only (proven).** 20 of 70 runs had other
  field hashes (fade, clip, no carrier). Variant builds on the goggles: hand NEON alone =
  reference, auto-vectorisation alone ≠ reference, and with `-ffp-contract=off` in both the
  release and reference builds agree exactly. So the auto-vectorised loops fuse multiply-adds
  differently from the scalar code. Size, from row dumps (`dump=FILE`): never a missing or extra
  row (no timing change), at most 8 rows per input differ, by at most 1 code in Y, U or V.
- The earlier expectation "tolerance zero" (§3) is **refuted** for the release flags; it holds for
  the hand-written NEON. `neon_regress device` now checks both: `HAND` must equal plain C bit for
  bit, the release build must have the same rows within ±1 code (`PIXEL_TOLERANCE`).

**Speed on one A53 core (proven, under boot load):**

| Input | Path | Release | Hand NEON only | Plain C | Job run p50 / p99 | Share fm / sync / decode |
|---|---|---|---|---|---|---|
| NTSC bars | float | 10.1 MS/s | 9.6 | 7.7 | 12.1 / 13.1 ms | 9 / 32 / 59 % |
| NTSC bars | Q13 | 8.9 MS/s | 8.9 | 8.6 | 13.7 / 22.5 ms | 4 / 41 / 55 % |
| PAL fade | float | 9.9 MS/s | 9.2 | 9.4 | 12.3 / 13.3 ms | 10 / 32 / 58 % |
| PAL fade | Q13 | 7.9 MS/s | 7.8 | 7.4 | 14.9 / 19.5 ms | 3 / 52 / 45 % |
| no carrier | float | 7.4 MS/s | 7.5 | 7.6 | 16.3 / 18.9 ms | 8 / 54 / 38 % |
| no carrier | Q13 | 5.5 MS/s | 4.8 | 5.5 | 21.5 / 22.7 ms | 9 / 64 / 27 % |

(Jobs of 130,944 samples = 8.5 ms of signal; colour on; prepare is 0.4-2 ms of that.)

- **The decoder thread cannot keep real time on one core:** sync + decode take ~12 ms per 8.5 ms
  of signal (about 0.7x real time, 15.36 MS/s needed). This matches the field shedding seen live
  and is the number #6 and #11 have to move. Decode (scanline + colour) is the largest stage,
  as on the PC.
- **Q13 is not faster than float on the A53.** Its FM step is cheaper, but its sync loop costs
  more (40-64 % vs 32-54 %). The float path, the live default, is the right one today.
- **Raw static costs more than video:** no carrier runs at 5.5-7.4 MS/s, as the sync loop seldom
  gets its idle-video fast path. Relevant to #18 (static is now drawn) and #11 (overload policy).
- Release vs plain C: float +5 to +30 %, Q13 +1 to +16 %; the hand NEON adds little on its own.

## 12. Live on the goggles with a VTX (2026-12-10, proven)

Setup: quad on R5 (5806 MHz), close by; RAM install of the tinkerglass analog mod (`twotoz_analog`
0.1.26 shell) with `rk_analogd.c`, `rk_cvbs_demod.c` and `rk_cvbs_stream.h` from this stack, and the
yield-fixed Sparrow2 hook (20,035 B, md5 `75b3588b`). Started from the mod's Classic entry.

- **Stable:** 90 s plus 30 s runs, no Sparrow2 reset, no USB errors, `hsync=100`, -36 dBm.
- **Raw path live:** `raw=1`, `quality_skipped=0`, `rx_fence=0`, `st_gate_lines=0`,
  `st_rx_away=0`.
- **Standard:** `standard=1` (NTSC) in auto with the quad's NTSC camera: auto-detect keeps NTSC
  (#36's NTSC side). PAL not tested (no PAL camera).
- **Picture:** the owner reports it looks good.
- **Throughput (per second):** 315-359 blocks, 25-62 fields decoded, 22-38 shown on VIDEO0, demod
  thread 98-100 %, 0-33 fields shed, `st_gap_overrun` ~4 M samples (the hook's skips, a known
  limit). Stage shares from the daemon: FM 17 %, sync loop 37 %, decode 50 %, scale 7 %. So the
  decoder thread is the bottleneck, as §11 measured (#6, #11).
- **Found:** `raw=`, `quality_skipped=` and `rx_fence=` were written only to the bench status;
  moved to the normal status, with `standard=` (0 none, 1 NTSC, 2 PAL).
- **Not tested live:** the legacy-gate A/B (the daemon reads `cvbs_gate`/`rx_fence` only at start;
  with -36 dBm the old gate would hardly fire), static with the VTX off, PAL auto-detect.

## 13. Decode thread (#6, #11, 2026-12-10, proven)

The scanline decode and the line sink (scaling into the VIDEO0 canvas) now run on their own
thread. Per line, the sync thread keeps the part the sync loop depends on: the sync-tip and
back-porch levels, which steer `sync_thr_locked` for the next line (`rk_line_begin`). It queues
a record: a copy of the samples, the levels, and the sink's view of the demod at that moment
(`struct rk_cvbs_line`). The decode thread runs the unchanged pixel code and the sink on the
record (`rk_line_decode`, `rk_line_finish`). The sink signature changed from
`(const fm_cvbs_demod_t *, unsigned row)` to `(const struct rk_cvbs_line *)`, because with a
queue the demod has moved on by the time the sink runs.

- **Sync points:** `rk_cvbs_s4_run` drains the queue when a field completes, so `fb` and the
  sink are complete before the daemon publishes the field. The daemon also drains before it
  touches the sink's beam state at a restart or gap. `pause_video` waits for the queue too.
- **Modes:** `rk_cvbs_decode_async(0|1|2, wait, wake)`: 0 inline (the old behaviour), 1 queued
  and drained on the caller's thread (tests), 2 a worker thread (futex). The daemon uses 2;
  `<ipc>/decode_thread` = 0 keeps the old inline path for A/B.
- **New profile stage:** `RK_CVBS_PROF_WAIT`, the time the sync thread waits for the decode
  thread (`st_wait_pct` in `analog.status`, `wait=` in the harness).
- **Same output:**
  - PC: against the previous code, every case and decoder path, whole and fragmented jobs, gaps,
    and job sizes 700 and 4097, decoded inline and queued: 140 runs, 0 field-hash differences.
    `neon_regress host` now checks queued against inline for every plan.
  - Goggles: `neon_regress device` runs the release build with a real decode thread (`async=2`)
    next to the inline one. 40 runs, identical, no problems.
- **Speed in the harness on one A53 (median MS/s, inline to threaded):**

  | Input | Inline | Threaded | Gain |
  |---|---|---|---|
  | NTSC bars | 9.31 | 12.71 | 1.36× |
  | PAL bars | 9.50 | 13.26 | 1.40× |
  | PAL fade | 7.98 | 12.69 | 1.59× |
  | Clipped NTSC | 9.29 | 12.93 | 1.39× |
  | No carrier | 5.58 | 7.48 | 1.34× |

  The harness also runs the prepare step on the sync thread. The daemon runs it on its own
  thread, so live the decoder thread is no longer the limit.
- **Live on R5:** 90 s, same setup as §12.

  | | §12 | Now |
  |---|---|---|
  | Decoded fields/s | 25–62 | 56–62 most seconds (NTSC is 59.94) |
  | Demod (sync) thread | 98–100 % | 57–79 % |
  | Decode thread | — | ~70–77 % (`st_dec_pct` + `st_scale_pct`) |
  | Fields shed per second | 0–33 | 0 most seconds; 12–30 in 3 of 18 samples |
  | Fields on VIDEO0 | 22–38 | 34–37 |

  `st_wait_pct` is 9–37 %: the decode thread is now the slower stage, so the sync thread waits
  for it at each field end.
- **Next limit:** VIDEO0 takes only ~36 fields/s while ~60 are published. The cap is after the
  decoder: the viewer's present path.

## 14. VIDEO0 present: the viewer's scaler (2026-12-10, proven)

After §13 the decoder published ~60 fields/s, but VIDEO0 showed only ~36. New per-second viewer
counters (`<run>/view.stats`, written by `analog_view`) found the cause:

- **Before the fix:** every present took ~27–30 ms, almost all of it in
  `v0_scale_nv12_rows` (scaling 640 × 240 up to 1920 × 1080 NV12). The cache flush took ~6–15 µs,
  the push ~50 µs, the FPS overlay ~40 µs. No buffer shortage (`busy=0`) and no waiting for the
  display. So the viewer was CPU-bound at ~37 frames/s.
- **Cause:** the scaler built each output row in the VIDEO0 buffer, then copied it to the next
  4–5 panel rows by reading it back from that buffer. The VIDEO0 buffers are mapped uncached
  (consistent with the flush costing microseconds), so each read-back was very slow.
- **Fix** (`mod/video0_plane.h`): build each row once in a cached 1920-byte stack buffer, and only
  write to VIDEO0. The pixels written are the same bytes as before. The beam-racing path uses the
  same function, so it gets the fix too.
- **Live on R5:**

  | | Before | After |
  |---|---|---|
  | Scale per frame | ~28 ms | ~1.1 ms |
  | Whole present (avg / max) | ~28 ms | ~1.2 ms / 2–5.5 ms |
  | Fields on VIDEO0 per second | ~36 | 57–61 |

  VIDEO0 now gets every field the decoder publishes (58–61/s), at full NTSC field rate.

## 15. Two decode workers (v0.1.06, host-tested; goggles to do)

Measured on the goggles 2026-12-13 (`latency-checks`, quad on R1): the decode thread is 73-92 %
busy, the limit behind the field sheds (drops to ~55 fps) and the queue that delays the picture.
Profile per line on the PC (`pq=1`, NTSC at 16 dB): samples + FIR 22 %, burst 2 %, comb 20 %,
the chroma low-pass along the line 31 % (a serial recursion, in Sharp too), luma, matrix and
row 18 %.

The line decode is now two halves (`rk_cvbs_demod.c`):
- **`rk_line_front`**, ~3/4 of the work, needs only the line: samples, declick, FIR, the C2
  levels, the burst sums, pixel positions, the comb (luma before the black level) and the chroma
  demodulated on the free-running subcarrier (p = c cos, q = c sin) and low-passed there.
- **`rk_line_back`**, in line order: the field's picture level, the colour killer and PAL switch,
  the black level (`rk_fx_unblank`), the burst rotation of the filtered p, q into u, v
  (`rk_fx_rotate`; the filters are linear, so this equals the old order up to rounding), the
  vertical filters, the matrix and the row, the sink.

`<ipc>/decode_thread` is now the number of workers (default 2, 0..4; 1 the single thread
before). Each takes the next line, runs its front, waits for its turn and runs its back. Auto's
level for field F comes from the fields before it; the first line of F, once every line before
it is decoded, finishes F - 1 itself, the same moment as before. The tables are built only by
the sync thread, after the queue has drained (this also removes a race on a standard switch).
`st_dec_pct` adds the workers (percent of one core).

Host results: every row identical with 1, 2 and 3 workers, in Sharp, Auto and Rescue, across
uneven blocks and gaps (`test_two_or_more_decode_workers_give_the_same_rows`, 10 of 10 runs);
the harness now runs threads on Windows too. Picture (picture_bench, 99..10 dB): Sharp the same
to 0.01 dB, Auto within +-0.04 dB. Throughput of the whole harness on the PC (sync stage
included): Sharp 163 -> 221 MS/s, Auto 148 -> 184 MS/s with 2 workers. Goldens re-recorded
(rounding of the chroma only).

On the goggles: `st_dec_pct`, `st_shed`, `st_wait_pct` and fields/s with `decode_thread` 1 and 2.

## 16. Shedding on backlog time (v0.1.06, host-tested; goggles to do)

With async field ends (`latency-checks`) the next field was shed when more than 160 lines waited
for the decode thread. The sync stage queues a block's lines at once, and after a USB hiccup a
run of blocks: a burst of lines that two workers clear in a few ms, yet past 160 lines. Those
samples arrive late whatever the decoder does, so the shed gains little (~2 ms of p95) and costs
a visible field; with a slow decoder, 160 lines are far more than 10 ms and the delay grew.

Now the decoder measures the workers' time per line while lines are queued (an average over ~16
lines, `rk_cvbs_set_clock`), and `rk_cvbs_decode_backlog_us` gives the queued lines as time on the
screen. The daemon sheds above `<ipc>/shed_us` (default 12000; 0 off; `shed_lines` > 0 brings the
line count back for A/B). New in `analog.status`: `st_backlog_max_us` (the largest backlog this
second) and `st_line_ns` (time per line).

Host, 2 s of bars fed in real time (harness `rt=1`, USB hiccups `hiccup=MS:EVERY`, a slow sink
`slow=US`), two workers, no drain; fields shed of 120 and line delay (arrival to sink) p99:

| Case | none | 160 lines | 8 ms | 12 ms | 16 ms |
|---|---|---|---|---|---|
| ~30 us a line, no hiccups | 0, 1.0 | 0, 1.0 | 0, 1.0 | 0, 1.1 | 0, 1.0 |
| 10 ms hiccup / 50 ms | 0, 4.6 | 0, 4.6 | 0, 4.6 | 0, 4.6 | 0, 4.6 |
| 20 ms hiccup / 100 ms | 0, 8.7 | 20, 6.9 | 15, 8.0 | 4, 8.7 | 0, 8.7 |
| 30 ms hiccup / 200 ms | 0, 12.9 | 12, 6.5 | 10, 12.9 | 3, 12.9 | 0, 12.9 |
| overloaded, 70 us a line | | 17, 34.4 | 27, 30.3 | 15, 14.7 | 15, 24.1 |
| overloaded, 90 us a line | | 37, 38.5 | 41, 15.3 | 40, 15.7 | 35, 22.1 |

(`test_shedding_on_backlog_time`.) Remaining drops with the decoder keeping up come from
elsewhere: late USB blocks (`st_rx_gap3`, `st_rx_gap_max_us`) or VIDEO0 (`busy_skipped` in
`view.stats`); `st_line_ns` and `st_backlog_max_us` show whether the workers keep up.
