/* tools/tests/device/v3vpm.S — V3VDUMP's protected-mode call harness (DESIGN-P4-CLASS V8.5).
 *
 * Calls one routine of a VBE 4F0Ah protected-mode table the way a VBE 2.0 client does:
 * from 32-bit protected mode, with a near CALL inside the code segment the table was
 * copied into.  The .COM (tiny model · CS = DS = SS) calls this blob near, with DS:SI
 * at a parameter block:
 *
 *   +00  GDTR (limit · linear base)          — null · 08 code16 · 10 data16 · 18 code32
 *   +06  word  offset of the 32-bit stub in the code32 segment (call routine · o16 retf)
 *   +08  word  18h (the code32 selector)
 *   +0A  dword EBX · +0E ECX · +12 EDX · +16 EDI  — the routine's inputs
 *   +1A  word  real-mode segment (CS = DS = SS) · +1C word SP save
 *
 * Interrupts stay off from the switch in to the switch back.  The 08/10 descriptors
 * have the .COM's own base, so DS:SI and SS:SP mean the same thing in both modes and
 * ES:EDI (10h:EDI) is a near address of the .COM.
 *
 * Built by the Makefile into build/tests/v3vpm.inc (bytes) — position independent.
 */
        .code16
        .text
        .globl _start
_start:
        pushal
        push %ds
        push %es
        push %fs
        push %gs
        mov %sp, 0x1c(%si)
        cli
        lgdtl (%si)
        call 1f
1:      pop %bp                         /* BP = runtime address of 1: */
        mov %cr0, %eax
        or $1, %al
        mov %eax, %cr0
        push $0x08
        lea (2f - 1b)(%bp), %ax
        push %ax
        lret
2:      mov $0x10, %ax
        mov %ax, %ds
        mov %ax, %es
        mov %ax, %ss
        mov 0x0a(%si), %ebx
        mov 0x0e(%si), %ecx
        mov 0x12(%si), %edx
        mov 0x16(%si), %edi
        push %si
        push %bp
        lcall *0x06(%si)
        pop %bp
        pop %si
        mov %cr0, %eax
        and $0xfe, %al
        mov %eax, %cr0
        pushw 0x1a(%si)
        lea (3f - 1b)(%bp), %ax
        push %ax
        lret
3:      mov 0x1a(%si), %ax
        mov %ax, %ds
        mov %ax, %es
        mov %ax, %ss
        mov 0x1c(%si), %sp
        pop %gs
        pop %fs
        pop %es
        pop %ds
        popal
        sti
        ret
