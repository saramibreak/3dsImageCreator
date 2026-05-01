// SPDX-License-Identifier: Apache-2.0
/* FatFs disk I/O bridge for the 3DS SD/MMC controller.
 * This header is project code around FatFs, not part of upstream FatFs. The
 * controller register names and transfer-state diagnostics are based on public
 * 3DS/DS hardware notes plus observed controller behavior during large writes.
 */
#ifndef FATFS_3DS_SDMMC_H
#define FATFS_3DS_SDMMC_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct fatfs_3ds_sdmmc_diag_record_s
{
    uint32_t seq;
    uint32_t phase;
    uint32_t rc;
    uint32_t sector;
    uint32_t count;
    uint32_t cmd;
    uint32_t arg;
    uint32_t status;
    uint32_t err_status;
    uint32_t clk_ctrl;
    uint32_t option;
    uint32_t stop;
    uint32_t blocklen;
    uint32_t blockcount;
    uint32_t blocklen32;
    uint32_t blockcount32;
    uint32_t dma_ext_mode;
    uint32_t fifo32_cnt;
    uint32_t fifo_block_index;
    uint32_t fifo_block_written_halfwords;
    uint32_t fifo_transfer_written_halfwords;
    uint32_t fifo_block_halfwords;
    uint32_t fifo_total_halfwords;
} fatfs_3ds_sdmmc_diag_record_t;

typedef struct fatfs_3ds_sdmmc_wait_trace_record_s
{
    uint32_t seq;
    uint32_t phase;
    uint32_t rc;
    uint32_t polls_delta;
    uint32_t polls_total;
    uint32_t status;
    uint32_t prev_status;
    uint32_t err_status;
    uint32_t datactl32;
    uint32_t stat0;
    uint32_t stat1;
} fatfs_3ds_sdmmc_wait_trace_record_t;

typedef struct fatfs_3ds_sdmmc_data_end_wait_record_s
{
    uint32_t seq;
    uint32_t sector;
    uint32_t count;
    uint32_t polls;
    uint32_t status;
    uint32_t err_status;
} fatfs_3ds_sdmmc_data_end_wait_record_t;

typedef struct fatfs_3ds_sdmmc_transfer_context_record_s
{
    uint32_t seq;
    uint32_t sector;
    uint32_t count;
} fatfs_3ds_sdmmc_transfer_context_record_t;

typedef struct fatfs_3ds_sdmmc_write_call_record_s
{
    uint32_t call_seq;
    uint32_t user_write_seq;
    uint32_t file_offset_lo;
    uint32_t file_offset_hi;
    uint32_t requested_bytes;
    uint32_t sector;
    uint32_t count;
    uint32_t flags;
    uint32_t result_rc;
} fatfs_3ds_sdmmc_write_call_record_t;

typedef struct fatfs_3ds_sdmmc_write_step_record_s
{
    uint32_t call_seq;
    uint32_t user_write_seq;
    uint32_t sector;
    uint32_t remaining_before;
    uint32_t attempt_count;
    uint32_t path;
    uint32_t rc;
} fatfs_3ds_sdmmc_write_step_record_t;

typedef struct fatfs_3ds_sdmmc_try4_failure_record_s
{
    uint32_t diag_seq;
    uint32_t call_seq;
    uint32_t user_write_seq;
    uint32_t sector;
    uint32_t remaining_before;
    uint32_t attempt_count;
    uint32_t rc;
    uint32_t status;
    uint32_t err_status;
    uint32_t stat0;
    uint32_t stat1;
    uint32_t datactl32;
    uint32_t cmd;
    uint32_t arg;
    uint32_t option;
    uint32_t stop;
    uint32_t blocklen;
    uint32_t blockcount;
    uint32_t blocklen32;
    uint32_t blockcount32;
    uint32_t fifo32_cnt;
    uint32_t resp0;
    uint32_t resp1;
    uint32_t resp2;
    uint32_t resp3;
} fatfs_3ds_sdmmc_try4_failure_record_t;

typedef struct fatfs_3ds_sdmmc_wait_summary_s
{
    uint32_t data_end_waits;
    uint32_t data_end_total_polls_lo;
    uint32_t data_end_total_polls_hi;
    uint32_t data_end_max_polls;
    uint32_t data_end_max_seq;
    uint32_t data_end_max_sector;
    uint32_t data_end_max_count;
    uint32_t data_end_max_status;
    uint32_t data_end_max_err_status;
    uint32_t busy_waits;
    uint32_t busy_total_polls_lo;
    uint32_t busy_total_polls_hi;
    uint32_t busy_max_polls;
    uint32_t busy_max_seq;
    uint32_t busy_max_sector;
    uint32_t busy_max_count;
    uint32_t busy_max_status;
    uint32_t busy_max_err_status;
} fatfs_3ds_sdmmc_wait_summary_t;

typedef struct fatfs_3ds_sdmmc_warmup_info_s
{
    uint32_t enabled;
    uint32_t attempted;
    uint32_t completed;
    uint32_t seq;
    uint32_t sector;
    uint32_t count;
    uint32_t rc;
    uint32_t status;
    uint32_t err_status;
} fatfs_3ds_sdmmc_warmup_info_t;

int fatfs_3ds_sdmmc_init(void);
int fatfs_3ds_sdmmc_get_status(uint8_t *out_present, uint8_t *out_initialized, uint8_t *out_write_protected);
int fatfs_3ds_sdmmc_read_sectors(void *buff, uint32_t sector, uint32_t count);
int fatfs_3ds_sdmmc_write_sectors(const void *buff, uint32_t sector, uint32_t count);
int fatfs_3ds_sdmmc_sync(void);
int fatfs_3ds_sdmmc_get_sector_count(uint32_t *out_sector_count);
int fatfs_3ds_sdmmc_get_sector_size(uint16_t *out_sector_size);
int fatfs_3ds_sdmmc_get_erase_block_size(uint32_t *out_erase_block_size);
int fatfs_3ds_sdmmc_get_debug(uint32_t *out_last_status, uint32_t *out_last_error, uint32_t *out_last_ocr, uint32_t *out_sector_count, uint32_t *out_rca, uint32_t *out_flags);
int fatfs_3ds_sdmmc_get_perf(uint32_t *out_mw_attempts, uint32_t *out_mw_successes, uint32_t *out_mw_failures, uint32_t *out_mw_ok_sectors, uint32_t *out_sw_sectors, uint32_t *out_last_mw_rc, uint32_t *out_flat_attempts, uint32_t *out_flat_successes, uint32_t *out_flat_failures, uint64_t *out_wait_tx_ms, uint64_t *out_fifo_ms, uint64_t *out_data_end_ms, uint64_t *out_busy_ms);
int fatfs_3ds_sdmmc_get_diag(fatfs_3ds_sdmmc_diag_record_t *out_records, uint32_t max_records, uint32_t *out_count, uint32_t *out_overflow);
int fatfs_3ds_sdmmc_get_wait_trace(fatfs_3ds_sdmmc_wait_trace_record_t *out_records, uint32_t max_records, uint32_t *out_count, uint32_t *out_overflow);
int fatfs_3ds_sdmmc_get_data_end_wait_records(fatfs_3ds_sdmmc_data_end_wait_record_t *out_records, uint32_t max_records, uint32_t *out_count, uint32_t *out_overflow);
int fatfs_3ds_sdmmc_get_transfer_context_records(fatfs_3ds_sdmmc_transfer_context_record_t *out_records, uint32_t max_records, uint32_t *out_count, uint32_t *out_overflow);
void fatfs_3ds_sdmmc_set_user_write_context(uint32_t seq, uint32_t file_offset_lo, uint32_t file_offset_hi, uint32_t requested_bytes);
int fatfs_3ds_sdmmc_get_write_call_records(fatfs_3ds_sdmmc_write_call_record_t *out_records, uint32_t max_records, uint32_t *out_count, uint32_t *out_overflow);
int fatfs_3ds_sdmmc_get_write_step_records(fatfs_3ds_sdmmc_write_step_record_t *out_records, uint32_t max_records, uint32_t *out_count, uint32_t *out_overflow);
int fatfs_3ds_sdmmc_get_try4_failure_records(fatfs_3ds_sdmmc_try4_failure_record_t *out_records, uint32_t max_records, uint32_t *out_count, uint32_t *out_overflow);
int fatfs_3ds_sdmmc_get_try3_success_records(fatfs_3ds_sdmmc_try4_failure_record_t *out_records, uint32_t max_records, uint32_t *out_count, uint32_t *out_overflow);
int fatfs_3ds_sdmmc_get_wait_summary(fatfs_3ds_sdmmc_wait_summary_t *out_summary);
int fatfs_3ds_sdmmc_get_warmup_info(fatfs_3ds_sdmmc_warmup_info_t *out_info);

#ifdef __cplusplus
}
#endif
#endif /* FATFS_3DS_SDMMC_H */
