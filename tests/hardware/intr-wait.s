@ Count guest HBlank IRQs between line zero and the return of VBlankIntrWait.
@ Publish the completed count and flag word in EWRAM without a cartridge save.
.syntax unified
.cpu arm7tdmi
.arm
.global _start
_start:
    b boot
    .org 0xb2
    .byte 0x96
    .org 0xc0
boot:
    mov r4, #0x04000000
    ldr r5, =0x03007ff8
    ldr r0, =irq_handler
    str r0, [r5, #4]
    mov r0, #0
    strh r0, [r5]
    mov r6, #0x02000000
    str r0, [r6]
    str r0, [r6, #4]
    str r0, [r6, #8]
past_zero:
    ldrh r1, [r4, #6]
    cmp r1, #0
    beq past_zero
line_zero:
    ldrh r1, [r4, #6]
    cmp r1, #0
    bne line_zero
    mov r0, #24
    strh r0, [r4, #4]
    add r7, r4, #0x200
    mov r0, #3
    strh r0, [r7, #2]
    strh r0, [r7]
    mov r0, #1
    strh r0, [r7, #8]
    swi 0x050000
    ldr r1, [r6]
    str r1, [r6, #4]
    ldrh r1, [r5]
    str r1, [r6, #8]
    mov r0, #1
    str r0, [r6, #12]
stop:
    b stop
irq_handler:
    ldr r0, =0x04000202
    ldrh r1, [r0]
    strh r1, [r0]
    tst r1, #2
    mov r0, #0x02000000
    ldrne r2, [r0]
    addne r2, r2, #1
    strne r2, [r0]
    ldr r0, =0x03007ff8
    ldrh r2, [r0]
    orr r2, r2, r1
    strh r2, [r0]
    bx lr
