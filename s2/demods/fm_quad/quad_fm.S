.syntax unified
.thumb
.cpu cortex-m7

// QuadFusion's combining kernel, run on the Sparrow2 CP (rk_cp_fusion.c via quad8_iq_ring).
// IQ8X4 (Phase D): one 8-byte record per sample, chain a = I byte 2a, Q byte 2a + 1.
// SXTB16 splits each word into int16 lane pairs, so the packed MAC stays two-lane:
//   r10 = I0|I1, r8 = Q0|Q1, r11 = I2|I3, r9 = Q2|Q3
// against lanes r4 = wI0|wI1, r5 = wQ0|wQ1, r6 = wI2|wI3, r7 = wQ2|wQ3 (quad8_lanes).
//   Re = sum I*wI - sum Q*wQ, Im = sum I*wQ + sum Q*wI  (x * w)
// |x| <= 128 and sum |w| <= 8192 bound both parts by 2^20; >> 6 gives the int16 IQ16 scale.
// Bias lanes[4] is kept in lr (zero per-sample stack loads) and the 4-chain loop is unrolled
// 4x (one cache-line PLD per 4 samples and paired 64-bit STRD output stores).
.macro sample8_core dst, avg=0
    .if \avg
    // 20 MHz / 2x-rate: byte-wise mean of the two 8-byte records of a 16-byte step
    ldrd r10, r11, [r0, #8]
    ldrd r8, r9, [r0], #16
    shadd8 r8, r8, r10
    shadd8 r9, r9, r11
    .else
    ldrd r8, r9, [r0], #8
    .endif
    sxtb16 r10, r8
    sxtb16 r11, r9
    smuad \dst, r10, r4
    sxtb16 r8, r8, ror #8
    smuad r10, r10, r5
    sxtb16 r9, r9, ror #8
    smlad \dst, r11, r6, \dst
    smlad r10, r11, r7, r10
    smuad r11, r8, r5
    smlad r10, r8, r4, r10
    smlad r11, r9, r7, r11
    smlad r10, r9, r6, r10
    sub.w \dst, \dst, r11
    lsl.w r10, r10, #10
    pkhtb \dst, r10, \dst, asr #6
    qadd16 \dst, \dst, lr
.endm

.text
// quad8_iq(rec r0, out r1, n r2, lanes r3, previous [sp]); n > 0 any count. Writes n combined
// samples (Im << 16 | Re, int16), 4 bytes each.
.macro kernel_iq name, avg
.p2align 3
.global \name
.type \name, %function
.thumb_func
\name:
    cmp r2, #0
    beq .Lempty\@
    push.w {r4-r11, lr}
    ldr lr, [r3, #16]
    ldm r3, {r4-r7}
    .if \avg == 0
    orrs r9, r4, r5
    beq .Lhi2_start\@
    .endif
    cmp r2, #4
    blo .Ltail_chk\@
.Lloop4\@:
    pld [r0, #(96 + 96 * \avg)]
    .if \avg
    pld [r0, #224]
    .endif
    sample8_core r3, \avg
    sample8_core r12, \avg
    strd r3, r12, [r1], #8
    sample8_core r3, \avg
    sample8_core r12, \avg
    subs r2, r2, #4
    strd r3, r12, [r1], #8
    cmp r2, #4
    bhs .Lloop4\@
    mov r3, r12
.Ltail_chk\@:
    cmp r2, #0
    beq .Ldone\@
.Ltail\@:
    sample8_core r3, \avg
    subs r2, r2, #1
    str.w r3, [r1], #4
    bne .Ltail\@
.Ldone\@:
    ldr r12, [sp, #36]
    str r3, [r12]
    pop.w {r4-r11, pc}
    .if \avg == 0
.Lhi2_start\@:
    // Chains 0/1 have zero weights (N3 2-chain): skip low half and keep bias in r4.
    mov r4, lr
    adds r0, r0, #4
.Lhi2\@:
    pld [r0, #96]
    ldr.w r9, [r0], #8
    sxtb16 r11, r9
    sxtb16 r9, r9, ror #8
    smuad r3, r11, r6
    smuad r10, r11, r7
    smuad r11, r9, r7
    smlad r10, r9, r6, r10
    subs r2, r2, #1
    sub.w r3, r3, r11
    lsl.w r10, r10, #10
    pkhtb r3, r10, r3, asr #6
    qadd16 r3, r3, r4
    str.w r3, [r1], #4
    bne .Lhi2\@
    b .Ldone\@
    .endif
.Lempty\@:
    bx lr
.size \name, .-\name
.endm
kernel_iq quad8_iq, 0
kernel_iq quad8_iq_avg, 1
.section .note.GNU-stack,"",%progbits
