#ifndef VGA_SPEC_H
#define VGA_SPEC_H

/*
 * VGA/CGA/MDA register specification.
 *
 * Pure constants only — no functions, no framework dependencies.
 */

/* --- MDA registers --- */
#define VGAREG_MDA_CRTC_ADDRESS     0x03B4
#define VGAREG_MDA_CRTC_DATA        0x03B5
#define VGAREG_MDA_MODECTL          0x03B8
#define VGAREG_MDA_WRITE_FEATURE_CTL 0x03BA

/* --- Attribute controller --- */
#define VGAREG_ACTL_ADDRESS         0x03C0
#define VGAREG_ACTL_WRITE_DATA      0x03C0
#define VGAREG_ACTL_READ_DATA       0x03C1

/* --- Misc / sequencer / DAC --- */
#define VGAREG_INPUT_STATUS         0x03C2  /* Input status register 0 */
#define VGAREG_WRITE_MISC_OUTPUT    0x03C2  /* Misc output register (write) */
#define VGAREG_VIDEO_ENABLE         0x03C3
#define VGAREG_SEQU_ADDRESS         0x03C4
#define VGAREG_SEQU_DATA            0x03C5
#define VGAREG_PEL_MASK             0x03C6
#define VGAREG_DAC_STATE            0x03C7
#define VGAREG_DAC_READ_ADDRESS     0x03C7
#define VGAREG_DAC_WRITE_ADDRESS    0x03C8
#define VGAREG_DAC_DATA             0x03C9
#define VGAREG_READ_FEATURE_CTL     0x03CA
#define VGAREG_READ_MISC_OUTPUT     0x03CC

/* --- Graphics controller --- */
#define VGAREG_GRDC_ADDRESS         0x03CE
#define VGAREG_GRDC_DATA            0x03CF

/* --- CRT controller (VGA) --- */
#define VGAREG_VGA_CRTC_ADDRESS     0x03D4
#define VGAREG_VGA_CRTC_DATA        0x03D5

/* --- CGA registers --- */
#define VGAREG_CGA_MODECTL          0x03D8
#define VGAREG_CGA_PALETTE          0x03D9

/* --- Attribute controller reset / feature control --- */
#define VGAREG_ACTL_RESET           0x03DA
#define VGAREG_VGA_WRITE_FEATURE_CTL 0x03DA

#endif /* VGA_SPEC_H */
