.syntax unified
.thumb
.cpu cortex-m7

#include "quad_phase.inc"

.text
.p2align 3
.global quad_iq16_phase
.type quad_iq16_phase, %function
.thumb_func
quad_iq16_phase:
    cmp r2, #0
    beq .Lempty
    push.w {r4, r5, r8-r11, lr}
    ldr r12, [r3]
    ldr lr, =quad_angle
    subs r2, r2, #2
    blo .Lodd
.Lpair:
    pld [r0, #64]
    ldrd r4, r5, [r0], #8
    phase r4, r12
    phase r5, r4
    mov r12, r5
    subs r2, r2, #2
    bhs .Lpair
.Lodd:
    adds r2, r2, #2
    cbz r2, .Ldone
    ldr.w r4, [r0], #4
    phase r4, r12
    mov r12, r4
.Ldone:
    str r12, [r3]
    pop.w {r4, r5, r8-r11, pc}
.Lempty:
    bx lr
.size quad_iq16_phase, .-quad_iq16_phase
.section .note.GNU-stack,"",%progbits
