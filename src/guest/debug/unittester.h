/*
 * unittester.h — 86Box Unit Tester device (guest-visible verification port).
 *
 * Implements the "86Box Unit Tester device specification v1.0.0" by
 * GreaseMonkey + 86Box contributors, released into the Public Domain under
 * CC0 1.0.  Reference text: tools/86box/src/doc/specifications/
 * 86box-unit-tester.md; reference implementation: src/device/unittester.c
 * in the same tree.
 *
 * WHY WE SPEAK SOMEONE ELSE'S PROTOCOL: the device lets a guest program ask
 * the *emulator* what it is putting on screen — dimensions, raw pixels, or a
 * CRC-32 of any rectangle.  Because 86Box already implements it, one test
 * binary runs unmodified on our VMM and on the 86Box oracle, and the two
 * answers are directly comparable numbers instead of two PNGs someone has to
 * eyeball.  That is the difference between a regression test and a ritual.
 * It matters most for the work where we have no oracle of our own: an S3
 * VBIOS we write ourselves has to be checked against the real ROM's output.
 *
 * Gated off by default (setup_cfg [debug] unittester=on).  A shipping build
 * must not carry a guest-reachable "exit the emulator" command.
 */

#ifndef GUEST_DEBUG_UNITTESTER_H
#define GUEST_DEBUG_UNITTESTER_H

/* Registers the port-0x80 activation trigger when enabled by config.
 * Safe to call unconditionally; a no-op when the knob is off. */
void unittester_init(void);

#endif /* GUEST_DEBUG_UNITTESTER_H */
