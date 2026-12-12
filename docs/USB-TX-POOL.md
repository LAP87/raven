# Larger usb0bulk10 TX buffers (Goggles 3 01.00.1600)

Status: **verified on actual Raven hardware** for raw transport and for the
persistent FM_S8 stream without a VTX signal (2026-12-09). Not yet checked with
live PAL/NTSC video, in flight, or over 10 min stream sessions (see "Open").

Lead: MacieG (Discord, 2026-12-09) reported that the stock radio USB driver
sends from five 2 KiB buffers and that larger buffers in LK SRAM raised the
throughput from ~31 MB/s to ~94-190 MB/s. Everything below was found and
measured independently on our own unit; no code from that implementation is
used.

## Stock driver (source-code verified, our AP ITCM dump, build 38460)

cherry-usb `f_bulk.c` on the Sparrow2 AP:

| What | AP address | Finding |
|---|---|---|
| `bulk_dev_init` | `0xa8d0` | sets write pool `[bulk+0x08]` = 2048 B, `[+0x0c]` = 5; read pool `[+0x10/+0x14]` the same |
| `bulk_open` | `0xac88` | allocates both pools (`0x12340`); write pool at `[bulk+0xb4]`, read pool at `[bulk+0xb0]` |
| `bulk_write` (ops[3]) | `0xae00` | loop: pool get (10 ticks), `memcpy(min(left, capacity))`, queue with the ZLP flag (`0x123d8(ep, req, 1)`); returns the bytes queued |
| completion | `0x123bc` | frees the dwc3 request and returns the pool request (`0x21ca8`); never reads the capacity |
| pool get / release | `0x21bd8` / `0x21ca8` | get returns handle `h`: `h[0]` data, `h[1]` offset, `h[2]` capacity, `h[3]` length; the stock data sits inline at `h + 0x34` |
| heap table | `0x37498` | `usb_heap` = `0x61001800`, 192 KiB, flag `0x200`; `usb_enum` = `0x61031800`, 64 KiB |

So `DEV_WRITE` copies the caller's data (which is why the source buffer is
free when it returns), and one 32 KiB block leaves as sixteen 2 KiB transfers,
each closed by a ZLP.

## Change

`CMD_USB_TX_POOL` (26, build option `RK_USB_TX_POOL`, `s2/rk_usb_pool.h`):

1. Checks that ops[3] is `bulk_write` and the write pool has five requests.
2. Compares the MPU attributes of our buffers with those of the stock pool
   buffers and refuses if they differ. On our unit both read `0x13080001`:
   Normal, non-cacheable, XN, full access. So `bulk_write`'s copy is visible
   to the dwc3 DMA without cache maintenance, the same as stock.
3. Takes all five write requests through the pool's own get. None can be
   IN_FLIGHT while it changes; if one doesn't come back within 100 ticks it
   answers `ST_NO_LOCK` and changes nothing.
4. Points each request at a fixed 32 KiB buffer in hook RAM and sets the
   capacity (8, 16 or 32 KiB), or back at `h + 0x34` / 2048 for stock, then
   releases all five. The read pool, the request objects and control
   responses are untouched. Restoring stock needs no saved state.

Memory: `.usbpool`, 5 x 32 KiB = 160 KiB at `0x61198000..0x611bffff`, the top
of the 256 KiB LK SRAM window the hook already used for `.bss`. `.bss` keeps
the first 96 KiB (it uses ~5 KiB), so a rebuilt hook never puts globals where
the driver may still copy. A scan of our AP, CP, CP2, L1C, L1C2 and DSP images
found no pointer into `0x61180000..0x611bffff`; every match decoded as
instruction bytes. That is source-code verified, not proof that nothing else
writes there at runtime. 64 KiB buffers would need 320 KiB, which is more
than this window, so they are not offered.

E3T side: `rk_analogd` sends it once while the stream is parked. Since 2026-12-11 (Phase D,
PR #50) the release hook is built with `RK_USB_TX_POOL` and the daemon asks for 32 KiB by
default; `/dev/raven-analog/usb_tx_pool` overrides it with `8`, `16` or `32` (KiB; `0` = stock).
`go_digital` restores stock. `bench.status` reports `usb_tx_pool_bytes` and
`usb_tx_pool_status`. The receiver already resubmits zero-length
completions; with 32 KiB transfers, a 32 KiB URB now completes full, so the
optional `usb_loan` path could take whole blocks (that receive path was removed in
Phase C4: the decoder holds ring slots until it has read them, so the reader always copies).

Code budget (cold command code built `minsize`, `RK_COLD` in `rk_s2_hook.c`):
persistent FM hook 22,901 / 24,576 B with the option (22,405 without it);
release hook 20,451 B with it, 20,019 B without. Before `RK_COLD` the
persistent hook with the option was 24,573 B.

## Measurements (verified on actual Raven hardware, 2026-12-09)

Hook loaded RAM-only with the DJIGoggles3Analog `bringup --no-band4`, measured
from the goggles with `device/rk_usbbench.c` (`CMD_BENCH_TX`: 64 KiB
`DEV_WRITE` calls, 64 x 4 KiB or 16 x 32/64 KiB URBs):

| TX buffer | MB/s (128 MiB) | transfers per 128 MiB | notes |
|---|---|---|---|
| 2 KiB (stock) | 28.4-30.1 | 65,536 | every completion 2048 B |
| 8 KiB | 73.4-74.6 | 16,384 | |
| 16 KiB | 97.3-97.9 | 8,192 | |
| 32 KiB | 114.5-117.9 | 4,096 | 1 GiB runs: 116.7 MB/s (32 KiB URBs), 115.2 MB/s (4 KiB URBs) |

Each transfer ends with a ZLP: on a URB of the transfer size the ZLP lands
on the next URB as a 0-byte completion (`zlp=` in the tool's output).

Integrity: `CMD_READ_MEM` of AP ITCM `0x400..0x50000` read at 2, 8, 16 and 32
KiB gives identical bytes (one md5). They match our Dec-7 dump except the
hooked init slot `0x898` and the AP's runtime data from `0x4d940`.
Switching back and forth between stock and larger sizes worked every time.

Persistent FM_S8 stream (`rk_analogd` with `s2_persistent_fm=1`, `bench=1`,
5806 MHz, no VTX on, `host/raven_analog/bench.py --seconds 30`):

| | stock 2 KiB | 32 KiB |
|---|---|---|
| FM samples delivered | 2.43 MS/s (16 % of 15.36) | 14.04 MS/s (91 %) |
| USB blocks | 79/s | 430/s |
| samples skipped by the hook (`gap_overrun`) | 82 % | 8.2 % |
| mean block spacing within a response | 12.6 ms | 2.33 ms (2.13 nominal) |
| resyncs / empty USB windows | 29 / 144 | 0 / 0 |
| E3T prep / demod CPU (one core) | 10.9 % / 13.2 % | 12.4 % / 14.2 % |

Under persistent FM the stock pool, not the 30 MB/s raw link, was the limit.
FM production and the 2 KiB copy-and-queue loop share the M7, and the
producer drops READY blocks while `bulk_write` waits for a free 2 KiB
request.

## Open

- Live PAL/NTSC video: fields/s, sync, latency p50/p95/p99 (no VTX during
  these runs).
- 60 s and 10 min stream sessions, retune, start/stop, disconnect and stock
  recovery with the option on.
- Hook-side DWT `usb_cycles` / `wait_cycles` (`CMD_PROF_STATS` v2) per mode.
- The remaining 8 % skip at 32 KiB: copy cost in `bulk_write` versus producer
  scheduling. Zero-copy (queueing the hook's own block) is a separate change.
- Other profiles: the addresses are build 38460 only; the runtime checks
  refuse other drivers, but nothing was tried elsewhere.
