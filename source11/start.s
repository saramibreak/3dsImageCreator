/* SPDX-License-Identifier: Apache-2.0 */
.arm
.section .text.start
.global _start
.extern main
.extern __bss_start
.extern __bss_end
.extern __stack_top__

_start:
    ldr sp, =__stack_top__

    ldr r0, =__bss_start
    ldr r1, =__bss_end
    mov r2, #0

1:
    cmp r0, r1
    bhs 2f
    str r2, [r0], #4
    b 1b

2:
    bl main

3:
    b 3b
