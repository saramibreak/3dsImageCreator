// SPDX-License-Identifier: Apache-2.0
#include "dump3ds_input.h"
#include "dump3ds_platform.h"
#include <stdint.h>

#define REG_HID_PAD               (*(volatile uint32_t*)0x10146000u)
#define HID_KEY_A                 (1u << 0)
#define HID_KEY_START             (1u << 3)
#define HID_EDGE_STABLE_SAMPLES   8u
#define POWER_EDGE_STABLE_SAMPLES 3u

static void dump3ds_input_spin_delay(volatile uint32_t count)
{
    while (count--)
        __asm__ volatile ("nop");
}

static uint32_t g_hid_start_base = 0u;
static uint32_t g_hid_start_candidate = 0u;
static uint32_t g_hid_start_stable = 0u;
static volatile uint32_t g_reboot_requested = 0u;

static uint32_t hid_pad_read(void)
{
    return REG_HID_PAD;
}

static uint32_t hid_mask_read(uint32_t mask)
{
    return hid_pad_read() & mask;
}

static int hid_wait_for_stable_action(uint32_t mask)
{
    uint32_t base = hid_mask_read(mask);
    uint32_t candidate = base;
    uint32_t stable = 0u;
    uint32_t power_base = (system_power_button_held() != 0) ? 1u : 0u;
    uint32_t power_candidate = power_base;
    uint32_t power_stable = 0u;

    for (;;) {
        uint32_t cur = hid_mask_read(mask);
        if (cur != base) {
            if (cur == candidate) {
                ++stable;
            } else {
                candidate = cur;
                stable = 1u;
            }
            if (stable >= HID_EDGE_STABLE_SAMPLES) {
                uint32_t changed = cur ^ base;
                dump3ds_abort_monitor_reset();

                if ((changed & HID_KEY_A) != 0u)
                    return DUMP3DS_INPUT_A;

                if ((changed & HID_KEY_START) != 0u)
                    return DUMP3DS_INPUT_START;

                base = cur;
                candidate = cur;
                stable = 0u;
            }
        } else {
            candidate = base;
            stable = 0u;
        }

        uint32_t power_cur = (system_power_button_held() != 0) ? 1u : 0u;
        if (power_cur != power_base) {
            if (power_cur == power_candidate) {
                ++power_stable;
            } else {
                power_candidate = power_cur;
                power_stable = 1u;
            }
            if (power_stable >= POWER_EDGE_STABLE_SAMPLES) {
                power_base = power_cur;
                power_candidate = power_cur;
                power_stable = 0u;
                if (power_cur != 0u) {
                    dump3ds_abort_monitor_reset();
                    return DUMP3DS_INPUT_POWER;
                }
            }
        } else {
            power_candidate = power_base;
            power_stable = 0u;
        }

        dump3ds_input_spin_delay(4096u);
    }
}

void dump3ds_abort_monitor_reset(void)
{
    uint32_t cur = hid_mask_read(HID_KEY_START);
    g_hid_start_base = cur;
    g_hid_start_candidate = cur;
    g_hid_start_stable = 0u;
}

bool dump3ds_abort_requested(void)
{
    uint32_t cur = hid_mask_read(HID_KEY_START);
    if (cur != g_hid_start_base) {
        if (cur == g_hid_start_candidate) {
            ++g_hid_start_stable;
        } else {
            g_hid_start_candidate = cur;
            g_hid_start_stable = 1u;
        }
        if (g_hid_start_stable >= HID_EDGE_STABLE_SAMPLES) {
            g_hid_start_base = cur;
            g_hid_start_candidate = cur;
            g_hid_start_stable = 0u;
            g_reboot_requested = 1u;

            return true;
        }
    } else {
        g_hid_start_candidate = cur;
        g_hid_start_stable = 0u;
    }
    return false;
}

int dump3ds_wait_for_a_start_or_power(void)
{
    return hid_wait_for_stable_action(HID_KEY_A | HID_KEY_START);
}

int dump3ds_reboot_requested(void)
{
    return g_reboot_requested != 0u;
}

void dump3ds_reboot_request_clear(void)
{
    g_reboot_requested = 0u;
}
