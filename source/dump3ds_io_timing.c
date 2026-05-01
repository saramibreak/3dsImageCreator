// SPDX-License-Identifier: Apache-2.0
/* I/O timing helpers for the ARM9 dump loop.
 * This file intentionally only wraps existing card reads and FatFs writes;
 * low-level CTRCARD/NTRCARD transport remains in main.c for timing safety.
 */
#include "dump3ds_io_timing.h"
#include "dump3ds_config.h"
#include "fatfs_3ds_sdmmc.h"
#include <stdint.h>
#include <stddef.h>

extern int dump3ds_read_bf_window(uint32_t byte_address,
                                  uint8_t *dst,
                                  uint32_t byte_count,
                                  uint32_t *out_words_read,
                                  uint32_t *out_idle_rd,
                                  uint32_t *out_start_rd,
                                  uint32_t *out_final_rd);

#define DUMP3DS_IO_RECORD_MAX 32u

static dump3ds_io_timing_record_t g_dump3ds_read_records[DUMP3DS_IO_RECORD_MAX];
static dump3ds_io_timing_record_t g_dump3ds_write_records[DUMP3DS_IO_RECORD_MAX];
static uint32_t g_dump3ds_read_record_count = 0u;
static uint32_t g_dump3ds_write_record_count = 0u;
static uint32_t g_dump3ds_read_record_overflow = 0u;
static uint32_t g_dump3ds_write_record_overflow = 0u;
static uint32_t g_dump3ds_read_seq = 0u;
static uint32_t g_dump3ds_write_seq = 0u;
static uint32_t g_dump3ds_read_ms_lo = 0u;
static uint32_t g_dump3ds_read_ms_hi = 0u;
static uint32_t g_dump3ds_write_ms_lo = 0u;
static uint32_t g_dump3ds_write_ms_hi = 0u;
static uint32_t g_dump3ds_sync_ms_lo = 0u;
static uint32_t g_dump3ds_sync_ms_hi = 0u;

static void dump3ds_io_record_store(dump3ds_io_timing_record_t *records,
                                    uint32_t *count,
                                    uint32_t *overflow,
                                    uint32_t max_records,
                                    uint32_t seq,
                                    uint64_t offset,
                                    uint32_t request_bytes,
                                    uint32_t result_code,
                                    uint32_t transferred_bytes,
                                    uint64_t elapsed_ms)
{
#if DUMP3DS_ENABLE_IO_TIMING_DIAG
    dump3ds_io_timing_record_t *record;

    if (records == NULL || count == NULL || overflow == NULL || max_records == 0u)
        return;

    if (*count >= max_records) {
        *overflow += 1u;
        return;
    }

    record = &records[*count];
    record->seq = seq;
    record->offset_lo = (uint32_t)(offset & 0xFFFFFFFFull);
    record->offset_hi = (uint32_t)(offset >> 32);
    record->request_bytes = request_bytes;
    record->result_code = result_code;
    record->transferred_bytes = transferred_bytes;
    record->elapsed_ms_lo = (uint32_t)(elapsed_ms & 0xFFFFFFFFull);
    record->elapsed_ms_hi = (uint32_t)(elapsed_ms >> 32);
    *count += 1u;
#else
    (void)records;
    (void)count;
    (void)overflow;
    (void)max_records;
    (void)seq;
    (void)offset;
    (void)request_bytes;
    (void)result_code;
    (void)transferred_bytes;
    (void)elapsed_ms;
#endif
}

#define REG_TIMER_VAL(n)         (*(volatile uint16_t*)(0x10003000u + ((n) * 4u)))
#define REG_TIMER_CNT(n)         (*(volatile uint16_t*)(0x10003002u + ((n) * 4u)))
#define TIMER_CNT_PRESCALE_1     0x0000u
#define TIMER_CNT_COUNT_UP       0x0004u
#define TIMER_CNT_START          0x0080u
#define TIMER_TICKS_PER_MS       67028ull

void dump3ds_timer_reset_start(void)
{
    REG_TIMER_CNT(0u) = 0u;
    REG_TIMER_CNT(1u) = 0u;
    REG_TIMER_CNT(2u) = 0u;
    REG_TIMER_CNT(3u) = 0u;
    REG_TIMER_VAL(0u) = 0u;
    REG_TIMER_VAL(1u) = 0u;
    REG_TIMER_VAL(2u) = 0u;
    REG_TIMER_VAL(3u) = 0u;
    REG_TIMER_CNT(0u) = TIMER_CNT_PRESCALE_1 | TIMER_CNT_START;
    REG_TIMER_CNT(1u) = TIMER_CNT_COUNT_UP | TIMER_CNT_START;
    REG_TIMER_CNT(2u) = TIMER_CNT_COUNT_UP | TIMER_CNT_START;
    REG_TIMER_CNT(3u) = TIMER_CNT_COUNT_UP | TIMER_CNT_START;
}

static uint64_t dump3ds_timer_now64(void)
{
    uint16_t t3a;
    uint16_t t2a;
    uint16_t t1a;
    uint16_t t0;
    uint16_t t1b;
    uint16_t t2b;
    uint16_t t3b;

    do {
        t3a = REG_TIMER_VAL(3u);
        t2a = REG_TIMER_VAL(2u);
        t1a = REG_TIMER_VAL(1u);
        t0 = REG_TIMER_VAL(0u);
        t1b = REG_TIMER_VAL(1u);
        t2b = REG_TIMER_VAL(2u);
        t3b = REG_TIMER_VAL(3u);
    } while (t1a != t1b || t2a != t2b || t3a != t3b);

    return (((uint64_t)t3a) << 48) |
           (((uint64_t)t2a) << 32) |
           (((uint64_t)t1a) << 16) |
           (uint64_t)t0;
}

static uint64_t dump3ds_timer_ticks_to_ms(uint64_t ticks)
{
    return ticks / TIMER_TICKS_PER_MS;
}

uint64_t dump3ds_timer_now_ms(void)
{
    return dump3ds_timer_ticks_to_ms(dump3ds_timer_now64());
}

int dump3ds_timed_read_bf_window(uint32_t byte_address,
                                  uint8_t *dst,
                                  uint32_t byte_count,
                                  uint32_t *out_words_read,
                                  uint32_t *out_idle_rd,
                                  uint32_t *out_start_rd,
                                  uint32_t *out_final_rd)
{
    uint32_t seq = ++g_dump3ds_read_seq;
    uint64_t start_ms = dump3ds_timer_now_ms();

    int rc = dump3ds_read_bf_window(byte_address,
                                    dst,
                                    byte_count,
                                    out_words_read,
                                    out_idle_rd,
                                    out_start_rd,
                                    out_final_rd);

    uint64_t delta_ms = dump3ds_timer_now_ms() - start_ms;
    uint64_t total_ms = (((uint64_t)g_dump3ds_read_ms_hi) << 32) | (uint64_t)g_dump3ds_read_ms_lo;

    total_ms += delta_ms;
    g_dump3ds_read_ms_lo = (uint32_t)(total_ms & 0xFFFFFFFFull);
    g_dump3ds_read_ms_hi = (uint32_t)(total_ms >> 32);

    dump3ds_io_record_store(g_dump3ds_read_records,
                            &g_dump3ds_read_record_count,
                            &g_dump3ds_read_record_overflow,
                            DUMP3DS_IO_RECORD_MAX,
                            seq,
                            (uint64_t)byte_address,
                            byte_count,
                            (uint32_t)rc,
                            (out_words_read != NULL) ? ((*out_words_read) * 4u) : 0u,
                            delta_ms);
    return rc;
}

FRESULT dump3ds_timed_f_write(FIL *fp, const void *buff, UINT btw, UINT *bw, uint64_t file_offset)
{
    uint32_t seq = ++g_dump3ds_write_seq;
    uint64_t start_ms = dump3ds_timer_now_ms();

    fatfs_3ds_sdmmc_set_user_write_context(seq,
                                           (uint32_t)(file_offset & 0xFFFFFFFFull),
                                           (uint32_t)(file_offset >> 32),
                                           (uint32_t)btw);

    FRESULT fr = f_write(fp, buff, btw, bw);
    fatfs_3ds_sdmmc_set_user_write_context(0u, 0u, 0u, 0u);
    uint64_t delta_ms = dump3ds_timer_now_ms() - start_ms;
    uint64_t total_ms = (((uint64_t)g_dump3ds_write_ms_hi) << 32) | (uint64_t)g_dump3ds_write_ms_lo;

    total_ms += delta_ms;
    g_dump3ds_write_ms_lo = (uint32_t)(total_ms & 0xFFFFFFFFull);
    g_dump3ds_write_ms_hi = (uint32_t)(total_ms >> 32);

    dump3ds_io_record_store(g_dump3ds_write_records,
                            &g_dump3ds_write_record_count,
                            &g_dump3ds_write_record_overflow,
                            DUMP3DS_IO_RECORD_MAX,
                            seq,
                            file_offset,
                            (uint32_t)btw,
                            (uint32_t)fr,
                            (bw != NULL) ? (uint32_t)(*bw) : 0u,
                            delta_ms);
    return fr;
}

FRESULT dump3ds_timed_f_sync(FIL *fp)
{
    uint64_t start_ms = dump3ds_timer_now_ms();
    FRESULT fr = f_sync(fp);

    uint64_t delta_ms = dump3ds_timer_now_ms() - start_ms;
    uint64_t total_ms = (((uint64_t)g_dump3ds_sync_ms_hi) << 32) | (uint64_t)g_dump3ds_sync_ms_lo;

    total_ms += delta_ms;
    g_dump3ds_sync_ms_lo = (uint32_t)(total_ms & 0xFFFFFFFFull);
    g_dump3ds_sync_ms_hi = (uint32_t)(total_ms >> 32);

    return fr;
}

void dump3ds_io_timing_reset(void)
{
    g_dump3ds_read_record_count = 0u;
    g_dump3ds_write_record_count = 0u;
    g_dump3ds_read_record_overflow = 0u;
    g_dump3ds_write_record_overflow = 0u;
    g_dump3ds_read_seq = 0u;
    g_dump3ds_write_seq = 0u;
    g_dump3ds_read_ms_lo = 0u;
    g_dump3ds_read_ms_hi = 0u;
    g_dump3ds_write_ms_lo = 0u;
    g_dump3ds_write_ms_hi = 0u;
    g_dump3ds_sync_ms_lo = 0u;
    g_dump3ds_sync_ms_hi = 0u;
}

void dump3ds_io_timing_get_totals(uint32_t *read_ms_lo,
                                  uint32_t *read_ms_hi,
                                  uint32_t *write_ms_lo,
                                  uint32_t *write_ms_hi,
                                  uint32_t *sync_ms_lo,
                                  uint32_t *sync_ms_hi)
{
    if (read_ms_lo)
        *read_ms_lo = g_dump3ds_read_ms_lo;
    if (read_ms_hi)
        *read_ms_hi = g_dump3ds_read_ms_hi;
    if (write_ms_lo)
        *write_ms_lo = g_dump3ds_write_ms_lo;
    if (write_ms_hi)
        *write_ms_hi = g_dump3ds_write_ms_hi;
    if (sync_ms_lo)
        *sync_ms_lo = g_dump3ds_sync_ms_lo;
    if (sync_ms_hi)
        *sync_ms_hi = g_dump3ds_sync_ms_hi;
}

uint32_t dump3ds_io_timing_get_read_record_count(void)
{
#if DUMP3DS_ENABLE_IO_TIMING_DIAG
    return g_dump3ds_read_record_count;
#else
    return 0u;
#endif
}

uint32_t dump3ds_io_timing_get_write_record_count(void)
{
#if DUMP3DS_ENABLE_IO_TIMING_DIAG
    return g_dump3ds_write_record_count;
#else
    return 0u;
#endif
}

uint32_t dump3ds_io_timing_get_read_record_overflow(void)
{
#if DUMP3DS_ENABLE_IO_TIMING_DIAG
    return g_dump3ds_read_record_overflow;
#else
    return 0u;
#endif
}

uint32_t dump3ds_io_timing_get_write_record_overflow(void)
{
#if DUMP3DS_ENABLE_IO_TIMING_DIAG
    return g_dump3ds_write_record_overflow;
#else
    return 0u;
#endif
}

int dump3ds_io_timing_get_read_record(uint32_t index, dump3ds_io_timing_record_t *out_record)
{
#if DUMP3DS_ENABLE_IO_TIMING_DIAG
    if (out_record == NULL || index >= g_dump3ds_read_record_count)
        return -1;

    *out_record = g_dump3ds_read_records[index];
    return 0;
#else
    (void)index;
    (void)out_record;
    return -1;
#endif
}

int dump3ds_io_timing_get_write_record(uint32_t index, dump3ds_io_timing_record_t *out_record)
{
#if DUMP3DS_ENABLE_IO_TIMING_DIAG
    if (out_record == NULL || index >= g_dump3ds_write_record_count)
        return -1;

    *out_record = g_dump3ds_write_records[index];
    return 0;
#else
    (void)index;
    (void)out_record;
    return -1;
#endif
}
