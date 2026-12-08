/*
 * system/bt's build settings for the PlayStation Vita (BOARD_BLUETOOTH_BDROID_BUILDCFG_INCLUDE_DIR)
 */
#ifndef _BDROID_BUILDCFG_H
#define _BDROID_BUILDCFG_H

/*
 * SCO audio over HCI, as Sony's driver has it (0xFC1D after its init); the audio HAL takes it from
 * the stack's socket.
 * CVSD only: mSBC would need SBC coding on the host.
 */
#define BTM_SCO_HCI_INCLUDED TRUE
#define BTM_WBS_INCLUDED FALSE
/* Marvell's "route SCO to host" (OCF 0x1D, 0x00), sent before each SCO connection: btmrvl sends
 * it once, before the stack's HCI Reset, and Sony's driver after its own initialisation */
#define BTM_SCO_HCI_VSC_OPCODE 0x001D
#define BTM_SCO_HCI_VSC_PARAM 0x00

#endif
