// SPDX-License-Identifier: Apache-2.0
#include "ff.h"
#include "dump3ds_platform.h"
#include <stdint.h>

/* MCU RTC/I2C control is used for timestamp, power-button status, and reboot/power commands. */
#define RTC_I2C2_BASE             0x10144000u
#define RTC_I2C_ENABLE            0x80u
#define RTC_I2C_IRQ_ENABLE        0x40u
#define RTC_I2C_DIR_READ          0x20u
#define RTC_I2C_DIR_WRITE         0x00u
#define RTC_I2C_ACK               0x10u
#define RTC_I2C_PAUSE             0x04u
#define RTC_I2C_START             0x02u
#define RTC_I2C_STOP              0x01u
#define RTC_I2C_CLK_STRETCH       0x0002u
#define RTC_I2C_DELAYS            0x0500u
#define RTC_MCU_WRITE_ADDR        0x4Au
#define RTC_REG_TIME_BCD          0x30u
#define RTC_REG_SYSTEM_POWER      0x20u
#define RTC_REG_DEBUG_STATE       0x7Fu
#define RTC_DEBUG_STATE_LEN       0x13u
#define RTC_DEBUG_RAW_BUTTON      0x12u
#define RTC_RAW_BUTTON_POWER_HELD 0x01u
#define RTC_DEBUG_INVALID_FILL    0xAAu
#define RTC_POWER_OFF_VALUE       0x01u
#define RTC_REBOOT_VALUE          0x04u

typedef struct
{
    volatile uint8_t data;
    volatile uint8_t cnt;
    volatile uint16_t cntex;
    volatile uint16_t scl;
} rtc_i2c_regs_t;

static inline rtc_i2c_regs_t *rtc_i2c_regs(void)
{
    return (rtc_i2c_regs_t *)RTC_I2C2_BASE;
}

static int rtc_i2c_wait_idle(rtc_i2c_regs_t *regs, uint32_t timeout)
{
    while (timeout--)
    {
        if ((regs->cnt & RTC_I2C_ENABLE) == 0u)
            return 1;
    }
    return 0;
}

static void rtc_i2c_abort(rtc_i2c_regs_t *regs)
{
    regs->cnt = (uint8_t)(RTC_I2C_ENABLE | RTC_I2C_PAUSE | RTC_I2C_STOP);

    (void)rtc_i2c_wait_idle(regs, 200000u);
}

static int rtc_i2c_transfer_write(rtc_i2c_regs_t *regs, uint8_t byte, uint8_t flags)
{
    regs->data = byte;
    regs->cnt = (uint8_t)(RTC_I2C_ENABLE | RTC_I2C_DIR_WRITE | flags);

    if (!rtc_i2c_wait_idle(regs, 200000u))
        return 0;

    return (regs->cnt & RTC_I2C_ACK) != 0u;
}

static int rtc_i2c_transfer_read(rtc_i2c_regs_t *regs, uint8_t *out, int last)
{
    uint8_t flags = (uint8_t)(RTC_I2C_DIR_READ | (last ? RTC_I2C_STOP : RTC_I2C_ACK));

    regs->cnt = (uint8_t)(RTC_I2C_ENABLE | flags);

    if (!rtc_i2c_wait_idle(regs, 200000u))
        return 0;

    *out = regs->data;
    return 1;
}

static void rtc_i2c_force_init(void)
{
    rtc_i2c_regs_t *regs = rtc_i2c_regs();

    (void)rtc_i2c_wait_idle(regs, 200000u);

    regs->cnt = 0u;
    regs->cntex = RTC_I2C_CLK_STRETCH;
    regs->scl = RTC_I2C_DELAYS;
}

static void rtc_i2c_init(void)
{
    static int initialized = 0;

    if (initialized)
        return;

    rtc_i2c_force_init();

    initialized = 1;
}

static int rtc_read_mcu_regs(uint8_t reg_addr, uint8_t *out, uint32_t len)
{
    rtc_i2c_regs_t *regs = rtc_i2c_regs();
    uint32_t i;
    uint32_t tries;

    rtc_i2c_init();

    for (tries = 0u; tries < 4u; ++tries) {
        if (!rtc_i2c_wait_idle(regs, 200000u))
            continue;

        if (!rtc_i2c_transfer_write(regs, RTC_MCU_WRITE_ADDR, RTC_I2C_START)) {
            rtc_i2c_abort(regs);
            continue;
        }

        if (!rtc_i2c_transfer_write(regs, reg_addr, 0u)) {
            rtc_i2c_abort(regs);
            continue;
        }

        if (!rtc_i2c_transfer_write(regs, (uint8_t)(RTC_MCU_WRITE_ADDR | 1u), RTC_I2C_START)) {
            rtc_i2c_abort(regs);
            continue;
        }

        for (i = 0u; i < len; ++i) {
            if (!rtc_i2c_transfer_read(regs, &out[i], (i + 1u) == len)) {
                rtc_i2c_abort(regs);
                break;
            }
        }

        if (i == len)
            return 1;
    }
    return 0;
}

static int rtc_write_mcu_reg(uint8_t reg_addr, uint8_t value)
{
    rtc_i2c_regs_t *regs = rtc_i2c_regs();
    uint32_t tries;

    rtc_i2c_init();

    for (tries = 0u; tries < 4u; ++tries) {
        if (!rtc_i2c_wait_idle(regs, 200000u))
            continue;

        if (!rtc_i2c_transfer_write(regs, RTC_MCU_WRITE_ADDR, RTC_I2C_START)) {
            rtc_i2c_abort(regs);
            continue;
        }

        if (!rtc_i2c_transfer_write(regs, reg_addr, 0u)) {
            rtc_i2c_abort(regs);
            continue;
        }

        if (!rtc_i2c_transfer_write(regs, value, RTC_I2C_STOP)) {
            rtc_i2c_abort(regs);
            continue;
        }
        return 1;
    }
    return 0;
}

static void system_wait_forever(void)
{
    for (;;)
        __asm__ volatile ("nop");
}

int system_power_button_held(void)
{
    uint8_t state[RTC_DEBUG_STATE_LEN];
    uint8_t raw;

    if (!rtc_read_mcu_regs(RTC_REG_DEBUG_STATE, state, RTC_DEBUG_STATE_LEN))
        return 0;

    raw = state[RTC_DEBUG_RAW_BUTTON];
    if (raw == RTC_DEBUG_INVALID_FILL)
        return 0;

    return (raw & RTC_RAW_BUTTON_POWER_HELD) == 0u;
}

int system_power_off_now(void)
{
    uint32_t tries;

    for (tries = 0u; tries < 8u; ++tries) {
        rtc_i2c_force_init();
        rtc_i2c_abort(rtc_i2c_regs());

        if (rtc_write_mcu_reg(RTC_REG_SYSTEM_POWER, RTC_POWER_OFF_VALUE))
            system_wait_forever();

        volatile uint32_t pause_count = (1u << 18);
        while (pause_count--)
            __asm__ volatile ("nop");
    }
    return 0;
}

int system_reboot_now(void)
{
    uint32_t tries;
    for (tries = 0u; tries < 8u; ++tries) {
        rtc_i2c_force_init();
        rtc_i2c_abort(rtc_i2c_regs());

        if (rtc_write_mcu_reg(RTC_REG_SYSTEM_POWER, RTC_REBOOT_VALUE))
            system_wait_forever();

        volatile uint32_t pause_count = (1u << 18);
        while (pause_count--)
            __asm__ volatile ("nop");
    }
    return 0;
}

static unsigned rtc_bcd_to_u8(uint8_t value)
{
    return (unsigned)(value & 0x0Fu) + (unsigned)((value >> 4) & 0x0Fu) * 10u;
}

static uint32_t pack_fattime_from_ymdhms(int year, unsigned month, unsigned day, unsigned hour, unsigned minute, unsigned second)
{
    if (year < 1980)
        year = 1980;
    if (year > 2107)
        year = 2107;
    if (month < 1u) month = 1u;
    if (month > 12u) month = 12u;
    if (day < 1u) day = 1u;
    if (day > 31u) day = 31u;
    if (hour > 23u) hour = 23u;
    if (minute > 59u) minute = 59u;
    if (second > 59u) second = 59u;

    return ((uint32_t)(year - 1980) << 25) |
           ((uint32_t)month << 21) |
           ((uint32_t)day << 16) |
           ((uint32_t)hour << 11) |
           ((uint32_t)minute << 5) |
           ((uint32_t)(second / 2u));
}

DWORD get_fattime(void)
{
    uint8_t rtc_raw[7];
    unsigned second;
    unsigned minute;
    unsigned hour;
    unsigned day;
    unsigned month;
    unsigned year_low;
    int year;

    if (!rtc_read_mcu_regs(RTC_REG_TIME_BCD, rtc_raw, sizeof(rtc_raw)))
        return pack_fattime_from_ymdhms(2025, 1u, 1u, 0u, 0u, 0u);

    second = rtc_bcd_to_u8(rtc_raw[0]);
    minute = rtc_bcd_to_u8(rtc_raw[1]);
    hour = rtc_bcd_to_u8(rtc_raw[2]);
    day = rtc_bcd_to_u8(rtc_raw[4]);
    month = rtc_bcd_to_u8(rtc_raw[5]);
    year_low = rtc_bcd_to_u8(rtc_raw[6]);
    year = 2000 + (int)year_low;
    return pack_fattime_from_ymdhms(year, month, day, hour, minute, second);
}
