// SPDX-License-Identifier: Apache-2.0
/* ARM11 top-screen progress UI.
 * This side reads the small shared report area written by ARM9 and draws a
 * progress/debug overlay. It does not interpret NCSD/NCCH contents; it only
 * displays status, counters and completion/error prompts.
 */
#include "common.h"
#include <stdint.h>

typedef uint32_t u32;
typedef uint8_t  u8;

#define LCD_TOP_CFG      0x10202200u
#define LCD_BOT_CFG      0x10202A00u
#define LCD_CFG_FLAGS    0x00u
#define LCD_CFG_FILL     0x04u
#define LCD_CFG_BKLVL    0x40u
#define LCD_CFG_BKINT    0x44u
#define LCD_FILL_ENABLE  (1u << 24)
#define LCD_ENABLE       (1u << 16)
#define TOP_FB_ADDR      0x181E6000u
#define TOP_W            400
#define TOP_H            240
#define RGB(r,g,b) ((u32)(((r) & 0xFFu) | (((g) & 0xFFu) << 8) | (((b) & 0xFFu) << 16)))
#define PDC0_BASE         0x10400400u
#define PDC0_FB_A1        (PDC0_BASE + 0x68u)
#define PDC0_FB_A2        (PDC0_BASE + 0x6Cu)
#define PDC0_FB_FMT       (PDC0_BASE + 0x70u)
#define PDC0_CTRL         (PDC0_BASE + 0x74u)
#define PDC0_FB_B1        (PDC0_BASE + 0x94u)
#define PDC0_FB_B2        (PDC0_BASE + 0x98u)
#define PDC0_STRIDE       (PDC0_BASE + 0x90u)
#define UI_FONT_FIRST 0x20u
#define UI_FONT_LAST  0x7Eu
#define UI_FONT_WIDTH 11u
#define UI_FONT_HEIGHT 19u
#define UI_FONT_ADVANCE 11u
#define UI_FONT_TOP_TRIM 2u
#define UI_LAYOUT_BODY_SHIFT (0)
#define UI_LAYOUT_TOPLINE_SHIFT (0)

extern const uint16_t ui_font_rows[95][UI_FONT_HEIGHT];

static inline void wr32(u32 addr, u32 value)
{
    *(volatile u32*)addr = value;
}

static void lcd_fill_screen(u32 base, u32 rgb)
{
    *(volatile u32*)(base + LCD_CFG_FLAGS) = 0x00000000u;
    *(volatile u32*)(base + LCD_CFG_FILL) = LCD_FILL_ENABLE | (rgb & 0x00FFFFFFu);
    *(volatile u32*)(base + LCD_CFG_BKLVL) = 0x00000100u;
    *(volatile u32*)(base + LCD_CFG_BKINT) = LCD_ENABLE | 0x000001FFu;
}

static void set_top_color(u32 rgb)
{
    lcd_fill_screen(LCD_TOP_CFG, rgb);
}

static void set_bottom_color(u32 rgb)
{
    lcd_fill_screen(LCD_BOT_CFG, rgb);
}

/* Configure a direct framebuffer view for the top screen. This is UI-only and
 * independent from ARM9 card/SD hardware.
 */
static void pdc0_setup_top_fb(void)
{
    wr32(PDC0_FB_A1, TOP_FB_ADDR);
    wr32(PDC0_FB_A2, TOP_FB_ADDR);
    wr32(PDC0_FB_B1, TOP_FB_ADDR);
    wr32(PDC0_FB_B2, TOP_FB_ADDR);
    wr32(PDC0_STRIDE, 240u * 3u);
    wr32(PDC0_FB_FMT, 0x00080340u);
    wr32(PDC0_CTRL,   0x00010501u);
}

static inline void top_disable_forced_fill(void)
{
    wr32(LCD_TOP_CFG + LCD_CFG_FILL, 0x00000000u);
}

static inline void put_pixel_top(int x, int y, u32 rgb)
{
    volatile u8 *fb = (volatile u8 *)TOP_FB_ADDR;
    u32 off;
    int phys_x;
    int phys_y;
    if ((unsigned)x >= TOP_W || (unsigned)y >= TOP_H)
        return;
    phys_x = x;
    phys_y = (TOP_H - 1) - y;
    off = (u32)((phys_x * TOP_H + phys_y) * 3u);
    fb[off + 0] = (u8)((rgb >> 16) & 0xFFu);
    fb[off + 1] = (u8)((rgb >>  8) & 0xFFu);
    fb[off + 2] = (u8)((rgb >>  0) & 0xFFu);
}

static void clear_top_fb(u32 rgb)
{
    int x;
    int y;
    for (y = 0; y < TOP_H; ++y) {
        for (x = 0; x < TOP_W; ++x)
            put_pixel_top(x, y, rgb);
    }
}

static void draw_char_top(int px, int py, char c, u32 fg)
{
    const uint16_t *glyph;
    int row;
    int col;
    if ((unsigned char)c < UI_FONT_FIRST || (unsigned char)c > UI_FONT_LAST)
        c = '?';
    glyph = ui_font_rows[(unsigned char)c - UI_FONT_FIRST];
    for (row = 0; row < (int)UI_FONT_HEIGHT; ++row) {
        uint16_t bits = glyph[row];
        for (col = 0; col < (int)UI_FONT_WIDTH; ++col) {
            if (bits & (uint16_t)(1u << col))
                put_pixel_top(px + col, py + row - (int)UI_FONT_TOP_TRIM, fg);
        }
    }
}

static void draw_string_top(int px, int py, const char *s, u32 fg)
{
    while (*s) {
        draw_char_top(px, py, *s, fg);
        px += UI_FONT_ADVANCE;
        ++s;
    }
}

static int append_text(char *dst, int pos, const char *s)
{
    while (*s)
        dst[pos++] = *s++;
    return pos;
}

static int append_u64_decimal(char *dst, int pos, uint64_t v)
{
    char digits[24];
    int len = 0;
    if (v == 0u) {
        digits[len++] = '0';
    } else {
        while (v != 0u && len < (int)sizeof(digits)) {
            digits[len++] = (char)('0' + (char)(v % 10u));
            v /= 10u;
        }
    }
    while (len-- > 0)
        dst[pos++] = digits[len];
    return pos;
}

static int append_hex_u32(char *dst, int pos, uint32_t v)
{
    int shift;
    for (shift = 28; shift >= 0; shift -= 4) {
        uint32_t n = (v >> (uint32_t)shift) & 0xFu;
        dst[pos++] = (char)((n < 10u) ? ('0' + n) : ('A' + (n - 10u)));
    }
    return pos;
}

static void build_hex_line(char *out, const char *label, uint32_t value)
{
    int pos = 0;
    pos = append_text(out, pos, label);
    pos = append_hex_u32(out, pos, value);
    out[pos] = '\0';
}

static const char *preinit_stage_name(uint32_t stage)
{
    switch (stage) {
    case 0x0002u: return "PROBING CART";
    case 0x0003u: return "POWER ON";
    case 0x0004u: return "SEND 9F";
    case 0x0005u: return "SEND 71";
    case 0x0006u: return "READ ID1A";
    case 0x0007u: return "READ ID1B";
    case 0x0008u: return "READ ID2";
    case 0x0009u: return "ENTER CTR";
    case 0x000Au: return "MODE TUNER";
    case 0x000Bu: return "START DUMP";
    case 0x0010u: return "READ 82";
    case 0x0020u: return "OPEN SECURE";
    case 0x0030u: return "STITCH";
    case 0x0035u: return "MOUNT/OPEN";
    default: return "INITIALIZING";
    }
}

static void build_u64_line(char *out, const char *label, uint64_t value)
{
    int pos = 0;
    pos = append_text(out, pos, label);
    pos = append_u64_decimal(out, pos, value);
    out[pos] = '\0';
}

static uint32_t calc_percent_u64(uint64_t written, uint64_t total)
{
    if (total == 0u)
        return 0u;
    if (written >= total)
        return 100u;
    return (uint32_t)((written * 100u) / total);
}

static void build_percent_line(char *out, uint32_t percent)
{
    int pos = 0;
    if (percent >= 100u) {
        out[pos++] = '1';
        out[pos++] = '0';
        out[pos++] = '0';
    } else {
        out[pos++] = (char)('0' + ((percent / 10u) % 10u));
        out[pos++] = (char)('0' + (percent % 10u));
    }
    out[pos++] = '%';
    out[pos] = '\0';
}

static void build_hex16_line(char *out, const char *label, uint32_t value)
{
    int pos = 0;
    pos = append_text(out, pos, label);
    pos = append_hex_u32(out, pos, value & 0xFFFFu);
    out[pos] = '\0';
}

static int append_2digits(char *dst, int pos, uint32_t value)
{
    dst[pos++] = (char)('0' + ((value / 10u) % 10u));
    dst[pos++] = (char)('0' + (value % 10u));
    return pos;
}

static void build_time_line(char *out, const char *label, uint64_t ms)
{
    uint64_t total_seconds = ms / 1000ull;
    uint64_t hours = total_seconds / 3600ull;
    uint32_t minutes = (uint32_t)((total_seconds / 60ull) % 60ull);
    uint32_t seconds = (uint32_t)(total_seconds % 60ull);
    int pos = 0;
    pos = append_text(out, pos, label);
    pos = append_u64_decimal(out, pos, hours);
    out[pos++] = ':';
    pos = append_2digits(out, pos, minutes);
    out[pos++] = ':';
    pos = append_2digits(out, pos, seconds);
    out[pos] = '\0';
}

static void draw_bar_top(int x, int y, int w, int h, uint32_t percent, u32 fg, u32 bg, u32 border)
{
    int ix;
    int iy;
    int fill;
    if (percent > 100u)
        percent = 100u;
    fill = (int)((((uint64_t)(w - 2)) * (uint64_t)percent) / 100u);
    for (iy = 0; iy < h; ++iy) {
        for (ix = 0; ix < w; ++ix) {
            u32 color = border;
            if (ix >= 1 && ix < (w - 1) && iy >= 1 && iy < (h - 1))
                color = ((ix - 1) < fill) ? fg : bg;
            put_pixel_top(x + ix, y + iy, color);
        }
    }
}

static int text_width_px(const char *s)
{
    int chars = 0;
    while (*s++)
        ++chars;
    return chars * UI_FONT_ADVANCE;
}

static int ui_y(int y)
{
    return y + UI_LAYOUT_BODY_SHIFT;
}

static int ui_y_topline(int y)
{
    return y + UI_LAYOUT_TOPLINE_SHIFT;
}

static int center_x_for_text(const char *s)
{
    int width = text_width_px(s);
    if (width >= TOP_W)
        return 0;
    return (TOP_W - width) / 2;
}

/* Render the progress UI from ARM9 shared-report words. Completion and error
 * prompts are intentionally simple so card replacement/retry stays reliable.
 */
int main(void)
{
    uint32_t last_stage = 0xFFFFFFFFu;
    uint32_t last_rc = 0xFFFFFFFFu;
    uint32_t last_size_lo = 0xFFFFFFFFu;
    uint32_t last_size_hi = 0xFFFFFFFFu;
    uint32_t last_wr_lo = 0xFFFFFFFFu;
    uint32_t last_wr_hi = 0xFFFFFFFFu;
    uint32_t last_pct = 0xFFFFFFFFu;
    uint32_t last_mw_attempts = 0xFFFFFFFFu;
    uint32_t last_mw_successes = 0xFFFFFFFFu;
    uint32_t last_mw_failures = 0xFFFFFFFFu;
    uint32_t last_mw_ok_sectors = 0xFFFFFFFFu;
    uint32_t last_sw_sectors = 0xFFFFFFFFu;
    uint32_t last_last_mw_rc = 0xFFFFFFFFu;
    uint32_t last_elapsed_lo = 0xFFFFFFFFu;
    uint32_t last_elapsed_hi = 0xFFFFFFFFu;
    uint32_t last_read_ms_lo = 0xFFFFFFFFu;
    uint32_t last_read_ms_hi = 0xFFFFFFFFu;
    uint32_t last_write_ms_lo = 0xFFFFFFFFu;
    uint32_t last_write_ms_hi = 0xFFFFFFFFu;
    uint32_t last_sync_ms_lo = 0xFFFFFFFFu;
    uint32_t last_sync_ms_hi = 0xFFFFFFFFu;
    uint32_t last_wait_tx_ms_lo = 0xFFFFFFFFu;
    uint32_t last_wait_tx_ms_hi = 0xFFFFFFFFu;
    uint32_t last_fifo_ms_lo = 0xFFFFFFFFu;
    uint32_t last_fifo_ms_hi = 0xFFFFFFFFu;
    uint32_t last_data_end_ms_lo = 0xFFFFFFFFu;
    uint32_t last_data_end_ms_hi = 0xFFFFFFFFu;
    uint32_t last_busy_ms_lo = 0xFFFFFFFFu;
    uint32_t last_busy_ms_hi = 0xFFFFFFFFu;
    uint32_t last_flat_attempts = 0xFFFFFFFFu;
    uint32_t last_flat_successes = 0xFFFFFFFFu;
    uint32_t last_flat_failures = 0xFFFFFFFFu;
    set_top_color(RGB(0, 0, 0));
    set_bottom_color(RGB(0, 0, 0));
    pdc0_setup_top_fb();
    top_disable_forced_fill();
    clear_top_fb(RGB(0, 0, 0));
    for (;;) {
        uint32_t magic = SHARED_REPORT[0];
        uint32_t dump_rc = SHARED_REPORT[186];
        uint32_t dump_stage = SHARED_REPORT[187];
        uint32_t dump_magic = SHARED_REPORT[188];
        uint32_t size_lo = SHARED_REPORT[189];
        uint32_t size_hi = SHARED_REPORT[190];
        uint32_t wr_lo = SHARED_REPORT[191];
        uint32_t wr_hi = SHARED_REPORT[192];
        uint32_t mw_attempts = SHARED_REPORT[200];
        uint32_t mw_successes = SHARED_REPORT[201];
        uint32_t mw_failures = SHARED_REPORT[202];
        uint32_t mw_ok_sectors = SHARED_REPORT[203];
        uint32_t sw_sectors = SHARED_REPORT[204];
        uint32_t last_mw_rc = SHARED_REPORT[205];
        uint32_t elapsed_lo = SHARED_REPORT[206];
        uint32_t elapsed_hi = SHARED_REPORT[207];
        uint32_t read_ms_lo = SHARED_REPORT[208];
        uint32_t read_ms_hi = SHARED_REPORT[209];
        uint32_t write_ms_lo = SHARED_REPORT[210];
        uint32_t write_ms_hi = SHARED_REPORT[211];
        uint32_t sync_ms_lo = SHARED_REPORT[212];
        uint32_t sync_ms_hi = SHARED_REPORT[213];
        uint32_t wait_tx_ms_lo = SHARED_REPORT[214];
        uint32_t wait_tx_ms_hi = SHARED_REPORT[215];
        uint32_t fifo_ms_lo = SHARED_REPORT[216];
        uint32_t fifo_ms_hi = SHARED_REPORT[217];
        uint32_t data_end_ms_lo = SHARED_REPORT[218];
        uint32_t data_end_ms_hi = SHARED_REPORT[219];
        uint32_t busy_ms_lo = SHARED_REPORT[220];
        uint32_t busy_ms_hi = SHARED_REPORT[221];
        uint32_t flat_attempts = SHARED_REPORT[222];
        uint32_t flat_successes = SHARED_REPORT[223];
        uint32_t flat_failures = SHARED_REPORT[224];
        uint64_t size;
        uint64_t written;
        uint64_t elapsed_ms;
        uint64_t read_ms;
        uint64_t write_ms;
        uint64_t data_end_ms;
        uint64_t busy_ms;
        uint32_t percent;
        char line1[48];
        char line2[48];
        char line3[8];
        char line4[48];
        char line5[48];
        char line6[48];
        char line7[48];
        char line10[48];
        char line11[48];
        u32 bg = RGB(0, 0, 0);
        u32 fg = RGB(255, 255, 255);
        u32 hi = RGB(64, 192, 255);
        if (magic != 0x43505254u)
            continue;
        size = (((uint64_t)size_hi) << 32) | (uint64_t)size_lo;
        written = (((uint64_t)wr_hi) << 32) | (uint64_t)wr_lo;
        elapsed_ms = (((uint64_t)elapsed_hi) << 32) | (uint64_t)elapsed_lo;
        read_ms = (((uint64_t)read_ms_hi) << 32) | (uint64_t)read_ms_lo;
        write_ms = (((uint64_t)write_ms_hi) << 32) | (uint64_t)write_ms_lo;
        data_end_ms = (((uint64_t)data_end_ms_hi) << 32) | (uint64_t)data_end_ms_lo;
        busy_ms = (((uint64_t)busy_ms_hi) << 32) | (uint64_t)busy_ms_lo;
        percent = calc_percent_u64(written, size);
        if (dump_stage == last_stage && dump_rc == last_rc && size_lo == last_size_lo &&
            size_hi == last_size_hi && wr_lo == last_wr_lo && wr_hi == last_wr_hi &&
            percent == last_pct && mw_attempts == last_mw_attempts && mw_successes == last_mw_successes &&
            mw_failures == last_mw_failures && mw_ok_sectors == last_mw_ok_sectors &&
            sw_sectors == last_sw_sectors && last_mw_rc == last_last_mw_rc &&
            elapsed_lo == last_elapsed_lo && elapsed_hi == last_elapsed_hi &&
            read_ms_lo == last_read_ms_lo && read_ms_hi == last_read_ms_hi &&
            write_ms_lo == last_write_ms_lo && write_ms_hi == last_write_ms_hi &&
            sync_ms_lo == last_sync_ms_lo && sync_ms_hi == last_sync_ms_hi &&
            wait_tx_ms_lo == last_wait_tx_ms_lo && wait_tx_ms_hi == last_wait_tx_ms_hi &&
            fifo_ms_lo == last_fifo_ms_lo && fifo_ms_hi == last_fifo_ms_hi &&
            data_end_ms_lo == last_data_end_ms_lo && data_end_ms_hi == last_data_end_ms_hi &&
            busy_ms_lo == last_busy_ms_lo && busy_ms_hi == last_busy_ms_hi &&
            flat_attempts == last_flat_attempts && flat_successes == last_flat_successes &&
            flat_failures == last_flat_failures) {
            continue;
        }
        last_stage = dump_stage;
        last_rc = dump_rc;
        last_size_lo = size_lo;
        last_size_hi = size_hi;
        last_wr_lo = wr_lo;
        last_wr_hi = wr_hi;
        last_pct = percent;
        last_mw_attempts = mw_attempts;
        last_mw_successes = mw_successes;
        last_mw_failures = mw_failures;
        last_mw_ok_sectors = mw_ok_sectors;
        last_sw_sectors = sw_sectors;
        last_last_mw_rc = last_mw_rc;
        last_elapsed_lo = elapsed_lo;
        last_elapsed_hi = elapsed_hi;
        last_read_ms_lo = read_ms_lo;
        last_read_ms_hi = read_ms_hi;
        last_write_ms_lo = write_ms_lo;
        last_write_ms_hi = write_ms_hi;
        last_sync_ms_lo = sync_ms_lo;
        last_sync_ms_hi = sync_ms_hi;
        last_wait_tx_ms_lo = wait_tx_ms_lo;
        last_wait_tx_ms_hi = wait_tx_ms_hi;
        last_fifo_ms_lo = fifo_ms_lo;
        last_fifo_ms_hi = fifo_ms_hi;
        last_data_end_ms_lo = data_end_ms_lo;
        last_data_end_ms_hi = data_end_ms_hi;
        last_busy_ms_lo = busy_ms_lo;
        last_busy_ms_hi = busy_ms_hi;
        last_flat_attempts = flat_attempts;
        last_flat_successes = flat_successes;
        last_flat_failures = flat_failures;
        clear_top_fb(bg);
        set_bottom_color(RGB(0, 0, 0));
        if (dump_stage == 0x0001u) {
            draw_string_top(0, ui_y_topline(0), "PRESS A TO START", fg);
            draw_string_top(0, ui_y(24), "PRESS START TO REBOOT", fg);
            draw_string_top(0, ui_y(48), "PRESS POWER TO OFF", fg);
            draw_bar_top(0, ui_y(80), 400, 24, 0u, hi, RGB(16, 16, 16), RGB(96, 96, 96));
            continue;
        }
        if (dump_magic != 0x4453434Eu || size == 0u || size == 0xFFFFFFFFFFFFFFFFull || dump_stage < 0x0035u) {
            char st_line[32];
            char rc_line[32];
            draw_string_top(0, ui_y_topline(0), "INITIALIZING", fg);
            draw_string_top(0, ui_y(24), preinit_stage_name(dump_stage), fg);
            draw_bar_top(0, ui_y(56), 400, 24, 0u, hi, RGB(16, 16, 16), RGB(96, 96, 96));
            if ((dump_stage & 0xF000u) == 0xE000u) {
                draw_string_top(0, ui_y(104), "ERROR", fg);
                build_hex16_line(st_line, "ST=", dump_stage);
                build_hex_line(rc_line, "RC=", dump_rc);
                draw_string_top(0, ui_y(128), st_line, fg);
                draw_string_top(0, ui_y(152), rc_line, fg);
            }
            continue;
        }
        int y_bytes = 0;
        int y_total = 20;
        int y_bar = 44;
        int y_mid = 74;
        int y_row1 = 96;
        int y_row2 = 116;
        int y_row3 = 136;
        int show_finish_controls = 0;
        int show_progress_percent = 0;
        if (written >= size && dump_rc == 0u) {
            show_finish_controls = 1;
        } else if ((dump_stage & 0xF000u) == 0xE000u) {
            show_finish_controls = 1;
        } else {
            show_progress_percent = 1;
        }
        build_u64_line(line1, "BYTES ", written);
        build_u64_line(line2, "TOTAL ", size);
        build_percent_line(line3, percent);
        draw_string_top(0, ui_y_topline(y_bytes), line1, fg);
        draw_string_top(0, ui_y(y_total), line2, fg);
        draw_bar_top(0, ui_y(y_bar), 400, 24, percent, hi, RGB(16, 16, 16), RGB(96, 96, 96));
        build_u64_line(line4, "RDMS ", read_ms);
        build_u64_line(line5, "WRMS ", write_ms);
        build_u64_line(line6, "DEMS ", data_end_ms);
        build_u64_line(line7, "BYMS ", busy_ms);
        build_time_line(line10, "TIME ", elapsed_ms);
        build_hex_line(line11, "MRC ", last_mw_rc);
        if (show_finish_controls) {
            const char *action_a = ((dump_stage & 0xF000u) == 0xE000u) ? "A: RETRY DUMP" : "A: NEXT DUMP";
            draw_string_top(0, ui_y(y_mid), action_a, fg);
            draw_string_top(144, ui_y(y_mid), "START: REBOOT", fg);
            draw_string_top(290, ui_y(y_mid), "POWER: OFF", fg);
        } else if (show_progress_percent) {
            draw_string_top(center_x_for_text(line3), ui_y(y_mid), line3, hi);
        }
        draw_string_top(0, ui_y(y_row1), line4, fg);
        draw_string_top(200, ui_y(y_row1), line6, fg);
        draw_string_top(0, ui_y(y_row2), line5, fg);
        draw_string_top(200, ui_y(y_row2), line7, fg);
        draw_string_top(0, ui_y(y_row3), line10, fg);
        draw_string_top(200, ui_y(y_row3), line11, fg);
    }
}
