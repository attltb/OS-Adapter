#ifndef GUEST_MSR_H
#define GUEST_MSR_H

/*
 * Guest MSR initialization.
 *
 * Called during POST to set up MTRR and feature control MSRs
 * as a real BIOS would (SeaBIOS: mtrr_setup, msr_feature_control_setup).
 */

/* Initialize fixed/variable MTRRs for guest memory layout */
void msr_mtrr_setup(void);

/* Lock IA32_FEATURE_CONTROL MSR */
void msr_feature_control_setup(void);

#endif /* GUEST_MSR_H */
