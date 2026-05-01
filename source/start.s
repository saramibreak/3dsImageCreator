/* SPDX-License-Identifier: Apache-2.0 */
.arm
.section .text.start
.global _start
.extern main
.extern __bss_start
.extern __bss_end

_start:
    ldr sp, =0x08004000

    ldr r0, =__bss_start
    ldr r1, =__bss_end
    mov r2, #0

bss_clear_loop:
    cmp r0, r1
    bhs bss_clear_done
    str r2, [r0], #4
    b bss_clear_loop

bss_clear_done:
    bl main

inf_loop:
    b inf_loop
