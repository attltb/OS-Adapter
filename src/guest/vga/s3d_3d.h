/*
 * src/guest/vga/s3d_3d.h — ViRGE/DX S3d 3D engine (3D line + 3D triangle).
 *
 * `regs` is the guest-written 3D register file, dword-indexed from MMIO
 * 0xB000: regs[(off - 0xB000) >> 2] for off in 0xB000-0xBFFF (the 0x400-dword
 * array vbe.c already keeps as s3_3d_regs).  `vram`/`vram_mask` are the guest
 * video memory (mask = size - 1, size a power of two).  Every register is
 * decoded at execute time; the call is synchronous (the whole primitive is
 * drawn before it returns) and a pure function of regs + vram — no state
 * survives between calls, so nothing here needs snapshotting.
 *
 * Two entry points, one per register column of DB019-B Table 19-1 (11776-11822):
 *   s3d_3d_execute       — the 3D TRIANGLE column (B4D4-B4FC, CMD_SET at B500,
 *                          parameters B504-B57C).  Draws only when CMD_SET
 *                          bits 30-27 name a triangle (0000/0001/0010/0101/0110);
 *                          any other command value is a no-op here.
 *   s3d_3d_execute_line  — the 3D LINE column (B0D4-B0F4, CMD_SET at B100,
 *                          parameters B144-B17C).  Draws only when CMD_SET
 *                          bits 30-27 = 1000 (3D Line); otherwise a no-op.
 *
 * TRIGGER RULE (DB019-B CMD_SET bit 0 «AE», 13230-13243):
 *   AE = 0 : «Execute command when this register is written to» — a write to
 *            CMD_SET itself (B500 → s3d_3d_execute, B100 → s3d_3d_execute_line).
 *            Writing CMD_SET with AE = 0 and command 1111 (NOP) is the
 *            documented way to turn autoexecute off; both entry points treat
 *            NOP as a no-op, so calling them on that write is harmless.
 *   AE = 1 : «Execute command when the highest address register in a drawing
 *            type set is written to … a 3D line is executed when the 3YCNT
 *            (MMB17C) register is written to … a 3D Triangle command is based
 *            on writing to the TY01_Y12 (MMB57C) register» —
 *            B57C write → s3d_3d_execute, B17C write → s3d_3d_execute_line.
 *   Store the written value into regs[] BEFORE calling.  s3d_3d_should_fire()
 *   encodes exactly this rule.
 *
 * SHARED REGISTERS — wiring note.  DB019-B 11760-11765: «All registers with the
 * same mnemonic for different commands are the same register with multiple
 * addresses … the two 3D commands share the Z-BASE register.  The DEST_BASE
 * register is shared by all commands at xx = D8.»  So B0D4/B4D4 (Z_BASE),
 * B0D8/B4D8 (DEST_BASE), B0DC/B4DC (CLIP_L_R), B0E0/B4E0 (CLIP_T_B),
 * B0E4/B4E4 (DEST_SRC_STR), B0E8/B4E8 (Z_STRIDE), B0F4/B4F4 (FOG_CLR) and
 * B100/B500 (CMD_SET) are one register each; read literally the rule also ties
 * DEST_BASE / CLIP / DEST_SRC_STR / CMD_SET to their 2D addresses (A4xx-ADxx).
 * This file reads the triangle column for triangles and the line column for
 * lines, so it is correct whether or not the caller mirrors a write into every
 * alias — but a guest that programs a shared register through one column and
 * draws through the other only works if the caller mirrors (86Box aliases the
 * B0xx/B4xx pairs onto one store and keeps the 2D ones separate).
 */
#ifndef GUEST_VGA_S3D_3D_H
#define GUEST_VGA_S3D_3D_H

#include <efi.h>   /* UINT8 / UINT32 / BOOLEAN (the scalar shim vm.h also uses) */

void s3d_3d_execute(const UINT32 *regs, UINT8 *vram, UINT32 vram_mask);
void s3d_3d_execute_line(const UINT32 *regs, UINT8 *vram, UINT32 vram_mask);

/* Trigger helper: `off` = dword-aligned MMIO offset just written (0xB000-0xBFFF),
 * `val` = the value written, `cmd_set` = the CMD_SET of that column after the
 * write (regs[0x500>>2] for B4xx/B5xx, regs[0x100>>2] for B0xx/B1xx).
 * Returns 1 = call s3d_3d_execute, 2 = call s3d_3d_execute_line, 0 = nothing. */
int s3d_3d_should_fire(UINT32 off, UINT32 val, UINT32 cmd_set);

#endif
