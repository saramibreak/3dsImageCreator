// SPDX-License-Identifier: Apache-2.0
#ifndef DUMP3DS_IO_TIMING_H
#define DUMP3DS_IO_TIMING_H

#include "ff.h"
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct dump3ds_io_timing_record_s
{
    uint32_t seq;
    uint32_t offset_lo;
    uint32_t offset_hi;
    uint32_t request_bytes;
    uint32_t result_code;
    uint32_t transferred_bytes;
    uint32_t elapsed_ms_lo;
    uint32_t elapsed_ms_hi;
} dump3ds_io_timing_record_t;

void dump3ds_timer_reset_start(void);
uint64_t dump3ds_timer_now_ms(void);
void dump3ds_io_timing_reset(void);
void dump3ds_io_timing_get_totals(uint32_t *read_ms_lo,
                                  uint32_t *read_ms_hi,
                                  uint32_t *write_ms_lo,
                                  uint32_t *write_ms_hi,
                                  uint32_t *sync_ms_lo,
                                  uint32_t *sync_ms_hi);
uint32_t dump3ds_io_timing_get_read_record_count(void);
uint32_t dump3ds_io_timing_get_write_record_count(void);
uint32_t dump3ds_io_timing_get_read_record_overflow(void);
uint32_t dump3ds_io_timing_get_write_record_overflow(void);
int dump3ds_io_timing_get_read_record(uint32_t index, dump3ds_io_timing_record_t *out_record);
int dump3ds_io_timing_get_write_record(uint32_t index, dump3ds_io_timing_record_t *out_record);
int dump3ds_timed_read_bf_window(uint32_t byte_address,
                                 uint8_t *dst,
                                 uint32_t byte_count,
                                 uint32_t *out_words_read,
                                 uint32_t *out_idle_rd,
                                 uint32_t *out_start_rd,
                                 uint32_t *out_final_rd);
FRESULT dump3ds_timed_f_write(FIL *fp, const void *buff, UINT btw, UINT *bw, uint64_t file_offset);
FRESULT dump3ds_timed_f_sync(FIL *fp);

#ifdef __cplusplus
}
#endif

#endif
