/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * gta4l read-only handoff audit.
 *
 * This is the first acceptance rung from docs/buttons-audit.md and
 * docs/brightness-audit.md:
 *
 *   - buttons: read the PM6125 PON and GPIO 5 real-time status bytes and
 *     count press/release transitions while the owner presses the keys;
 *   - brightness: snapshot the live DSI 0, DSI PHY, MDSS and display-clock
 *     registers before XNU changes any display state.
 *
 * The probe is inert unless gta4l-handoff-audit=1. It never writes a PMIC
 * register, a DSI register, a panel register or a clock register. The SPMI
 * observer transport is the one exception to "no MMIO writes": a read is
 * issued by writing the command word into the arbiter observer window, as
 * documented in docs/pm6125-register-map.md. That write is allowlisted by
 * address in the source and in scripts/test-gta4l-handoff-audit.py.
 */
#ifndef GTA4L_HANDOFF_AUDIT_H
#define GTA4L_HANDOFF_AUDIT_H

#define GTA4L_HANDOFF_AUDIT_ARG "gta4l-handoff-audit"
#define GTA4L_DSI_DUMP_ARG "gta4l-dsi-dump"
#define GTA4L_DSI_BRIGHTNESS_ARG "gta4l-dsi-brightness"
#define GTA4L_BACKLIGHT_ARG "gta4l-backlight"
#define GTA4L_BUTTONS_HID_ARG "gta4l-buttons-hid"
#define GTA4L_BUTTONS_LOG_ARG "gta4l-buttons-log"
#define GTA4L_PANEL_POWER_ARG "gta4l-panel-power"

/* SPMI PMIC arbiter and observer windows (SM6115). */
#define GTA4L_SPMI_CORE_BASE 0x01c40000u
#define GTA4L_SPMI_CORE_SIZE 0x3000u
#define GTA4L_SPMI_OBS_BASE 0x03e00000u
#define GTA4L_SPMI_OBS_SIZE 0x100000u

/* MDSS, DSI 0, DSI PHY and display clock controller. */
#define GTA4L_MDSS_BASE 0x05e00000u
#define GTA4L_MDSS_SIZE 0x1000u
#define GTA4L_DSI0_BASE 0x05e94000u
#define GTA4L_DSI0_SIZE 0x400u
#define GTA4L_DSI1_BASE 0x05e96000u
#define GTA4L_DSI1_SIZE 0x400u
#define GTA4L_DSI_PHY_BASE 0x05e94400u
#define GTA4L_DSI_PHY_SIZE 0x400u
#define GTA4L_DISP_CC_BASE 0x05f00000u
#define GTA4L_DISP_CC_SIZE 0x1000u

/* Arbiter registers. */
#define GTA4L_SPMI_VERSION 0x0000u
#define GTA4L_SPMI_FEATURES 0x0004u
#define GTA4L_SPMI_APID_MAP_V5 0x0900u
#define GTA4L_SPMI_APID_MAP_V7 0x2000u
#define GTA4L_SPMI_APID_MAP_STRIDE 0x0004u
#define GTA4L_SPMI_APID_MAX 512u
#define GTA4L_SPMI_APID_INVALID 0xffffu

/* Observer channel registers. */
#define GTA4L_SPMI_OBS_CMD 0x00u
#define GTA4L_SPMI_OBS_STATUS 0x08u
#define GTA4L_SPMI_OBS_RDATA0 0x18u
#define GTA4L_SPMI_STATUS_DONE (1u << 0)
#define GTA4L_SPMI_STATUS_FAIL (1u << 1)
#define GTA4L_SPMI_STATUS_DENIED (1u << 2)
#define GTA4L_SPMI_STATUS_DROPPED (1u << 3)
#define GTA4L_SPMI_CMD_READ 15u
#define GTA4L_SPMI_POLL_LIMIT 10000u

/* PM6125 status bytes (peripheral<<8 | register). */
#define GTA4L_PM6125_PON_STATUS 0x0810u
#define GTA4L_PM6125_GPIO5_STATUS 0xc410u

/* Snapshot width: the first eight words of each block. */
#define GTA4L_HANDOFF_WORDS 8u

/* How long the diagnostic button poll runs: 50 ms x 400 = 20 s. */
#define GTA4L_HANDOFF_POLL_SAMPLES 400u
#define GTA4L_HANDOFF_POLL_US 50000u

/* DSI6G command path (raw offsets, +4 6G shift already applied). */
#define GTA4L_DSI_CTRL 0x004u
#define GTA4L_DSI_STATUS0 0x008u
#define GTA4L_DSI_CMD_DMA_CTRL 0x03cu
#define GTA4L_DSI_CMD_CFG0 0x040u
#define GTA4L_DSI_CMD_CFG1 0x044u
#define GTA4L_DSI_DMA_BASE 0x048u
#define GTA4L_DSI_DMA_LEN 0x04cu
#define GTA4L_DSI_TRIG_CTRL 0x084u
#define GTA4L_DSI_TRIG_DMA 0x090u
#define GTA4L_DSI_ERR_INT_MASK0 0x10cu
#define GTA4L_DSI_INTR_CTRL 0x110u
#define GTA4L_DSI_CLK_CTRL 0x11cu
#define GTA4L_DSI_PACKET_PHYS 0x5cf00000u
#define GTA4L_DSI_PACKET_SIZE 0x1000u
#define GTA4L_DSI_CMD_DONE 0x00000001u
#define GTA4L_DSI_CMD_MASK_DONE 0x00000002u
#define GTA4L_DSI_BRIGHT_BOOT 0x07ffu
#define GTA4L_DSI_BRIGHT_TEST 0x03ffu

/* Debounced HID poll: 20 ms sample, two equal samples to accept a change.
 * 50 Hz is enough for the power/volume chords and halves the idle SPMI
 * wakeups; the report-2 path is edge-driven. */
#define GTA4L_BUTTONS_POLL_MS 20u
#define GTA4L_BUTTONS_POWER (1u << 0)
#define GTA4L_BUTTONS_VOLDOWN (1u << 1)
#define GTA4L_BUTTONS_VOLUP (1u << 2)
#define GTA4L_BUTTONS_ERROR 0x80000000u
/* NativeHidInput report 2: bit 1 Power, bit 2 Volume Increment,
 * bit 3 Volume Decrement; bit 0 Menu is masked by buttonsAction. */
#define GTA4L_BUTTONS_HID_POWER (1u << 1)
#define GTA4L_BUTTONS_HID_VOLUP (1u << 2)
#define GTA4L_BUTTONS_HID_VOLDOWN (1u << 3)

typedef void (*gta4l_buttons_callback)(uint32_t hid_mask);

/* [0] thread started, [1] read errors, [2] last HID mask, [3] reports. */
extern volatile uint32_t gta4l_buttons_state[4];

int gta4l_buttons_start(gta4l_buttons_callback callback);
int gta4l_buttons_logging(void);

/* Proven DCS 0x51 backend used by the test and the backlight service. */
#define GTA4L_DSI_PANEL_OFF 0x28u
#define GTA4L_DSI_SLEEP_IN 0x10u
#define GTA4L_DSI_SLEEP_OUT 0x11u
#define GTA4L_DSI_DISPLAY_ON 0x29u
#define GTA4L_DSI_OFF_WAIT_MS 20u
#define GTA4L_DSI_SLEEP_WAIT_MS 70u
#define GTA4L_DSI_WAKE_WAIT_MS 120u
#define GTA4L_DSI_ON_WAIT_MS 20u
int gta4l_dsi_set_brightness(uint32_t dbv);
int gta4l_dsi_send_short(uint8_t command);
extern volatile uint32_t gta4l_dsi_bright_state[8];

/*
 * Panel sleep/wake is shared by the backlight service (brightness 0 and a
 * nonzero restore) and the IOMobileFramebuffer selector-12 RequestPowerChange
 * hook. The helpers are idempotent; a repeated request does not resend DCS.
 * [0] sleep requests, [1] wake requests, [2] last request (0 sleep, 1 wake),
 * [3] last sleep result, [4] last wake result, [5] completed transitions,
 * [6] last brightness restore result.
 */
int gta4l_dsi_panel_sleep(void);
int gta4l_dsi_panel_wake(void);
int gta4l_dsi_panel_is_asleep(void);
extern volatile uint32_t gta4l_panel_power_state[7];

void gta4l_backlight_start(void);

void gta4l_handoff_audit_run(void);

#endif /* GTA4L_HANDOFF_AUDIT_H */
