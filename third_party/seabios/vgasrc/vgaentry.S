// Rom layout and bios assembler to C interface.
//
// Copyright (C) 2009-2013  Kevin O'Connor <kevin@koconnor.net>
//
// This file may be distributed under the terms of the GNU LGPLv3 license.


#include "asm-offsets.h" // BREGS_*
#include "config.h" // CONFIG_*
#include "entryfuncs.S" // ENTRY_*


/****************************************************************
 * Rom Header
 ****************************************************************/

        .section .rom.header
        .code16
        .global _rom_header, _rom_header_size, _rom_header_checksum
_rom_header:
        .word 0xaa55
_rom_header_size:
        .byte 0
_rom_header_entry:
        jmp _optionrom_entry
_rom_header_checksum:
        .byte 0
_rom_header_other:
        .space 17
_rom_header_pcidata:
#if CONFIG_VGA_PCI == 1
        .word rom_pci_data
#else
        .word 0
#endif
_rom_header_pnpdata:
        .word 0
_rom_header_other2:
        .word 0
_rom_header_signature:
        .asciz "IBM"

#if CONFIG_VGA_ATI
#include "ati-tables.S"
#endif

/****************************************************************
 * Entry points
 ****************************************************************/

        // This macro implements a call while avoiding instructions
        // that old versions of x86emu have problems with.
        .macro VGA_CALLL cfunc
#if CONFIG_VGA_FIXUP_ASM
        pushw %ax
        callw \cfunc
#else
        calll \cfunc
#endif
        .endm

        // This macro is the same as ENTRY_ARG except VGA_CALLL is used.
        .macro ENTRY_ARG_VGA cfunc
        cli
        cld
        PUSHBREGS
        movw %ss, %ax           // Move %ss to %ds
        movw %ax, %ds
        movl %esp, %ebx         // Backup %esp, then zero high bits
        movzwl %sp, %esp
        movl %esp, %eax         // First arg is pointer to struct bregs
        VGA_CALLL \cfunc
        movl %ebx, %esp         // Restore %esp (including high bits)
        POPBREGS
        .endm

        DECLFUNC entry_104f05
entry_104f05:
        ENTRY_ARG_VGA vbe_104f05
        lretw

        DECLFUNC _optionrom_entry
_optionrom_entry:
        ENTRY_ARG_VGA vga_post
        lretw

        DECLFUNC entry_10
entry_10:
        ENTRY_ARG_VGA handle_10
        iretw

#define VGA_CUSTOM_BDA_FLAGS 0xb9
#define BF_EXTRA_STACK 0x40

        // Entry point using extra stack
        DECLFUNC entry_10_extrastack
entry_10_extrastack:
        cli
        cld
        pushw %ds
        pushl %eax

        movw $SEG_BDA, %ax      // Check if extra stack is enabled
        movw %ax, %ds
        testb $BF_EXTRA_STACK, VGA_CUSTOM_BDA_FLAGS
        jz 1f

        movw %cs:ExtraStackSeg, %ds // Set %ds:%eax to space on ExtraStack
        movl $(CONFIG_VGA_EXTRA_STACK_SIZE-PUSHBREGS_size-16), %eax
        SAVEBREGS_POP_DSEAX     // Save registers on extra stack
        movl %esp, PUSHBREGS_size+8(%eax)
        movw %ss, PUSHBREGS_size+12(%eax)
        popl BREGS_code(%eax)
        popw BREGS_flags(%eax)

        movw %ds, %dx           // Setup %ss/%esp and call function
        movw %dx, %ss
        movl %eax, %esp
        VGA_CALLL handle_10

        movl %esp, %eax         // Restore registers and return
        movw PUSHBREGS_size+12(%eax), %ss
        movl PUSHBREGS_size+8(%eax), %esp
        popl %edx
        popw %dx
        pushw BREGS_flags(%eax)
        pushl BREGS_code(%eax)
        RESTOREBREGS_DSEAX
        iretw

1:      // Use regular entry point if the extra stack is disabled
        popl %eax
        popw %ds
        jmp entry_10

        // Timer irq handling
        DECLFUNC entry_timer_hook
entry_timer_hook:
        ENTRY handle_timer_hook
        ljmpw *%cs:Timer_Hook_Resume

        // Timer irq handling on extra stack
        DECLFUNC entry_timer_hook_extrastack
entry_timer_hook_extrastack:
        cli
        cld
        pushw %ds               // Set %ds:%eax to space on ExtraStack
        pushl %eax
        movw %cs:ExtraStackSeg, %ds
        movl $(CONFIG_VGA_EXTRA_STACK_SIZE-PUSHBREGS_size-8), %eax
        SAVEBREGS_POP_DSEAX
        movl %esp, PUSHBREGS_size(%eax)
        movw %ss, PUSHBREGS_size+4(%eax)

        movw %ds, %dx           // Setup %ss/%esp and call function
        movw %dx, %ss
        movl %eax, %esp
        calll handle_timer_hook

        movl %esp, %eax         // Restore registers and return
        movw PUSHBREGS_size+4(%eax), %ss
        movl PUSHBREGS_size(%eax), %esp
        RESTOREBREGS_DSEAX
        ljmpw *%cs:Timer_Hook_Resume


/****************************************************************
 * Voodoo3: VBE 2.0 protected-mode interface (4F0Ah · DESIGN-P4-CLASS V8.3)
 ****************************************************************/

#if CONFIG_VGA_BANSHEE
// The table 4F0Ah hands out: three offsets to 32-bit code, then the offset of
// the port list.  The caller may copy it anywhere and calls it with a 32-bit
// near call, so the code is position independent and finds the card's I/O BAR
// the way the 2k11sd ROM's does — CR1C holds its high byte (banshee_post).
// What the code does and in which order follows that ROM (C000:7F01): the
// window is vgaInit1's write and read bank (32 KB units), the display start
// CX:DX in 4-byte units into desktopStartAddr, the palette ES:EDI's B·G·R·x
// entries through 3C8/3C9; BL b7 waits on 3DA as the ROM does.  The port list
// is the ROM's (the I/O BAR, which moves, is not on it); no memory list.
        .section .text.bns_pm
        .global bns_pm_table, bns_pm_table_end
bns_pm_table:
        .word bns_pm_setwindow - bns_pm_table
        .word bns_pm_displaystart - bns_pm_table
        .word bns_pm_palette - bns_pm_table
        .word bns_pm_ports - bns_pm_table
        .code32
bns_pm_setwindow:                       // DL = window position (64 KB units) — the ROM reads DL only
        pushal
        movzbl %dl, %ebx
        shll $1, %ebx
        call bns_pm_iobase
        addl $0x2c, %edx                // vgaInit1
        inl %dx, %eax
        andl $0xfff00000, %eax
        orl %ebx, %eax
        shll $10, %ebx
        orl %ebx, %eax
        outl %eax, %dx
        popal
        ret
bns_pm_displaystart:                    // BL b7 = vertical retrace · CX:DX = start / 4
        pushal
        testb $0x80, %bl
        jz 2f
        pushl %edx
        movw $0x3da, %dx
1:      inb %dx, %al
        testb $0x08, %al
        jz 1b
1:      inb %dx, %al
        testb $0x08, %al
        jnz 1b
        popl %edx
2:      movl %edx, %eax
        shll $16, %eax
        movw %cx, %ax
        shll $2, %eax
        call bns_pm_iobase
        addl $0xe4, %edx                // vidDesktopStartAddr
        outl %eax, %dx
        popal
        ret
bns_pm_palette:                         // BL b7 · CX entries from DX · ES:EDI
        pushal
        pushl %ds
        testb $0x80, %bl
        jz 2f
        pushl %edx
        movw $0x3da, %dx
1:      inb %dx, %al
        testb $0x08, %al
        jnz 1b
        popl %edx
2:      cld
        pushl %es
        popl %ds
        movl %edi, %esi
        movzwl %cx, %ecx
        jecxz 2f                        // the ROM loops 2^32 times on CX = 0 and faults (V8.5)
        movb %dl, %al
        movw $0x3c8, %dx
        outb %al, %dx
        incl %edx
1:      lodsl
        rorl $16, %eax
        outb %al, %dx                   // R
        roll $8, %eax
        outb %al, %dx                   // G
        roll $8, %eax
        outb %al, %dx                   // B
        loop 1b
2:      popl %ds
        popal
        ret
bns_pm_iobase:                          // → EDX = I/O BAR base (CR1C << 8)
        pushl %eax
        movw $0x3d4, %dx
        movb $0x1c, %al
        outb %al, %dx
        incl %edx
        inb %dx, %al
        movzbl %al, %edx
        shll $8, %edx
        popl %eax
        ret
        .code16
bns_pm_ports:
        .word 0x3c8, 0x3c9, 0x3d4, 0x3d5, 0x3da, 0xffff
        .word 0xffff
bns_pm_table_end:
#endif
