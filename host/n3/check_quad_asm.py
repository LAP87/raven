"""Bit-exact Thumb-2 verification of s2/demods/fm_quad/quad_fm.S against scalar C math.

Assembles quad_fm.S with Cortex-M7 clang, disassembles the resulting ELF with
llvm-objdump, and interprets the exact assembled instructions on random and extreme test
vectors for quad8_iq (4-chain & 2-chain fast path) and quad8_iq_avg (stride 4).
"""
from pathlib import Path
import random
import re
import struct
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]


def s8(x: int) -> int:
    x &= 0xFF
    return x - 256 if x >= 128 else x


def s16(x: int) -> int:
    x &= 0xFFFF
    return x - 65536 if x >= 32768 else x


def s32(x: int) -> int:
    x &= 0xFFFFFFFF
    return x - (1 << 32) if x >= (1 << 31) else x


def sat16(x: int) -> int:
    return max(-32768, min(32767, x))


def u32(x: int) -> int:
    return x & 0xFFFFFFFF


def scalar_ref(rec_bytes: bytes, n: int, lanes: list[int], avg: bool) -> list[int]:
    wI = [s16(lanes[0]), s16(lanes[0] >> 16), s16(lanes[2]), s16(lanes[2] >> 16)]
    wQ = [s16(lanes[1]), s16(lanes[1] >> 16), s16(lanes[3]), s16(lanes[3] >> 16)]
    b_re = s16(lanes[4])
    b_im = s16(lanes[4] >> 16)
    step = 16 if avg else 8
    out = []
    for k in range(n):
        o = k * step
        vals = []
        for b in range(8):
            a = s8(rec_bytes[o + b])
            if avg:
                c = s8(rec_bytes[o + 8 + b])
                # ARM SHADD8: (a + c) >> 1 (floor division by 2, signed)
                a = (a + c) >> 1
            vals.append(a)
        re_s = sum(vals[2 * ch] * wI[ch] - vals[2 * ch + 1] * wQ[ch] for ch in range(4))
        im_s = sum(vals[2 * ch] * wQ[ch] + vals[2 * ch + 1] * wI[ch] for ch in range(4))
        # pkhtb dst, (im_s << 10), (re_s >> 6)  -> top16 = ((im_s << 10) >> 16) = im_s >> 6
        re16 = s16((re_s >> 6) & 0xFFFF)
        im16 = s16(((u32(im_s << 10)) >> 16) & 0xFFFF)
        re_sat = sat16(re16 + b_re) & 0xFFFF
        im_sat = sat16(im16 + b_im) & 0xFFFF
        out.append((im_sat << 16) | re_sat)
    return out


REG_MAP = {f"r{i}": i for i in range(16)}
REG_MAP.update({"sb": 9, "sl": 10, "fp": 11, "ip": 12, "sp": 13, "lr": 14, "pc": 15})


def parse_disasm(asm_text: str):
    funcs = {}
    insns = {}
    addrs = []
    cur = None
    for line in asm_text.splitlines():
        m = re.match(r"^[0-9a-f]+\s+<([^>]+)>:$", line.strip())
        if m:
            cur = m.group(1)
            continue
        m = re.match(r"^\s*([0-9a-f]+):\s+(\S+)(?:\s+(.*))?$", line)
        if m:
            addr = int(m.group(1), 16)
            op = m.group(2).lower()
            args = (m.group(3) or "").split("@")[0].split("<")[0].strip()
            if cur and cur not in funcs:
                funcs[cur] = addr
            insns[addr] = (op, args)
            addrs.append(addr)
    next_addr = {addrs[i]: addrs[i + 1] for i in range(len(addrs) - 1)}
    next_addr[addrs[-1]] = addrs[-1] + 4
    return funcs, insns, next_addr


def run_thumb(funcs, insns, next_addr, fname: str, rec_bytes: bytes, n: int, lanes: list[int]):
    # Flat virtual memory map: rec @ 0x10000, out @ 0x20000, lanes @ 0x30000, prev @ 0x31000, stack @ 0x40000
    mem = bytearray(0x50000)
    REC, OUT, LANES, PREV, SP0, RET_PC = 0x10000, 0x20000, 0x30000, 0x31000, 0x40000, 0xFFFFFFFE
    mem[REC : REC + len(rec_bytes)] = rec_bytes
    for i, w in enumerate(lanes):
        struct.pack_into("<I", mem, LANES + i * 4, u32(w))
    struct.pack_into("<I", mem, PREV, 0xDEADBEEF)
    struct.pack_into("<I", mem, SP0, PREV)

    regs = [0] * 16
    regs[0], regs[1], regs[2], regs[3] = REC, OUT, n, LANES
    for i in range(4, 12):
        regs[i] = 0xA5A50000 | i
    saved_callee = list(regs[4:12])
    regs[13] = SP0
    regs[14] = RET_PC
    pc = funcs[fname]
    flag_z = flag_c = flag_n = False

    def ridx(tok: str) -> int:
        return REG_MAP[tok.strip().rstrip("!")]

    def r32(a: int) -> int:
        return struct.unpack_from("<I", mem, a)[0]

    def w32(a: int, v: int) -> None:
        struct.pack_into("<I", mem, a, u32(v))

    steps = 0
    while pc != RET_PC:
        steps += 1
        assert steps < 200000, f"Infinite loop in {fname} at 0x{pc:x}"
        op, args = insns[pc]
        npc = next_addr[pc]

        if op in ("pld", "pld.w"):
            pass
        elif op == "cmp":
            a, b = [t.strip() for t in args.split(",")]
            va = regs[ridx(a)]
            vb = int(b.lstrip("#"), 0) if b.startswith("#") else regs[ridx(b)]
            res = va - vb
            flag_z = (res & 0xFFFFFFFF) == 0
            flag_c = va >= vb
            flag_n = bool(res & 0x80000000)
        elif op in ("beq", "beq.w"):
            if flag_z:
                npc = int(args, 16)
        elif op in ("bne", "bne.w"):
            if not flag_z:
                npc = int(args, 16)
        elif op in ("blo", "blo.w", "bcc", "bcc.w"):
            if not flag_c:
                npc = int(args, 16)
        elif op in ("bhs", "bhs.w", "bcs", "bcs.w"):
            if flag_c:
                npc = int(args, 16)
        elif op in ("b", "b.n", "b.w"):
            npc = int(args, 16)
        elif op == "bx":
            npc = regs[ridx(args)] & ~1 if regs[ridx(args)] != RET_PC else RET_PC
        elif op in ("push", "push.w"):
            rlist = [ridx(t) for t in args.strip("{}").split(",")]
            for r in reversed(rlist):
                regs[13] -= 4
                w32(regs[13], regs[r])
        elif op in ("pop", "pop.w"):
            rlist = [ridx(t) for t in args.strip("{}").split(",")]
            for r in rlist:
                val = r32(regs[13])
                regs[13] += 4
                if r == 15:
                    npc = RET_PC if val == RET_PC else (val & ~1)
                else:
                    regs[r] = val
        elif op in ("ldm", "ldm.w", "ldmia"):
            m = re.match(r"(\w+)(!?),\s*\{([^}]+)\}", args)
            base_r = ridx(m.group(1))
            wb = bool(m.group(2))
            addr = regs[base_r]
            for t in m.group(3).split(","):
                regs[ridx(t)] = r32(addr)
                addr += 4
            if wb:
                regs[base_r] = addr
        elif op in ("ldr", "ldr.w"):
            m = re.match(r"(\w+),\s*\[(\w+)(?:,\s*#(-?0x[0-9a-f]+|-?\d+))?\](?:,\s*#(-?0x[0-9a-f]+|-?\d+))?", args)
            rt, rn = ridx(m.group(1)), ridx(m.group(2))
            off = int(m.group(3), 0) if m.group(3) else 0
            post = int(m.group(4), 0) if m.group(4) else 0
            regs[rt] = r32(regs[rn] + off)
            if post:
                regs[rn] = u32(regs[rn] + post)
        elif op in ("str", "str.w"):
            m = re.match(r"(\w+),\s*\[(\w+)(?:,\s*#(-?0x[0-9a-f]+|-?\d+))?\](?:,\s*#(-?0x[0-9a-f]+|-?\d+))?", args)
            rt, rn = ridx(m.group(1)), ridx(m.group(2))
            off = int(m.group(3), 0) if m.group(3) else 0
            post = int(m.group(4), 0) if m.group(4) else 0
            w32(regs[rn] + off, regs[rt])
            if post:
                regs[rn] = u32(regs[rn] + post)
        elif op == "ldrd":
            m = re.match(r"(\w+),\s*(\w+),\s*\[(\w+)(?:,\s*#(-?0x[0-9a-f]+|-?\d+))?\](?:,\s*#(-?0x[0-9a-f]+|-?\d+))?", args)
            rt1, rt2, rn = ridx(m.group(1)), ridx(m.group(2)), ridx(m.group(3))
            off = int(m.group(4), 0) if m.group(4) else 0
            post = int(m.group(5), 0) if m.group(5) else 0
            a = regs[rn] + off
            regs[rt1] = r32(a)
            regs[rt2] = r32(a + 4)
            if post:
                regs[rn] = u32(regs[rn] + post)
        elif op == "strd":
            m = re.match(r"(\w+),\s*(\w+),\s*\[(\w+)(?:,\s*#(-?0x[0-9a-f]+|-?\d+))?\](?:,\s*#(-?0x[0-9a-f]+|-?\d+))?", args)
            rt1, rt2, rn = ridx(m.group(1)), ridx(m.group(2)), ridx(m.group(3))
            off = int(m.group(4), 0) if m.group(4) else 0
            post = int(m.group(5), 0) if m.group(5) else 0
            a = regs[rn] + off
            w32(a, regs[rt1])
            w32(a + 4, regs[rt2])
            if post:
                regs[rn] = u32(regs[rn] + post)
        elif op in ("mov", "mov.w"):
            d, s = [t.strip() for t in args.split(",")]
            regs[ridx(d)] = regs[ridx(s)]
        elif op in ("adds", "adds.w"):
            ps = [t.strip() for t in args.split(",")]
            rd, rn = ridx(ps[0]), ridx(ps[1])
            vb = int(ps[2].lstrip("#"), 0) if ps[2].startswith("#") else regs[ridx(ps[2])]
            res = regs[rn] + vb
            regs[rd] = u32(res)
            flag_z = regs[rd] == 0
            flag_c = res >= (1 << 32)
            flag_n = bool(regs[rd] & 0x80000000)
        elif op in ("subs", "subs.w", "sub", "sub.w"):
            ps = [t.strip() for t in args.split(",")]
            rd, rn = ridx(ps[0]), ridx(ps[1])
            vb = int(ps[2].lstrip("#"), 0) if ps[2].startswith("#") else regs[ridx(ps[2])]
            va = regs[rn]
            res = va - vb
            regs[rd] = u32(res)
            if op.startswith("subs"):
                flag_z = regs[rd] == 0
                flag_c = va >= vb
                flag_n = bool(regs[rd] & 0x80000000)
        elif op in ("orrs", "orrs.w"):
            ps = [t.strip() for t in args.split(",")]
            rd, rn, rm = ridx(ps[0]), ridx(ps[1]), ridx(ps[2])
            regs[rd] = regs[rn] | regs[rm]
            flag_z = regs[rd] == 0
            flag_n = bool(regs[rd] & 0x80000000)
        elif op in ("lsl", "lsl.w"):
            ps = [t.strip() for t in args.split(",")]
            rd, rn, sh = ridx(ps[0]), ridx(ps[1]), int(ps[2].lstrip("#"), 0)
            regs[rd] = u32(regs[rn] << sh)
        elif op == "shadd8":
            ps = [t.strip() for t in args.split(",")]
            rd, rn, rm = ridx(ps[0]), ridx(ps[1]), ridx(ps[2])
            vn, vm = regs[rn], regs[rm]
            res = 0
            for i in range(4):
                avg_b = (s8(vn >> (8 * i)) + s8(vm >> (8 * i))) >> 1
                res |= (avg_b & 0xFF) << (8 * i)
            regs[rd] = res
        elif op == "sxtb16":
            ps = [t.strip() for t in args.split(",")]
            rd, rm = ridx(ps[0]), ridx(ps[1])
            rot = 0
            if len(ps) >= 3:
                m = re.match(r"ror\s+#(0x[0-9a-f]+|\d+)", ps[2])
                rot = int(m.group(1), 0)
            v = regs[rm]
            if rot:
                v = u32((v >> rot) | (v << (32 - rot)))
            lo = s8(v) & 0xFFFF
            hi = s8(v >> 16) & 0xFFFF
            regs[rd] = (hi << 16) | lo
        elif op == "smuad":
            ps = [t.strip() for t in args.split(",")]
            rd, rn, rm = ridx(ps[0]), ridx(ps[1]), ridx(ps[2])
            vn, vm = regs[rn], regs[rm]
            regs[rd] = u32(s16(vn) * s16(vm) + s16(vn >> 16) * s16(vm >> 16))
        elif op == "smlad":
            ps = [t.strip() for t in args.split(",")]
            rd, rn, rm, ra = ridx(ps[0]), ridx(ps[1]), ridx(ps[2]), ridx(ps[3])
            vn, vm = regs[rn], regs[rm]
            regs[rd] = u32(s32(regs[ra]) + s16(vn) * s16(vm) + s16(vn >> 16) * s16(vm >> 16))
        elif op == "pkhtb":
            ps = [t.strip() for t in args.split(",")]
            rd, rn, rm = ridx(ps[0]), ridx(ps[1]), ridx(ps[2])
            sh = 0
            if len(ps) >= 4:
                m = re.match(r"asr\s+#(0x[0-9a-f]+|\d+)", ps[3])
                sh = int(m.group(1), 0)
            bot = (s32(regs[rm]) >> sh) & 0xFFFF
            top = regs[rn] & 0xFFFF0000
            regs[rd] = top | bot
        elif op == "qadd16":
            ps = [t.strip() for t in args.split(",")]
            rd, rn, rm = ridx(ps[0]), ridx(ps[1]), ridx(ps[2])
            vn, vm = regs[rn], regs[rm]
            lo = sat16(s16(vn) + s16(vm)) & 0xFFFF
            hi = sat16(s16(vn >> 16) + s16(vm >> 16)) & 0xFFFF
            regs[rd] = (hi << 16) | lo
        else:
            raise AssertionError(f"Unhandled instruction at 0x{pc:x}: {op} {args}")
        pc = npc

    assert list(regs[4:12]) == saved_callee, "Callee-saved registers corrupted"
    assert regs[13] == SP0, f"SP mismatch: 0x{regs[13]:x} != 0x{SP0:x}"
    out = [r32(OUT + i * 4) for i in range(n)]
    prev = r32(PREV)
    return out, prev


def main():
    with tempfile.TemporaryDirectory() as td:
        obj = Path(td) / "quad_fm.o"
        subprocess.run(
            ["clang", "--target=thumbv7em-none-eabi", "-mcpu=cortex-m7",
             "-mthumb", "-c", str(ROOT / "s2/demods/fm_quad/quad_fm.S"), "-o", str(obj)],
            check=True,
        )
        asm = subprocess.run(
            ["llvm-objdump", "-d", "--no-show-raw-insn", str(obj)],
            check=True, capture_output=True, text=True,
        ).stdout
        funcs, insns, next_addr = parse_disasm(asm)
        assert "quad8_iq" in funcs and "quad8_iq_avg" in funcs

    rng = random.Random(20261214)
    total_samples = 0
    for mode, fname, avg, hi2 in [
        ("4ch_iq", "quad8_iq", False, False),
        ("2ch_hi2", "quad8_iq", False, True),
        ("4ch_avg", "quad8_iq_avg", True, False),
    ]:
        for n in (0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 15, 16, 17, 64, 128):
            for trial in range(3):
                step = 16 if avg else 8
                if trial == 0:
                    # Extreme values (+127 / -128) & saturating bias
                    rec = bytes(rng.choice([0, 1, 127, 128, 255]) for _ in range(max(1, n) * step))
                    w = [0, 0, 2048, -2048] if hi2 else [2048, -2048, 2048, -2048]
                    wq = [0, 0, -2048, 2048] if hi2 else [-2048, 2048, -2048, 2048]
                    bias = ((30000 & 0xFFFF) << 16) | ((-30000) & 0xFFFF)
                else:
                    rec = bytes(rng.randrange(256) for _ in range(max(1, n) * step))
                    w = [0, 0, rng.randint(-2048, 2048), rng.randint(-2048, 2048)] if hi2 else [rng.randint(-2048, 2048) for _ in range(4)]
                    wq = [0, 0, rng.randint(-2048, 2048), rng.randint(-2048, 2048)] if hi2 else [rng.randint(-2048, 2048) for _ in range(4)]
                    bias = ((rng.randint(-500, 500) & 0xFFFF) << 16) | (rng.randint(-500, 500) & 0xFFFF)
                lanes = [
                    (w[0] & 0xFFFF) | ((w[1] & 0xFFFF) << 16),
                    (wq[0] & 0xFFFF) | ((wq[1] & 0xFFFF) << 16),
                    (w[2] & 0xFFFF) | ((w[3] & 0xFFFF) << 16),
                    (wq[2] & 0xFFFF) | ((wq[3] & 0xFFFF) << 16),
                    bias,
                ]
                got, prev = run_thumb(funcs, insns, next_addr, fname, rec, n, lanes)
                ref = scalar_ref(rec, n, lanes, avg)
                assert got == ref, f"Mismatch in {mode} n={n} trial={trial}"
                if n > 0:
                    assert prev == ref[-1], f"previous mismatch in {mode} n={n}"
                else:
                    assert prev == 0xDEADBEEF
                total_samples += n
    print(f"PASS bit-exact Thumb-2 Cortex-M7 verification: {total_samples} samples across 4ch_iq, 2ch_hi2, and 4ch_avg")


if __name__ == "__main__":
    main()
