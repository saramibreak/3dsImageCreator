// SPDX-License-Identifier: Apache-2.0
/* ARM9 3DS gamecard dumper entry point.
 * Public basis: GBATEK documents NTRCARD detection, command 3Eh transition to
 * 16-byte CTRCARD mode, command 82h header/Initial Data read, seed loading,
 * and byte-addressed CTRCARD reads. 3dbrew/GBATEK document the NCSD/NCCH file
 * formats parsed by the report module. Timing delays and some wait conditions
 * are empirical retail-hardware stabilization points.
 */
#include "common.h"
#include "ff.h"
#include "fatfs_3ds_sdmmc.h"
#include "dump3ds_config.h"
#include "dump3ds_formats.h"
#include "dump3ds_header_report.h"
#include "dump3ds_secure_init.h"
#include "dump3ds_platform.h"
#include "dump3ds_input.h"
#include "dump3ds_paths.h"
#include "dump3ds_io_timing.h"
#include <stdint.h>
#include <stdbool.h>
#include <string.h>

static uint32_t g_last_ctr_words = 0u;
static uint32_t g_last_drlow_first_probe_before = 0u;
static uint32_t g_last_drlow_first_probe_after = 0u;
static uint32_t g_last_drlow_first_probe_word = 0xFFFFFFFFu;
static uint32_t g_last_drlow_first_probe_path = 0u;
static uint32_t g_last_high_follow_mode = 0u;
static uint32_t g_last_high_token0 = 0xFFFFFFFFu;
static uint32_t g_last_high_token1 = 0xFFFFFFFFu;
static uint32_t g_last_high_rearms = 0u;
static uint32_t g_last_high_fifo_reads = 0u;
static inline void report_u32(uint32_t index, uint32_t value);
static void arm9_dcache_clean_invalidate_range(const void *addr, uint32_t len);
static void spin_delay(volatile uint32_t count);
static void dump3ds_publish_status(void);

int dump3ds_read_bf_window(uint32_t byte_address,
                                  uint8_t *dst,
                                  uint32_t byte_count,
                                  uint32_t *out_words_read,
                                  uint32_t *out_idle_rd,
                                  uint32_t *out_start_rd,
                                  uint32_t *out_final_rd);

int dump3ds_reenter_secure(uint32_t *initial_data, uint32_t *id1, uint32_t *id2);
static FATFS g_fatfs_log_fs;

#define DUMP3DS_BUF_ALIGN 32u
#define DUMP3DS_CHUNK_SIZE         0x00080000u
#define DUMP3DS_READ_BURST_BLOCKS  (DUMP3DS_CHUNK_SIZE / 0x0200u)
#define DUMP3DS_SYNC_INTERVAL      0x08000000ull
#define DUMP3DS_PROGRESS_INTERVAL  0x00800000ull

static BYTE g_dump3ds_chunk[DUMP3DS_CHUNK_SIZE] __attribute__((aligned(DUMP3DS_BUF_ALIGN)));

#define DUMP3DS_ROMFS_LEVEL3_PROBE_SIZE  0x00018000u
#define DUMP3DS_ROMFS_LIST_MAX_DIRS     2048u
#define DUMP3DS_ROMFS_LIST_MAX_FILES    8192u
#define DUMP3DS_ROMFS_LIST_MAX_DEPTH    64u

static uint32_t g_dump3ds_rc = 0xFFFFFFFFu;
static uint32_t g_dump3ds_stage = 0u;
static uint32_t g_dump3ds_magic = 0xFFFFFFFFu;
static uint32_t g_dump3ds_size_lo = 0u;
static uint32_t g_dump3ds_size_hi = 0u;
static uint32_t g_dump3ds_written_lo = 0u;
static uint32_t g_dump3ds_written_hi = 0u;
static uint32_t g_dump3ds_words_read = 0u;
static uint32_t g_dump3ds_open_fr = 0xFFFFFFFFu;
static uint32_t g_dump3ds_write_fr = 0xFFFFFFFFu;
static uint32_t g_dump3ds_sync_fr = 0xFFFFFFFFu;
static uint32_t g_dump3ds_close_fr = 0xFFFFFFFFu;
static uint32_t g_dump3ds_mount_fr = 0xFFFFFFFFu;
static uint32_t g_dump3ds_unmount_fr = 0xFFFFFFFFu;
static uint32_t g_dump3ds_segments = 0u;
static char g_dump3ds_path[64];

static uint32_t g_last_cmd_input_words[4];
static uint32_t g_last_cmd_reg32_words[4];
static uint32_t g_last_cmd_reg8_packed[4];

static void fill_bytes_ff(BYTE *dst, uint32_t len)
{
    uint32_t i;

    for (i = 0u; i < len; ++i)
        dst[i] = 0xFFu;
}

static void fill_words_ff_local(uint32_t *dst, uint32_t word_count)
{
    uint32_t i;

    for (i = 0u; i < word_count; ++i)
        dst[i] = 0xFFFFFFFFu;
}

static void copy_dump_bytes(BYTE *dst, const volatile uint32_t *src_words, uint32_t len)
{
    const volatile BYTE *src = (const volatile BYTE *)src_words;
    uint32_t i;

    for (i = 0u; i < len; ++i)
        dst[i] = src[i];
}

/* -------------------------------------------------------------------------- */
/* Shared report                                                               */
/* -------------------------------------------------------------------------- */
static inline void report_stage(uint32_t st)
{
    SHARED_REPORT[0] = 0x43505254u; /* 'CPRT' */
    SHARED_REPORT[1] = st;
}

static inline void report_u32(uint32_t index, uint32_t value)
{
    SHARED_REPORT[index] = value;
}

static void flush_shared_report_words(uint32_t first, uint32_t count)
{
    arm9_dcache_clean_invalidate_range((const void*)(SHARED_REPORT + first), count * sizeof(uint32_t));
}

/* -------------------------------------------------------------------------- */
/* Dump buffers in AXI WRAM                                                   */
/* -------------------------------------------------------------------------- */
/* -------------------------------------------------------------------------- */
/* ARM9 DCache maintenance (ARM946E-S)                                        */
/* -------------------------------------------------------------------------- */
static inline void arm9_drain_write_buffer(void)
{
    uint32_t z = 0;
    __asm__ volatile(
        "mcr p15, 0, %0, c7, c10, 4\n"
        :
        : "r"(z)
        : "memory");
}

static inline void arm9_dcache_clean_invalidate_line(uint32_t addr)
{
    __asm__ volatile(
        "mcr p15, 0, %0, c7, c14, 1\n"
        :
        : "r"(addr)
        : "memory");
}

static void arm9_dcache_clean_invalidate_range(const void *addr, uint32_t len)
{
    uint32_t a = (uint32_t)(uintptr_t)addr;
    uint32_t e = a + len;

    a &= ~31u; /* 32-byte line */

    for (; a < e; a += 32u) {
        arm9_dcache_clean_invalidate_line(a);
    }
    arm9_drain_write_buffer();
}

/* -------------------------------------------------------------------------- */
/* ARM9-visible registers                                                     */
/* Public docs: CONFIG9/NTRCARD/CTRCARD                                       */
/* -------------------------------------------------------------------------- */
typedef volatile uint8_t  vu8;
typedef volatile uint16_t vu16;
typedef volatile uint32_t vu32;

#define REG_CFG9_CARDCTL      (*(vu16*)0x1000000Cu)
#define REG_CFG9_CARDSTATUS   (*(vu8 *)0x10000010u)
#define REG_NTRCARD_MCNT      (*(vu16*)0x10164000u)
#define REG_NTRCARD_MDATA     (*(vu16*)0x10164002u)
#define REG_NTRCARD_ROMCNT    (*(vu32*)0x10164004u)
#define REG_NTRCARD_CMD       ((vu8 *)0x10164008u)
#define REG_NTRCARD_DATA      (*(vu32*)0x1016401Cu)
#define REG_CTRCARD0_CNT      (*(vu32*)0x10004000u)
#define REG_CTRCARD0_BLKCNT   (*(vu32*)0x10004004u)
#define REG_CTRCARD0_SECCNT   (*(vu32*)0x10004008u)
#define REG_CTRCARD0_LOCK     (*(vu32*)0x1000400Cu)
#define REG_CTRCARD0_SECSEED  (*(vu32*)0x10004010u)
#define REG_CTRCARD0_CMD8     ((vu8 *)0x10004020u)
#define REG_CTRCARD0_CMD32    ((vu32*)0x10004020u)
#define REG_CTRCARD0_FIFO     (*(vu32*)0x10004030u)

/* CFG9_CARDCTL */
#define CFG9_CARDCTL_BUS_MASK   0x0003u
#define CFG9_CARDCTL_BUS_NTR    0x0000u
#define CFG9_CARDCTL_BUS_CTR0   0x0002u
#define CFG9_CARDCTL_SPI_SAVE   0x0100u

/* CFG9_CARDSTATUS */
#define CFG9_CARDSTATUS_EMPTY          (1u << 0)
#define CFG9_CARDSTATUS_POWER_SHIFT    2
#define CFG9_CARDSTATUS_POWER_MASK     (3u << CFG9_CARDSTATUS_POWER_SHIFT)
#define CFG9_POWER_OFF                 0u
#define CFG9_POWER_PREPARE             1u
#define CFG9_POWER_ON                  2u
#define CFG9_POWER_REQUEST_DOWN        3u

/* NTRCARD MCNT / ROMCNT (same layout as DS cartridge regs) */
#define CARD_ENABLE            (1u << 15) /* MCNT */
#define CARD_ACTIVATE          (1u << 31) /* ROMCNT write */
#define CARD_nRESET            (1u << 29)
#define CARD_CLK_SLOW          (1u << 27)
#define CARD_BLK_SIZE(n)       (((uint32_t)(n) & 0x7u) << 24)
#define CARD_DATA_READY        (1u << 23)
#define CARD_DELAY2(n)         (((uint32_t)(n) & 0x3Fu) << 16)
#define CARD_DELAY1(n)         (((uint32_t)(n) & 0x1FFFu) << 0)
#define CARD_BUSY              (1u << 31)
#define NTR_ROMCNT_PREWRITE     1u
#define NTR_PREWRITE_VALUE      0x10000000u

/* CTRCARD0 CNT */
#define CTR_TIMEOUT(n)         (((uint32_t)(n) & 0x1Fu) << 0)
#define CTR_TIMEOUT_ERR        (1u << 5)
#define CTR_TIMEOUT_EN         (1u << 6)
#define CTR_CRC_ERR            (1u << 8)
#define CTR_CRC_EN             (1u << 9)
#define CTR_DMA_EN             (1u << 15)
#define CTR_BLK_SIZE(n)        (((uint32_t)(n) & 0xFu) << 16)
#define CTR_CLK_DIV(n)         (((uint32_t)(n) & 0x7u) << 24)
#define CTR_DATA_READY         (1u << 27)
#define CTR_RESET_PIN          (1u << 28)
#define CTR_DIR_WRITE          (1u << 29)
#define CTR_IRQ_EN             (1u << 30)
#define CTR_START              (1u << 31)
#define CTR_BLKCNT_READ(n)     (((uint32_t)(((n) - 1u) & 0x7FFFu)) << 0)
#define CTR_SECCNT_DISABLE     0u
#define CTR_SECCNT_APPLY_READY (1u << 14)

/* -------------------------------------------------------------------------- */
/* Small timing helpers                                                        */
/* -------------------------------------------------------------------------- */
static void spin_delay(volatile uint32_t count)
{
    while (count--) {
        __asm__ volatile ("" ::: "memory");
    }
}

static int wait_bits_u8(volatile uint8_t *reg, uint8_t mask, uint8_t value, uint32_t timeout)
{
    while (timeout--) {
        if (((*reg) & mask) == value)
            return 0;
    }
    return -1;
}

static int wait_rom_not_busy(uint32_t timeout)
{
    while (timeout--) {
        if ((REG_NTRCARD_ROMCNT & CARD_BUSY) == 0)
            return 0;
    }
    return -1;
}

static int wait_rom_data_ready(uint32_t timeout)
{
    while (timeout--) {
        if (REG_NTRCARD_ROMCNT & CARD_DATA_READY)
            return 0;
    }
    return -1;
}

static void drlow_first_probe_reset(void)
{
    g_last_drlow_first_probe_before = 0u;
    g_last_drlow_first_probe_after = 0u;
    g_last_drlow_first_probe_word = 0xFFFFFFFFu;
    g_last_drlow_first_probe_path = 0u;
}

static void high_follow_trace_reset(void)
{
    g_last_high_follow_mode = 0u;
    g_last_high_token0 = 0xFFFFFFFFu;
    g_last_high_token1 = 0xFFFFFFFFu;
    g_last_high_rearms = 0u;
    g_last_high_fifo_reads = 0u;
}

static void ntrcard_bus_recover(void)
{
    /* Best-effort: drop ACTIVATE/CS by clearing ROMCNT. */
    REG_NTRCARD_ROMCNT = 0u;
    spin_delay(512);
}

void ctrcard0_bus_recover(void)
{
    /* Best-effort: stop transfer / release bus. */
    REG_CTRCARD0_CNT = 0x10000000u;
    spin_delay(512);
    REG_CTRCARD0_CNT = 0u;
    spin_delay(512);
}

/* -------------------------------------------------------------------------- */
/* Slot / power                                                                */
/* -------------------------------------------------------------------------- */
static int probe_slot(void)
{
    /* bit0: 0=inserted, 1=empty */
    return ((REG_CFG9_CARDSTATUS & CFG9_CARDSTATUS_EMPTY) == 0) ? 0 : -1;
}

static void cfg9_set_power_state(uint8_t state)
{
    uint8_t v = REG_CFG9_CARDSTATUS;

    v &= (uint8_t)~CFG9_CARDSTATUS_POWER_MASK;
    v |= (uint8_t)((state & 3u) << CFG9_CARDSTATUS_POWER_SHIFT);

    REG_CFG9_CARDSTATUS = v;
}

static int cfg9_select_bus(uint16_t bus)
{
    uint16_t ctl = REG_CFG9_CARDCTL;

    ctl &= (uint16_t)~(CFG9_CARDCTL_BUS_MASK | CFG9_CARDCTL_SPI_SAVE);
    ctl |= (uint16_t)(bus & CFG9_CARDCTL_BUS_MASK);

    REG_CFG9_CARDCTL = ctl;

    spin_delay(1024);
    return 0;
}

typedef struct ctr_init_capture_s
{
    uint32_t stage;
    uint32_t cart_id;
    uint32_t id2;
    uint32_t cardctl;
    uint32_t cardstatus;
    uint32_t cnt;
    uint32_t blkcnt;
    uint32_t romcnt_after_3e;
} ctr_init_capture_t;

static void ctr_init_capture_reset(ctr_init_capture_t *cap)
{
    if (!cap)
        return;

    cap->stage = 0u;
    cap->cart_id = 0u;
    cap->id2 = 0u;
    cap->cardctl = 0u;
    cap->cardstatus = 0u;
    cap->cnt = 0u;
    cap->blkcnt = 0u;
    cap->romcnt_after_3e = 0u;
}

typedef struct ctr82_read_trace_s
{
    uint32_t start_cardctl;
    uint32_t start_cardstatus;
    uint32_t start_cnt;
    uint32_t start_blkcnt;
    uint32_t final_cardctl;
    uint32_t final_cardstatus;
    uint32_t final_cnt;
    uint32_t final_blkcnt;
} ctr82_read_trace_t;

static void ctr82_read_trace_reset(ctr82_read_trace_t *cap)
{
    if (!cap)
        return;

    cap->start_cardctl = 0u;
    cap->start_cardstatus = 0u;
    cap->start_cnt = 0u;
    cap->start_blkcnt = 0u;
    cap->final_cardctl = 0u;
    cap->final_cardstatus = 0u;
    cap->final_cnt = 0u;
    cap->final_blkcnt = 0u;
}

static int ntrcard_get_id1(uint32_t *out_id1);
static int ntrcard_get_id2(uint32_t *out_id2);
static int ntrcard_enter_ctr_mode(void);

/* Switch the card slot from NTRCARD-style access to CTRCARD mode. GBATEK
 * describes the 3DS-card detection path and command 3Eh transition to 16-byte
 * CTRCARD commands; the surrounding bus state is hardware-stabilized here.
 */
static int ctr_switch_to_ctrcard_exact(void)
{
    REG_CTRCARD0_CNT = 0x10000000u;
    REG_CFG9_CARDCTL = (uint16_t)((REG_CFG9_CARDCTL & (uint16_t)~3u) | 2u);
    return 0;
}

/* Power-cycle and reselect the card bus before probing. Public docs describe
 * the relevant card buses/registers; the wait lengths are empirical retail
 * hardware margins to avoid flaky reads after card insertion/replacement.
 */
static int ctr_reset_card_slot_exact(ctr_init_capture_t *cap)
{
    if (probe_slot() != 0)
        return -101;

    cfg9_set_power_state(CFG9_POWER_OFF);

    (void)wait_bits_u8(&REG_CFG9_CARDSTATUS,
                       (uint8_t)CFG9_CARDSTATUS_POWER_MASK,
                       (uint8_t)(CFG9_POWER_OFF << CFG9_CARDSTATUS_POWER_SHIFT),
                       5000000u);
    spin_delay(200000u);

    cfg9_select_bus(CFG9_CARDCTL_BUS_NTR);

    REG_NTRCARD_MCNT = 0u;
    REG_NTRCARD_ROMCNT = 0x20000000u;

    cfg9_set_power_state(CFG9_POWER_PREPARE);

    spin_delay(200000u);

    cfg9_set_power_state(CFG9_POWER_ON);

    if (wait_bits_u8(&REG_CFG9_CARDSTATUS,
                     (uint8_t)CFG9_CARDSTATUS_POWER_MASK,
                     (uint8_t)(CFG9_POWER_ON << CFG9_CARDSTATUS_POWER_SHIFT),
                     5000000u) != 0)
        return -102;

    REG_NTRCARD_MCNT = (uint16_t)(CARD_ENABLE | 0x4000u);
    REG_NTRCARD_MDATA = 0u;
    REG_NTRCARD_ROMCNT = 0x20000000u;

    spin_delay(240000u);

    if (cap) {
        cap->stage = 0x10u;
        cap->cardctl = REG_CFG9_CARDCTL;
        cap->cardstatus = REG_CFG9_CARDSTATUS;
        cap->cnt = REG_CTRCARD0_CNT;
        cap->blkcnt = REG_CTRCARD0_BLKCNT;
    }
    return 0;
}

/* Initialize a 3DS gamecard: NTR ID probe, CTR transition, command 82h
 * Initial Data read, secure-seed setup, then encrypted command readiness.
 */
static int ctr_card_init_exact(ctr_init_capture_t *cap)
{
    uint32_t cart_id = 0u;
    uint32_t id2 = 0u;

    int rc;
    ctr_init_capture_reset(cap);
    rc = ctr_reset_card_slot_exact(cap);

    if (rc != 0)
        return rc;

    ntrcard_bus_recover();
    spin_delay(4096u);

    rc = ntrcard_get_id1(&cart_id);

    if (cap)
        cap->cart_id = cart_id;

    if (rc != 0) {
        if (cap)
            cap->stage = 0xE090u;
        return rc;
    }

    if ((cart_id & 0x10000000u) == 0u) {
        if (cap) {
            cap->stage = 0x20u;
            cap->cardctl = REG_CFG9_CARDCTL;
            cap->cardstatus = REG_CFG9_CARDSTATUS;
        }
        return 0;
    }
    rc = ntrcard_get_id2(&id2);

    if (cap)
        cap->id2 = id2;

    if (rc != 0) {
        if (cap)
            cap->stage = 0xEA0u;
        return rc;
    }
    rc = ntrcard_enter_ctr_mode();

    if (cap)
        cap->romcnt_after_3e = REG_NTRCARD_ROMCNT;

    if (rc != 0) {
        if (cap)
            cap->stage = 0xE3Eu;
        return rc;
    }
    rc = ctr_switch_to_ctrcard_exact();

    if (rc != 0) {
        if (cap)
            cap->stage = 0xEC70u;
        return rc;
    }

    REG_CTRCARD0_BLKCNT = 0u;

    spin_delay(8192u);

    if (cap) {
        cap->stage = 0x30u;
        cap->cardctl = REG_CFG9_CARDCTL;
        cap->cardstatus = REG_CFG9_CARDSTATUS;
        cap->cnt = REG_CTRCARD0_CNT;
        cap->blkcnt = REG_CTRCARD0_BLKCNT;
    }
    return 0;
}

/* -------------------------------------------------------------------------- */
/* NTR 8-byte command transport                                                */
/* -------------------------------------------------------------------------- */
static int ntr_block_code_from_length(uint32_t length)
{
    switch (length) {
        case 0x0000: return 0;
        case 0x0004: return 7;
        case 0x0200: return 1;
        case 0x0400: return 2;
        case 0x0800: return 3;
        case 0x1000: return 4;
        case 0x2000: return 5;
        case 0x4000: return 6;
        default:     return -1;
    }
}

static void ntrcard_write_cmd(const uint8_t cmd[8])
{
    uint32_t i;

    for (i = 0; i < 8; ++i) {
        REG_NTRCARD_CMD[7u - i] = cmd[i];
    }
}

/* NTRCARD transfer used for the documented pre-CTR commands such as ID reads
 * and the 3Eh mode switch.
 */
static int ntrcard_xfer(const uint8_t cmd[8], uint32_t *out_words, uint32_t out_len_bytes)
{
    uint32_t flags;
    uint32_t words;
    uint32_t i;
    int blk;
    uint32_t sink;

    blk = ntr_block_code_from_length(out_len_bytes);

    if (blk < 0)
        return -10;

    ntrcard_write_cmd(cmd);

    flags = CARD_ACTIVATE |
            CARD_nRESET |
            CARD_CLK_SLOW |
            CARD_BLK_SIZE((uint32_t)blk) |
            CARD_DELAY2(0x3Fu) |
            CARD_DELAY1(0x1FFFu);

    if (NTR_ROMCNT_PREWRITE) {
        REG_NTRCARD_ROMCNT = NTR_PREWRITE_VALUE;
        spin_delay(256);
    }
    REG_NTRCARD_ROMCNT = flags;

    if (out_len_bytes == 0) {
        if (wait_rom_not_busy(5000000) != 0) {
            ntrcard_bus_recover();
            return -11;
        }
        return 0;
    }
    words = out_len_bytes >> 2;

    for (i = 0; i < words; ++i) {
        if (wait_rom_data_ready(5000000) != 0) {
            ntrcard_bus_recover();
            return -12;
        }

        if (out_words) {
            out_words[i] = REG_NTRCARD_DATA;
        } else {
            sink = REG_NTRCARD_DATA;
            (void)sink;
        }
    }

    if (wait_rom_not_busy(5000000) != 0) {
        ntrcard_bus_recover();
        return -13;
    }
    return 0;
}

static int ntrcard_get_id1(uint32_t *out_id1)
{
    static const uint8_t cmd[8] = { 0, 0, 0, 0, 0, 0, 0, 0x90 };
    uint32_t tmp;
    int rc;

    if (!out_id1)
        return -20;

    rc = ntrcard_xfer(cmd, &tmp, 4);

    if (rc != 0)
        return rc;

    *out_id1 = tmp;
    return 0;

}

static int ntrcard_get_id2(uint32_t *out_id2)
{
    static const uint8_t cmd[8] = { 0, 0, 0, 0, 0, 0, 0, 0xA0 };
    uint32_t tmp;
    int rc;

    if (!out_id2)
        return -21;

    rc = ntrcard_xfer(cmd, &tmp, 4);

    if (rc != 0)
        return rc;

    *out_id2 = tmp;
    return 0;
}

static int ntrcard_enter_ctr_mode(void)
{
    static const uint8_t cmd[8] = { 0, 0, 0, 0, 0, 0, 0, 0x3E };

    return ntrcard_xfer(cmd, 0, 0);
}

static void ctrcard0_capture_cmd_window(void)
{
    uint32_t i;
    uint8_t tmp[16];

    for (i = 0u; i < 4u; ++i)
        g_last_cmd_reg32_words[i] = REG_CTRCARD0_CMD32[i];

    for (i = 0u; i < 16u; ++i)
        tmp[i] = REG_CTRCARD0_CMD8[i];

    for (i = 0u; i < 4u; ++i)
        g_last_cmd_reg8_packed[i] = pack_le32_from_bytes(tmp + (i * 4u));
}

/* -------------------------------------------------------------------------- */
/* CTRCARD0 16-byte command transport                                          */
/* -------------------------------------------------------------------------- */
typedef enum ctr_cmd_write_mode_e
{
    CTR_CMDW_REV32    = 0, /* REG_CMD32[0]=w3 ... (legacy) */
    CTR_CMDW_FWD32    = 1, /* REG_CMD32[0]=w0 ... */
    CTR_CMDW_BYTES_BE = 2, /* REG_CMD8[0]=MSB of w0 ... */
    CTR_CMDW_BYTES_LE = 3  /* REG_CMD8[0]=LSB of w0 ... */
} ctr_cmd_write_mode_t;

static void ctrcard0_write_cmd(const uint32_t command[4], ctr_cmd_write_mode_t mode)
{
    uint32_t i;

    for (i = 0u; i < 4u; ++i)
        g_last_cmd_input_words[i] = command[i];

    if (mode == CTR_CMDW_REV32) {
        REG_CTRCARD0_CMD32[0] = command[3];
        REG_CTRCARD0_CMD32[1] = command[2];
        REG_CTRCARD0_CMD32[2] = command[1];
        REG_CTRCARD0_CMD32[3] = command[0];

        ctrcard0_capture_cmd_window();
        return;
    }

    if (mode == CTR_CMDW_FWD32) {
        REG_CTRCARD0_CMD32[0] = command[0];
        REG_CTRCARD0_CMD32[1] = command[1];
        REG_CTRCARD0_CMD32[2] = command[2];
        REG_CTRCARD0_CMD32[3] = command[3];

        ctrcard0_capture_cmd_window();
        return;

    }

    if (mode == CTR_CMDW_BYTES_BE) {
        for (i = 0; i < 4u; ++i) {
            uint32_t w = command[i];

            REG_CTRCARD0_CMD8[i * 4u + 0u] = (uint8_t)((w >> 24) & 0xFFu);
            REG_CTRCARD0_CMD8[i * 4u + 1u] = (uint8_t)((w >> 16) & 0xFFu);
            REG_CTRCARD0_CMD8[i * 4u + 2u] = (uint8_t)((w >>  8) & 0xFFu);
            REG_CTRCARD0_CMD8[i * 4u + 3u] = (uint8_t)((w >>  0) & 0xFFu);
        }
        ctrcard0_capture_cmd_window();
        return;
    }
    /* CTR_CMDW_BYTES_LE */
    for (i = 0; i < 4u; ++i) {
        uint32_t w = command[i];

        REG_CTRCARD0_CMD8[i * 4u + 0u] = (uint8_t)((w >>  0) & 0xFFu);
        REG_CTRCARD0_CMD8[i * 4u + 1u] = (uint8_t)((w >>  8) & 0xFFu);
        REG_CTRCARD0_CMD8[i * 4u + 2u] = (uint8_t)((w >> 16) & 0xFFu);
        REG_CTRCARD0_CMD8[i * 4u + 3u] = (uint8_t)((w >> 24) & 0xFFu);
    }
    ctrcard0_capture_cmd_window();
}

static uint32_t ctr_xfer_page_param_from_size(uint32_t page_size)
{
    page_size &= ~3u;

    switch (page_size) {
        case 0x0000u: return 0x00000000u;
        case 0x0004u: return 0x00010000u;
        case 0x0040u: return 0x00030000u;
        case 0x0200u: return 0x00040000u;
        case 0x0400u: return 0x00050000u;
        case 0x0800u: return 0x00060000u;
        case 0x1000u: return 0x00070000u;
        default:      return 0x00070000u;
    }
}

static uint32_t ctr_xfer_transfer_length_for_size(uint32_t page_size)
{
    page_size &= ~3u;

    switch (page_size) {
        case 0x0000u: return 0u;
        case 0x0004u: return 4u;
        case 0x0040u: return 0x40u;
        case 0x0200u: return 0x0200u;
        case 0x0400u: return 0x0400u;
        case 0x0800u: return 0x0800u;
        case 0x1000u: return 0x1000u;
        default:      return 0x1000u;
    }
}

/* Generic 16-byte CTRCARD command transport. Command word ordering and ready
 * waits are based on GBATEK's CTRCARD register model and verified by command
 * 82h/83h/C5h behavior on retail hardware.
 */
static int ctr_send_command_exact(const uint32_t command[4],
                                      uint32_t page_size,
                                      uint32_t blocks,
                                      uint32_t latency,
                                      void *buffer,
                                      uint32_t *out_words_read,
                                      uint32_t *out_idle_rd,
                                      uint32_t *out_start_rd,
                                      uint32_t *out_final_rd,
                                      ctr82_read_trace_t *read_trace)
{
    uint32_t transfer_length;
    uint32_t page_param;
    uint32_t count = 0u;
    uint32_t card_ctrl = 0u;
    uint32_t guard;
    uint8_t *pbuf = (uint8_t *)buffer;
    uint32_t *pbuf32 = (uint32_t *)buffer;
    bool use_buf;
    bool use_buf32;

    if (out_words_read)
        *out_words_read = 0u;

    if (out_idle_rd)
        *out_idle_rd = 0u;

    if (out_start_rd)
        *out_start_rd = 0u;

    if (out_final_rd)
        *out_final_rd = 0u;

    g_last_ctr_words = 0u;

    drlow_first_probe_reset();
    high_follow_trace_reset();

    if (read_trace)
        ctr82_read_trace_reset(read_trace);

    if (!command)
        return -60;

    if (blocks == 0u)
        blocks = 1u;

    page_size &= ~3u;
    page_param = ctr_xfer_page_param_from_size(page_size);

    transfer_length = ctr_xfer_transfer_length_for_size(page_size) * blocks;

    ctrcard0_write_cmd(command, CTR_CMDW_REV32);

    REG_CTRCARD0_BLKCNT = blocks - 1u;
    REG_CTRCARD0_CNT = 0x10000000u;

    if (out_idle_rd)
        *out_idle_rd = REG_CTRCARD0_CNT;

    REG_CTRCARD0_CNT = 0x90000000u | page_param | latency;

    if (out_start_rd)
        *out_start_rd = REG_CTRCARD0_CNT;

    if (read_trace) {
        read_trace->start_cardctl = REG_CFG9_CARDCTL;
        read_trace->start_cardstatus = REG_CFG9_CARDSTATUS;
        read_trace->start_cnt = REG_CTRCARD0_CNT;
        read_trace->start_blkcnt = REG_CTRCARD0_BLKCNT;
    }
    use_buf = (pbuf != 0);
    use_buf32 = (use_buf && ((((uintptr_t)buffer) & 3u) == 0u));

    guard = 0x02000000u;
    card_ctrl = REG_CTRCARD0_CNT;

    while ((guard-- != 0u) && (card_ctrl & 0x80000000u) && (count < transfer_length)) {
        card_ctrl = REG_CTRCARD0_CNT;

        if (card_ctrl & CTR_DATA_READY) {
            uint32_t data = REG_CTRCARD0_FIFO;
            if (use_buf32) {
                *pbuf32++ = data;
            } else if (use_buf) {
                pbuf[0] = (uint8_t)(data >> 0);
                pbuf[1] = (uint8_t)(data >> 8);
                pbuf[2] = (uint8_t)(data >> 16);
                pbuf[3] = (uint8_t)(data >> 24);
                pbuf += 4;
            }
            count += 4u;
        }
    }

    if ((card_ctrl & 0x80000000u) && (count < transfer_length)) {
        guard = 0x00200000u;
        do {
            card_ctrl = REG_CTRCARD0_CNT;
            if (guard-- == 0u)
                break;
        } while ((card_ctrl & CTR_DATA_READY) == 0u);

        if (card_ctrl & CTR_DATA_READY) {
            spin_delay(33u * 8u);

            REG_CTRCARD0_CNT = 0x10000000u;
            REG_CTRCARD0_CNT = 0x90000000u;
        }
    }
    guard = 0x02000000u;

    do {
        card_ctrl = REG_CTRCARD0_CNT;
        if (guard-- == 0u)
            break;
    } while (card_ctrl & 0x80000000u);

    if (out_final_rd)
        *out_final_rd = REG_CTRCARD0_CNT;

    if (read_trace) {
        read_trace->final_cardctl = REG_CFG9_CARDCTL;
        read_trace->final_cardstatus = REG_CFG9_CARDSTATUS;
        read_trace->final_cnt = REG_CTRCARD0_CNT;
        read_trace->final_blkcnt = REG_CTRCARD0_BLKCNT;
    }
    g_last_ctr_words = count >> 2;

    if (out_words_read)
        *out_words_read = g_last_ctr_words;

    g_last_high_follow_mode = 0u;
    g_last_high_token0 = (count >= 4u && buffer) ? ((const uint32_t *)buffer)[0] : 0xFFFFFFFFu;
    g_last_high_token1 = (count >= 8u && buffer) ? ((const uint32_t *)buffer)[1] : 0xFFFFFFFFu;
    g_last_high_rearms = 0u;
    g_last_high_fifo_reads = g_last_ctr_words;

    if (guard == 0u)
        return -61;

    return 0;
}

static int ctr_send_command_fast_read_aligned(const uint32_t command[4],
                                      uint32_t page_size,
                                      uint32_t blocks,
                                      uint32_t latency,
                                      void *buffer,
                                      uint32_t *out_words_read,
                                      uint32_t *out_idle_rd,
                                      uint32_t *out_start_rd,
                                      uint32_t *out_final_rd)
{
    uint32_t transfer_length;
    uint32_t page_param;
    uint32_t count = 0u;
    uint32_t card_ctrl;
    uint32_t guard;
    uint32_t *pbuf32 = (uint32_t *)buffer;

    if (out_words_read)
        *out_words_read = 0u;

    if (out_idle_rd)
        *out_idle_rd = 0u;

    if (out_start_rd)
        *out_start_rd = 0u;

    if (out_final_rd)
        *out_final_rd = 0u;

    if (!command || !buffer)
        return -60;

    if ((((uintptr_t)buffer) & 3u) != 0u)
        return -62;

    if (blocks == 0u)
        blocks = 1u;

    page_size &= ~3u;
    page_param = ctr_xfer_page_param_from_size(page_size);
    transfer_length = ctr_xfer_transfer_length_for_size(page_size) * blocks;

    ctrcard0_write_cmd(command, CTR_CMDW_REV32);

    REG_CTRCARD0_BLKCNT = blocks - 1u;
    REG_CTRCARD0_CNT = 0x10000000u;

    if (out_idle_rd)
        *out_idle_rd = REG_CTRCARD0_CNT;

    REG_CTRCARD0_CNT = 0x90000000u | page_param | latency;

    if (out_start_rd)
        *out_start_rd = REG_CTRCARD0_CNT;

    guard = 0x02000000u;

    while (count < transfer_length) {
        card_ctrl = REG_CTRCARD0_CNT;

        if (card_ctrl & CTR_DATA_READY) {
            *pbuf32++ = REG_CTRCARD0_FIFO;
            count += 4u;
            continue;
        }

        if ((card_ctrl & 0x80000000u) == 0u)
            break;

        if (guard-- == 0u)
            break;
    }
    guard = 0x02000000u;

    do {
        card_ctrl = REG_CTRCARD0_CNT;
        if (guard-- == 0u)
            break;
    } while (card_ctrl & 0x80000000u);

    if (out_final_rd)
        *out_final_rd = REG_CTRCARD0_CNT;

    g_last_ctr_words = count >> 2;

    if (out_words_read)
        *out_words_read = g_last_ctr_words;

    if (guard == 0u || count != transfer_length)
        return -61;

    return 0;
}

/* Command 82h reads NCSD[0x1000..0x11FF] Initial Data and the first NCCH
 * header copy, as described in public gamecard/NCSD documentation.
 */
static int ctr_cmd_read_header_exact(uint32_t *buffer,
                                               uint32_t *out_words_read,
                                               uint32_t *out_idle_rd,
                                               uint32_t *out_start_rd,
                                               uint32_t *out_final_rd,
                                               ctr82_read_trace_t *read_trace)
{
    static const uint32_t readheader_cmd[4] = { 0x82000000u, 0x00000000u, 0x00000000u, 0x00000000u };

    return ctr_send_command_exact(readheader_cmd,
                                      0x0200u,
                                      1u,
                                      0x0704802Cu,
                                      buffer,
                                      out_words_read,
                                      out_idle_rd,
                                      out_start_rd,
                                      out_final_rd,
                                      read_trace);
}

/* Command 83h sends the random value used after secure seed loading. This is
 * part of the public CTRCARD encryption setup flow; the exact status polling is
 * retained from hardware observation.
 */
static int ctr_cmd_seed_exact(uint32_t rand1,
                                        uint32_t rand2,
                                        uint32_t *out_idle_rd,
                                        uint32_t *out_start_rd,
                                        uint32_t *out_final_rd)
{
    const uint32_t seed_cmd[4] = { 0x83000000u, 0x00000000u, rand1, rand2 };

    return ctr_send_command_exact(seed_cmd,
                                      0u,
                                      1u,
                                      0x0700822Cu,
                                      0,
                                      0,
                                      out_idle_rd,
                                      out_start_rd,
                                      out_final_rd,
                                      0);
}

static int ctr_cmd_get_secure_id_exact(uint8_t opcode,
                                                 uint32_t rand1,
                                                 uint32_t rand2,
                                                 uint32_t *out_word,
                                                 uint32_t *out_idle_rd,
                                                 uint32_t *out_start_rd,
                                                 uint32_t *out_final_rd)
{
    uint32_t cmd[4];
    uint32_t words_read = 0u;

    cmd[0] = ((uint32_t)opcode << 24);
    cmd[1] = 0u;
    cmd[2] = rand1;
    cmd[3] = rand2;

    if (out_word)
        *out_word = 0xFFFFFFFFu;

    return ctr_send_command_exact(cmd,
                                      0x0004u,
                                      1u,
                                      0x0701002Cu,
                                      out_word,
                                      &words_read,
                                      out_idle_rd,
                                      out_start_rd,
                                      out_final_rd,
                                      0);
}

static int ctr_cmd_c5_exact(uint32_t rand1,
                                      uint32_t rand2,
                                      uint32_t *out_idle_rd,
                                      uint32_t *out_start_rd,
                                      uint32_t *out_final_rd)
{
    const uint32_t cmd[4] = { 0xC5000000u, 0x00000000u, rand1, rand2 };

    return ctr_send_command_exact(cmd,
                                      0u,
                                      1u,
                                      0x0100002Cu,
                                      0,
                                      0,
                                      out_idle_rd,
                                      out_start_rd,
                                      out_final_rd,
                                      0);
}

#define CTR82_CNT_LOWBITS     0x0700802Cu
#define CTR82_PAGE_SIZE       0x0200u
#define CTR82_BLOCKS          1u
#define CTR82_BLKCNT          (CTR82_BLOCKS - 1u)
#define CTR82_CNT_PREWRITE    1u
#define CTR82_PREWRITE_VALUE  0x10000000u

#define CTR_SEC_RAND1        0x42434445u
#define CTR_SEC_RAND2        0x46474849u
#define CTR_CMD82_CNT_BASE   0x0704802Cu
#define ALT_CNT82_BASE       0x0703800Cu
#define CTR_CMD83_CNT_BASE   0x0700822Cu
#define CTR_CMDA2A3_CNT_BASE 0x0701002Cu
#define CTR_CMDC5_CNT_BASE   0x0100002Cu
#define CTR_CMDBF_CNT_BASE   0x0104822Cu

static void build_ctr_cmd_readdata_exact(uint32_t byte_address, uint32_t out_words[4])
{
    out_words[0] = 0xBF000000u;
    out_words[1] = byte_address;
    out_words[2] = 0u;
    out_words[3] = 0u;
}

typedef struct ctr_secure_probe_capture_s
{
    int rcinit;
    uint32_t mac_valid;
    uint32_t keyid;
    uint32_t seed_words[4];
    int rc83;
    uint32_t final83;
    int rca2;
    uint32_t finala2;
    uint32_t a2_word;
    uint32_t a2_match;
    int rca3;
    uint32_t finala3;
    uint32_t a3_word;
    uint32_t a3_match;
    int rcc5;
    uint32_t finalc5;
    uint32_t seq;
} ctr_secure_probe_capture_t;

static void ctr_secure_probe_capture_reset(ctr_secure_probe_capture_t *cap)
{
    uint32_t i;
    if (!cap)
        return;

    cap->rcinit = -9999;
    cap->mac_valid = 0u;
    cap->keyid = 0u;

    for (i = 0u; i < 4u; ++i)
        cap->seed_words[i] = 0xFFFFFFFFu;

    cap->rc83 = -9999;
    cap->final83 = 0u;
    cap->rca2 = -9999;
    cap->finala2 = 0u;
    cap->a2_word = 0xFFFFFFFFu;
    cap->a2_match = 0u;
    cap->rca3 = -9999;
    cap->finala3 = 0u;
    cap->a3_word = 0xFFFFFFFFu;
    cap->a3_match = 0u;
    cap->rcc5 = -9999;
    cap->finalc5 = 0u;
    cap->seq = 0u;
}

/* Byte-addressed card data read. The NCSD partition table and NCCH offsets are
 * expressed in media units, but the CTRCARD read command accepts byte offsets.
 */
static int ctr_cmd_read_data_multiblock_exact(uint32_t byte_address,
                                                  uint32_t blocks,
                                                  void *buffer,
                                                  uint32_t *out_words_read,
                                                  uint32_t *out_idle_rd,
                                                  uint32_t *out_start_rd,
                                                  uint32_t *out_final_rd,
                                                  ctr82_read_trace_t *read_trace)
{
    uint32_t cmd[4];
    if (blocks == 0u)
        blocks = 1u;

    build_ctr_cmd_readdata_exact(byte_address, cmd);

    if (!read_trace && buffer && ((((uintptr_t)buffer) & 3u) == 0u))
        return ctr_send_command_fast_read_aligned(cmd,
                                                  0x0200u,
                                                  blocks,
                                                  CTR_CMDBF_CNT_BASE,
                                                  buffer,
                                                  out_words_read,
                                                  out_idle_rd,
                                                  out_start_rd,
                                                  out_final_rd);
    return ctr_send_command_exact(cmd,
                                      0x0200u,
                                      blocks,
                                      CTR_CMDBF_CNT_BASE,
                                      buffer,
                                      out_words_read,
                                      out_idle_rd,
                                      out_start_rd,
                                      out_final_rd,
                                      read_trace);
}

static int ctr_cmd_read_data_exact(uint32_t byte_address,
                                             void *buffer,
                                             uint32_t *out_words_read,
                                             uint32_t *out_idle_rd,
                                             uint32_t *out_start_rd,
                                             uint32_t *out_final_rd,
                                             ctr82_read_trace_t *read_trace)
{
    return ctr_cmd_read_data_multiblock_exact(byte_address,
                                                  1u,
                                                  buffer,
                                                  out_words_read,
                                                  out_idle_rd,
                                                  out_start_rd,
                                                  out_final_rd,
                                                  read_trace);
}

static void dump3ds_reset_status(void)
{
    uint32_t i;
    g_dump3ds_rc = 0xFFFFFFFFu;
    g_dump3ds_stage = 0u;
    g_dump3ds_magic = 0xFFFFFFFFu;
    g_dump3ds_size_lo = 0u;
    g_dump3ds_size_hi = 0u;
    g_dump3ds_written_lo = 0u;
    g_dump3ds_written_hi = 0u;
    g_dump3ds_words_read = 0u;
    g_dump3ds_open_fr = 0xFFFFFFFFu;
    g_dump3ds_write_fr = 0xFFFFFFFFu;
    g_dump3ds_sync_fr = 0xFFFFFFFFu;
    g_dump3ds_close_fr = 0xFFFFFFFFu;
    g_dump3ds_mount_fr = 0xFFFFFFFFu;
    g_dump3ds_unmount_fr = 0xFFFFFFFFu;
    g_dump3ds_segments = 0u;
    dump3ds_io_timing_reset();

    report_u32(200u, 0u);
    report_u32(201u, 0u);
    report_u32(202u, 0u);
    report_u32(203u, 0u);
    report_u32(204u, 0u);
    report_u32(205u, 0u);
    report_u32(206u, 0u);
    report_u32(207u, 0u);
    report_u32(208u, 0u);
    report_u32(209u, 0u);
    report_u32(210u, 0u);
    report_u32(211u, 0u);
    report_u32(212u, 0u);
    report_u32(213u, 0u);
    report_u32(214u, 0u);
    report_u32(215u, 0u);
    report_u32(216u, 0u);
    report_u32(217u, 0u);
    report_u32(218u, 0u);
    report_u32(219u, 0u);
    report_u32(220u, 0u);
    report_u32(221u, 0u);
    report_u32(222u, 0u);
    report_u32(223u, 0u);
    report_u32(224u, 0u);

    for (i = 0u; i < (uint32_t)sizeof(g_dump3ds_path); ++i)
        g_dump3ds_path[i] = '\0';
}

static void dump3ds_publish_status(void)
{
    uint32_t mw_attempts = 0u;
    uint32_t mw_successes = 0u;
    uint32_t mw_failures = 0u;
    uint32_t mw_ok_sectors = 0u;
    uint32_t sw_sectors = 0u;
    uint32_t last_mw_rc = 0u;
    uint32_t flat_attempts = 0u;
    uint32_t flat_successes = 0u;
    uint32_t flat_failures = 0u;
    uint64_t wait_tx_ms = 0u;
    uint64_t fifo_ms = 0u;
    uint64_t data_end_ms = 0u;
    uint64_t busy_ms = 0u;
    uint32_t read_ms_lo = 0u;
    uint32_t read_ms_hi = 0u;
    uint32_t write_ms_lo = 0u;
    uint32_t write_ms_hi = 0u;
    uint32_t sync_ms_lo = 0u;
    uint32_t sync_ms_hi = 0u;
    uint64_t elapsed_ms = dump3ds_timer_now_ms();

    dump3ds_io_timing_get_totals(&read_ms_lo,
                                 &read_ms_hi,
                                 &write_ms_lo,
                                 &write_ms_hi,
                                 &sync_ms_lo,
                                 &sync_ms_hi);

    (void)fatfs_3ds_sdmmc_get_perf(&mw_attempts, &mw_successes, &mw_failures, &mw_ok_sectors,
                                   &sw_sectors, &last_mw_rc, &flat_attempts, &flat_successes,
                                   &flat_failures, &wait_tx_ms, &fifo_ms, &data_end_ms, &busy_ms);

    report_u32(186u, g_dump3ds_rc);
    report_u32(187u, g_dump3ds_stage);
    report_u32(188u, g_dump3ds_magic);
    report_u32(189u, g_dump3ds_size_lo);
    report_u32(190u, g_dump3ds_size_hi);
    report_u32(191u, g_dump3ds_written_lo);
    report_u32(192u, g_dump3ds_written_hi);
    report_u32(193u, g_dump3ds_words_read);
    report_u32(194u, g_dump3ds_segments);
    report_u32(195u, g_dump3ds_mount_fr);
    report_u32(196u, g_dump3ds_open_fr);
    report_u32(197u, g_dump3ds_write_fr);
    report_u32(198u, g_dump3ds_sync_fr);
    report_u32(199u, g_dump3ds_close_fr);
    report_u32(200u, mw_attempts);
    report_u32(201u, mw_successes);
    report_u32(202u, mw_failures);
    report_u32(203u, mw_ok_sectors);
    report_u32(204u, sw_sectors);
    report_u32(205u, last_mw_rc);
    report_u32(206u, (uint32_t)(elapsed_ms & 0xFFFFFFFFull));
    report_u32(207u, (uint32_t)(elapsed_ms >> 32));
    report_u32(208u, read_ms_lo);
    report_u32(209u, read_ms_hi);
    report_u32(210u, write_ms_lo);
    report_u32(211u, write_ms_hi);
    report_u32(212u, sync_ms_lo);
    report_u32(213u, sync_ms_hi);
    report_u32(214u, (uint32_t)(wait_tx_ms & 0xFFFFFFFFull));
    report_u32(215u, (uint32_t)(wait_tx_ms >> 32));
    report_u32(216u, (uint32_t)(fifo_ms & 0xFFFFFFFFull));
    report_u32(217u, (uint32_t)(fifo_ms >> 32));
    report_u32(218u, (uint32_t)(data_end_ms & 0xFFFFFFFFull));
    report_u32(219u, (uint32_t)(data_end_ms >> 32));
    report_u32(220u, (uint32_t)(busy_ms & 0xFFFFFFFFull));
    report_u32(221u, (uint32_t)(busy_ms >> 32));
    report_u32(222u, flat_attempts);
    report_u32(223u, flat_successes);
    report_u32(224u, flat_failures);

    flush_shared_report_words(186u, 39u);
}

static void dump3ds_export_and_halt(void)
{
    if (dump3ds_reboot_requested() != 0)
        system_reboot_now();

    while (1) {
        int final_action = dump3ds_wait_for_a_start_or_power();
        if (final_action == DUMP3DS_INPUT_A || final_action == DUMP3DS_INPUT_POWER)
            system_power_off_now();

        if (final_action == DUMP3DS_INPUT_START)
            system_reboot_now();

        __asm__ volatile ("" ::: "memory");
    }
}

static int ctrcard0_secure_session_open_exact(const uint32_t initial_words[16],
                                              uint32_t card_id1,
                                              uint32_t card_id2,
                                              ctr_secure_probe_capture_t *cap)
{
    uint32_t seed_words[4];
    uint32_t rx_word = 0xFFFFFFFFu;
    uint32_t idle_rd = 0u;
    uint32_t start_rd = 0u;
    uint32_t final_rd = 0u;
    int rc;

    ctr_secure_probe_capture_reset(cap);

    if (!initial_words)
        return -200;

    seed_words[0] = 0xFFFFFFFFu;
    seed_words[1] = 0xFFFFFFFFu;
    seed_words[2] = 0xFFFFFFFFu;
    seed_words[3] = 0xFFFFFFFFu;

    if (cap)
        cap->keyid = card_id2;

    rc = dump3ds_secure_prepare_seed_from_initial(initial_words, card_id2, seed_words, cap ? &cap->mac_valid : 0u);

    if (cap) {
        uint32_t i;
        cap->rcinit = rc;
        for (i = 0u; i < 4u; ++i)
            cap->seed_words[i] = seed_words[i];
    }
    if (rc != 0) {
        ctrcard0_bus_recover();
        return rc;
    }
    if (cap && cap->mac_valid == 0u) {
        cap->seq = 0x00000002u;
        ctrcard0_bus_recover();
        return -201;
    }
    if (cap)
        cap->seq = 0x00000003u;

    rc = ctr_cmd_seed_exact(CTR_SEC_RAND1, CTR_SEC_RAND2, &idle_rd, &start_rd, &final_rd);

    if (cap) {
        cap->rc83 = rc;
        cap->final83 = final_rd;
    }
    if (rc != 0) {
        ctrcard0_bus_recover();
        return rc;
    }
    seed_words[3] = dump3ds_secure_bswap32(CTR_SEC_RAND2);
    seed_words[2] = dump3ds_secure_bswap32(CTR_SEC_RAND1);
    rc = dump3ds_secure_load_seed(seed_words, false);

    if (rc != 0) {
        ctrcard0_bus_recover();
        return rc;
    }
    if (cap)
        cap->seq = 0x00000007u;

    rc = ctr_cmd_get_secure_id_exact(0xA2u, CTR_SEC_RAND1, CTR_SEC_RAND2, &rx_word, &idle_rd, &start_rd, &final_rd);

    if (cap) {
        cap->rca2 = rc;
        cap->finala2 = final_rd;
        cap->a2_word = rx_word;
        cap->a2_match = (rx_word == card_id1) ? 1u : 0u;
    }
    if (rc != 0 || rx_word != card_id1) {
        ctrcard0_bus_recover();
        return (rc != 0) ? rc : -202;
    }

    if (cap)
        cap->seq = 0x0000000Fu;

    rx_word = 0xFFFFFFFFu;
    rc = ctr_cmd_get_secure_id_exact(0xA3u, CTR_SEC_RAND1, CTR_SEC_RAND2, &rx_word, &idle_rd, &start_rd, &final_rd);

    if (cap) {
        cap->rca3 = rc;
        cap->finala3 = final_rd;
        cap->a3_word = rx_word;
        cap->a3_match = (rx_word == card_id2) ? 1u : 0u;
    }

    if (rc != 0 || rx_word != card_id2) {
        ctrcard0_bus_recover();
        return (rc != 0) ? rc : -203;
    }

    if (cap)
        cap->seq = 0x0000001Fu;

    rc = ctr_cmd_c5_exact(CTR_SEC_RAND1, CTR_SEC_RAND2, &idle_rd, &start_rd, &final_rd);

    if (cap) {
        cap->rcc5 = rc;
        cap->finalc5 = final_rd;
    }

    if (rc != 0) {
        ctrcard0_bus_recover();
        return rc;
    }
    return 0;
}

int dump3ds_read_bf_window(uint32_t byte_address,
                                 uint8_t *dst,
                                 uint32_t byte_count,
                                 uint32_t *out_words_read,
                                 uint32_t *out_idle_rd,
                                 uint32_t *out_start_rd,
                                 uint32_t *out_final_rd)
{
    uint32_t done = 0u;
    uint32_t words_read = 0u;
    int rc = 0;

    if ((byte_count & 0x1FFu) != 0u)
        return -210;

    while (done < byte_count) {
        uint32_t remain = byte_count - done;
        uint32_t blocks = remain >> 9;
        uint32_t expected_words;

        if (blocks > DUMP3DS_READ_BURST_BLOCKS)
            blocks = DUMP3DS_READ_BURST_BLOCKS;

        expected_words = blocks * (0x0200u / 4u);

        rc = ctr_cmd_read_data_multiblock_exact(byte_address + done,
                                                    blocks,
                                                    dst + done,
                                                    &words_read,
                                                    out_idle_rd,
                                                    out_start_rd,
                                                    out_final_rd,
                                                    0);
        g_dump3ds_words_read = words_read;

        if (rc != 0 || words_read != expected_words)
            return (rc != 0) ? rc : -211;

        done += (blocks * 0x0200u);

        if (((done >> 9) & 0x1Fu) == 0u && dump3ds_abort_requested())
            return -216;
    }
    if (out_words_read)
        *out_words_read = words_read;

    return 0;
}

int dump3ds_reenter_secure(uint32_t *initial_data, uint32_t *id1, uint32_t *id2)
{
    ctr_init_capture_t init_cap;
    ctr_secure_probe_capture_t sec_cap;
    ctr82_read_trace_t read_trace;

    uint32_t words_read = 0u;
    uint32_t idle_rd = 0u;
    uint32_t start_rd = 0u;
    uint32_t final_rd = 0u;
    int rc;

    ctr_init_capture_reset(&init_cap);
    ctr_secure_probe_capture_reset(&sec_cap);
    ctr82_read_trace_reset(&read_trace);

    rc = ctr_card_init_exact(&init_cap);

    if (rc != 0)
        return rc;

    rc = ctr_cmd_read_header_exact(initial_data,
                                             &words_read,
                                             &idle_rd,
                                             &start_rd,
                                             &final_rd,
                                             &read_trace);

    if (rc != 0 || words_read != (0x0200u / 4u)) {
        ctrcard0_bus_recover();
        return (rc != 0) ? rc : -204;
    }
    if (id1)
        *id1 = init_cap.cart_id;

    if (id2)
        *id2 = init_cap.id2;

    return ctrcard0_secure_session_open_exact(initial_data, init_cap.cart_id, init_cap.id2, &sec_cap);
}

static int dump_gamecart_to_3ds_full(void)
{
    static const uint64_t k_segment_limit = 0xFFFFFE00ull;
    static const uint64_t k_fat32_single_file_limit = k_segment_limit;

    ctr_init_capture_t init_cap;
    ctr_secure_probe_capture_t sec_cap;
    ctr82_read_trace_t read_trace;

    uint32_t initial_data[0x200u / 4u];
    uint32_t first_sector[0x200u / 4u];

    uint32_t words_read = 0u;
    uint32_t id1 = 0u;
    uint32_t id2 = 0u;
    uint32_t idle_rd = 0u;
    uint32_t start_rd = 0u;
    uint32_t final_rd = 0u;
    uint64_t image_size = 0u;
    uint64_t total_written = 0u;
    uint64_t segment_written = 0u;
    uint64_t chunk_total = 0u;
    uint64_t first_chunk_total = 0u;
    uint64_t segment_target = 0u;
    uint64_t next_sync_at = DUMP3DS_SYNC_INTERVAL;
    uint64_t next_progress_at = DUMP3DS_PROGRESS_INTERVAL;
    uint32_t media_units = 0u;
    uint32_t seg_index = 0u;
    uint32_t chunk_bytes = 0u;
    uint32_t chunk_fill = 0u;
    uint32_t remaining32 = 0u;

    bool split = false;
    FRESULT fr;
    UINT transferred = 0u;
    char segment_path[64];
    FIL dump_file;
    int rc;

    dump3ds_reset_status();

    g_dump3ds_stage = 0x10u;

    dump3ds_publish_status();

    fill_words_ff_local(initial_data, 0x200u / 4u);
    fill_words_ff_local(first_sector, 0x200u / 4u);

    ctr_init_capture_reset(&init_cap);
    ctr_secure_probe_capture_reset(&sec_cap);
    ctr82_read_trace_reset(&read_trace);

    rc = ctr_card_init_exact(&init_cap);

    if (rc != 0) {
        g_dump3ds_rc = (uint32_t)rc;
        g_dump3ds_stage = 0xE010u;
        dump3ds_publish_status();
        return rc;
    }
    id1 = init_cap.cart_id;
    id2 = init_cap.id2;
    g_dump3ds_stage = 0x20u;

    dump3ds_publish_status();

    rc = ctr_cmd_read_header_exact(initial_data,
                                             &words_read,
                                             &idle_rd,
                                             &start_rd,
                                             &final_rd,
                                             &read_trace);
    g_dump3ds_words_read = words_read;

    dump3ds_publish_status();

    if (rc != 0 || words_read != (0x0200u / 4u)) {
        ctrcard0_bus_recover();
        g_dump3ds_rc = (uint32_t)((rc != 0) ? rc : -204);
        g_dump3ds_stage = 0xE020u;
        dump3ds_publish_status();
        return (rc != 0) ? rc : -204;
    }
    dump3ds_build_path_from_initial((const uint8_t *)initial_data, g_dump3ds_path, (uint32_t)sizeof(g_dump3ds_path));

    g_dump3ds_stage = 0x30u;
    dump3ds_publish_status();

    rc = ctrcard0_secure_session_open_exact(initial_data, id1, id2, &sec_cap);

    if (rc != 0) {
        g_dump3ds_rc = (uint32_t)rc;
        g_dump3ds_stage = 0xE030u;
        dump3ds_publish_status();
        return rc;
    }
    rc = ctr_cmd_read_data_exact(0u,
                                   first_sector,
                                   &words_read,
                                   &idle_rd,
                                   &start_rd,
                                   &final_rd,
                                   &read_trace);

    g_dump3ds_words_read = words_read;
    g_dump3ds_magic = pack_le32_from_bytes(((const BYTE *)first_sector) + 0x100u);

    media_units = pack_le32_from_bytes(((const BYTE *)first_sector) + 0x104u);
    image_size = ((uint64_t)media_units) * 0x200ull;

    g_dump3ds_size_lo = (uint32_t)(image_size & 0xFFFFFFFFull);
    g_dump3ds_size_hi = (uint32_t)(image_size >> 32);

    dump3ds_publish_status();

    if (g_dump3ds_magic != 0x4453434Eu || image_size < 0x200ull) {
        ctrcard0_bus_recover();

        g_dump3ds_rc = (uint32_t)-206;
        g_dump3ds_stage = 0xE050u;
        dump3ds_publish_status();
        return -206;
    }
    fill_bytes_ff(g_dump3ds_chunk, DUMP3DS_CHUNK_SIZE);
    copy_dump_bytes(g_dump3ds_chunk, (const volatile uint32_t *)first_sector, 0x0200u);

    chunk_fill = 0x0200u;
    g_dump3ds_stage = 0x35u;

    dump3ds_publish_status();

    rc = dump3ds_timed_read_bf_window(chunk_fill,
                                g_dump3ds_chunk + chunk_fill,
                                0x1000u - chunk_fill,
                                &words_read,
                                &idle_rd,
                                &start_rd,
                                &final_rd);
    if (rc != 0) {
        ctrcard0_bus_recover();
        g_dump3ds_rc = (uint32_t)((rc != 0) ? rc : -211);
        g_dump3ds_stage = (rc == -216) ? 0x0070u : 0xE055u;
        dump3ds_publish_status();
        return rc;
    }
    copy_dump_bytes(g_dump3ds_chunk + 0x1000u, (const volatile uint32_t *)initial_data, 0x0200u);
    first_chunk_total = image_size;

    if (first_chunk_total > (uint64_t)DUMP3DS_CHUNK_SIZE)
        first_chunk_total = (uint64_t)DUMP3DS_CHUNK_SIZE;

    if (first_chunk_total > 0x4000ull) {
        chunk_fill = 0x4000u;
        remaining32 = (uint32_t)(first_chunk_total - 0x4000ull);

        rc = dump3ds_timed_read_bf_window(chunk_fill,
                                    g_dump3ds_chunk + chunk_fill,
                                    remaining32,
                                    &words_read,
                                    &idle_rd,
                                    &start_rd,
                                    &final_rd);

        if (rc != 0) {
            ctrcard0_bus_recover();
            g_dump3ds_rc = (uint32_t)((rc != 0) ? rc : -211);
            g_dump3ds_stage = (rc == -216) ? 0x0070u : 0xE056u;
            dump3ds_publish_status();
            return rc;
        }
    }
    ctrcard0_bus_recover();
    g_dump3ds_stage = 0x40u;

    dump3ds_publish_status();

    if (fatfs_3ds_sdmmc_init() != 0) {
        g_dump3ds_rc = (uint32_t)-207;
        g_dump3ds_stage = 0xE060u;
        dump3ds_publish_status();
        return -207;
    }
    fr = f_mount(&g_fatfs_log_fs, "0:", 1);

    g_dump3ds_mount_fr = (uint32_t)fr;
    dump3ds_publish_status();

    if (fr != FR_OK) {
        g_dump3ds_rc = (uint32_t)-208;
        g_dump3ds_stage = 0xE070u;
        dump3ds_publish_status();
        return -208;
    }
    fr = dump3ds_export_header_info_file(g_dump3ds_path, g_dump3ds_chunk, initial_data, &id1, &id2);

    if (fr != FR_OK) {
        (void)f_mount(0, "0:", 1);

        g_dump3ds_rc = (uint32_t)(-300 - (int)fr);
        g_dump3ds_stage = 0xE058u;

        dump3ds_publish_status();
        return -300 - (int)fr;
    }
    /*
       FAT32 allows up to 0xFFFFFFFF bytes per file, but this dumper uses
       0xFFFFFE00 as the safe per-segment cap. Split whenever the image would
       exceed the actual per-segment limit, including exact 4 GiB-class dumps.
    */
    split = (image_size > k_fat32_single_file_limit);

    if (first_chunk_total < image_size) {
        g_dump3ds_stage = 0x41u;
        dump3ds_publish_status();

        rc = dump3ds_reenter_secure(initial_data, &id1, &id2);

        if (rc != 0) {
            (void)f_mount(0, "0:", 1);
            g_dump3ds_rc = (uint32_t)rc;
            g_dump3ds_stage = 0xE092u;
            dump3ds_publish_status();
            return rc;
        }
    }
    while (total_written < image_size) {
        segment_target = image_size - total_written;

        if (segment_target > k_segment_limit)
            segment_target = k_segment_limit;

        dump3ds_build_segment_path(g_dump3ds_path, seg_index, split, segment_path, (uint32_t)sizeof(segment_path));

        g_dump3ds_segments = seg_index + 1u;
        g_dump3ds_open_fr = 0xFFFFFFFFu;
        g_dump3ds_write_fr = 0xFFFFFFFFu;
        g_dump3ds_sync_fr = 0xFFFFFFFFu;
        g_dump3ds_close_fr = 0xFFFFFFFFu;

        dump3ds_publish_status();

        fr = f_open(&dump_file, segment_path, FA_WRITE | FA_CREATE_ALWAYS);

        g_dump3ds_open_fr = (uint32_t)fr;

        if (fr != FR_OK) {
            (void)f_mount(0, "0:", 1);
            g_dump3ds_rc = (uint32_t)-209;
            g_dump3ds_stage = 0xE080u;
            dump3ds_publish_status();
            return -209;
        }
        segment_written = 0u;

        if (total_written == 0u) {
            chunk_bytes = (uint32_t)first_chunk_total;
            transferred = 0u;

            fr = dump3ds_timed_f_write(&dump_file, g_dump3ds_chunk, chunk_bytes, &transferred, total_written);
            g_dump3ds_write_fr = (uint32_t)fr;

            if (fr != FR_OK || transferred != chunk_bytes) {
                (void)f_close(&dump_file);
                (void)f_mount(0, "0:", 1);

                g_dump3ds_rc = (uint32_t)-212;
                g_dump3ds_stage = 0xE095u;

                dump3ds_publish_status();
                return -212;
            }
            total_written += (uint64_t)chunk_bytes;
            segment_written += (uint64_t)chunk_bytes;

            g_dump3ds_written_lo = (uint32_t)(total_written & 0xFFFFFFFFull);
            g_dump3ds_written_hi = (uint32_t)(total_written >> 32);

            dump3ds_publish_status();

            if (next_progress_at <= total_written)
                next_progress_at = total_written + DUMP3DS_PROGRESS_INTERVAL;

            if (next_sync_at <= total_written)
                next_sync_at = total_written + DUMP3DS_SYNC_INTERVAL;
        }
        while (segment_written < segment_target) {
            bool need_sync = false;

            if (dump3ds_abort_requested()) {
                g_dump3ds_rc = (uint32_t)-216;
                g_dump3ds_stage = 0x0070u;
                dump3ds_publish_status();

                (void)dump3ds_timed_f_sync(&dump_file);
                (void)f_close(&dump_file);
                (void)f_mount(0, "0:", 1);

                return -216;
            }
            chunk_total = segment_target - segment_written;

            if (chunk_total > (uint64_t)DUMP3DS_CHUNK_SIZE)
                chunk_total = (uint64_t)DUMP3DS_CHUNK_SIZE;

            remaining32 = (uint32_t)chunk_total;

            chunk_fill = 0u;
            g_dump3ds_stage = 0x41u;

            rc = dump3ds_timed_read_bf_window((uint32_t)total_written,
                                        g_dump3ds_chunk,
                                        remaining32,
                                        &words_read,
                                        &idle_rd,
                                        &start_rd,
                                        &final_rd);

            if (rc != 0 && rc != -216) {
                ctrcard0_bus_recover();
                rc = dump3ds_reenter_secure(initial_data, &id1, &id2);

                if (rc == 0) {
                    rc = dump3ds_timed_read_bf_window((uint32_t)total_written,
                                                g_dump3ds_chunk,
                                                remaining32,
                                                &words_read,
                                                &idle_rd,
                                                &start_rd,
                                                &final_rd);
                }
            }

            if (rc != 0) {
                ctrcard0_bus_recover();
                (void)dump3ds_timed_f_sync(&dump_file);
                (void)f_close(&dump_file);
                (void)f_mount(0, "0:", 1);

                g_dump3ds_rc = (uint32_t)((rc != 0) ? rc : -211);
                g_dump3ds_stage = (rc == -216) ? 0x0070u : 0xE0A0u;

                dump3ds_publish_status();
                return rc;
            }
            g_dump3ds_stage = 0x42u;
            chunk_bytes = remaining32;
            transferred = 0u;

            fr = dump3ds_timed_f_write(&dump_file, g_dump3ds_chunk, chunk_bytes, &transferred, total_written);
            g_dump3ds_write_fr = (uint32_t)fr;

            if (fr != FR_OK || transferred != chunk_bytes) {
                (void)dump3ds_timed_f_sync(&dump_file);
                (void)f_close(&dump_file);
                (void)f_mount(0, "0:", 1);

                g_dump3ds_rc = (uint32_t)-212;
                g_dump3ds_stage = 0xE0B0u;

                dump3ds_publish_status();
                return -212;
            }
            total_written += (uint64_t)chunk_bytes;
            segment_written += (uint64_t)chunk_bytes;

            g_dump3ds_written_lo = (uint32_t)(total_written & 0xFFFFFFFFull);
            g_dump3ds_written_hi = (uint32_t)(total_written >> 32);

            if (total_written >= next_progress_at) {
                dump3ds_publish_status();
                next_progress_at += DUMP3DS_PROGRESS_INTERVAL;
            }
            if (total_written >= next_sync_at) {
                need_sync = true;
                next_sync_at += DUMP3DS_SYNC_INTERVAL;
            }
            if (segment_written == segment_target || total_written == image_size)
                need_sync = true;

            if (need_sync) {
                fr = dump3ds_timed_f_sync(&dump_file);
                g_dump3ds_sync_fr = (uint32_t)fr;

                dump3ds_publish_status();

                if (fr != FR_OK) {
                    (void)f_close(&dump_file);
                    (void)f_mount(0, "0:", 1);

                    g_dump3ds_rc = (uint32_t)-213;
                    g_dump3ds_stage = 0xE0B1u;

                    dump3ds_publish_status();
                    return -213;
                }
            }
        }
        fr = f_close(&dump_file);
        g_dump3ds_close_fr = (uint32_t)fr;

        dump3ds_publish_status();

        if (fr != FR_OK) {
            (void)f_mount(0, "0:", 1);
            g_dump3ds_rc = (uint32_t)-214;
            g_dump3ds_stage = 0xE0D0u;

            dump3ds_publish_status();
            return -214;
        }
        ++seg_index;
    }
    ctrcard0_bus_recover();
    g_dump3ds_stage = 0x60u;

    dump3ds_publish_status();
    fr = f_mount(0, "0:", 1);

    g_dump3ds_unmount_fr = (uint32_t)fr;
    g_dump3ds_rc = 0u;
    dump3ds_publish_status();

    return (fr == FR_OK) ? 0 : -215;
}

int main(void)
{
    int rc;

    report_stage(ST_ARM9_ENTER);
    dump3ds_reset_status();

    g_dump3ds_stage = 0x0001u;
    dump3ds_publish_status();

    int launch_action = dump3ds_wait_for_a_start_or_power();

    if (launch_action == DUMP3DS_INPUT_START) {
        g_dump3ds_rc = (uint32_t)-217;
        g_dump3ds_stage = 0x0072u;

        dump3ds_publish_status();
        system_reboot_now();
    }
    if (launch_action == DUMP3DS_INPUT_POWER) {
        g_dump3ds_rc = (uint32_t)-217;
        g_dump3ds_stage = 0x0073u;

        dump3ds_publish_status();
        system_power_off_now();
    }
    if (launch_action != DUMP3DS_INPUT_A) {
        g_dump3ds_rc = (uint32_t)-217;
        g_dump3ds_stage = 0x0071u;

        dump3ds_publish_status();
        dump3ds_export_and_halt();
    }
    while (1) {
        g_dump3ds_stage = 0x0002u;

        dump3ds_publish_status();
        dump3ds_timer_reset_start();

        dump3ds_reboot_request_clear();
        dump3ds_abort_monitor_reset();

        rc = dump_gamecart_to_3ds_full();
        dump3ds_publish_status();

        if (rc == 0)
            report_stage(ST_82_OK);
        else
            report_stage(ST_ERR_82);

        if (dump3ds_reboot_requested() != 0)
            system_reboot_now();

        while (1) {
            int final_action = dump3ds_wait_for_a_start_or_power();

            if (final_action == DUMP3DS_INPUT_A)
                break;

            if (final_action == DUMP3DS_INPUT_START)
                system_reboot_now();

            if (final_action == DUMP3DS_INPUT_POWER)
                system_power_off_now();
        }
    }
}
