// SPDX-License-Identifier: Apache-2.0
/* 3DS SD/MMC controller backend used by FatFs.
 * Public basis: the TMIO-like SD/MMC register map and multi-block command
 * behavior are taken from public 3DS/DS hardware notes where available. The
 * retry thresholds, DATA_END diagnostics, and conservative 3-sector fallback
 * are empirical choices from retail-hardware testing.
 */
#include "fatfs_3ds_sdmmc.h"
#include "dump3ds_config.h"
#include <stdbool.h>
#include <stddef.h>

typedef volatile uint16_t vu16;
typedef volatile uint32_t vu32;

#define REG_CFG9_SDMMC_CTL (*(vu16*)0x10000020u)

#define SDMMC_CTL_SD_SLOT_POWER_OFF  (1u << 0)
#define SDMMC_CTL_ALT_TO_ARM11       (1u << 8)
#define SDMMC_CTL_USE_CONTROLLER1    (1u << 9)

#define SDMMC1_BASE                  0x10006000u
#define SDMMC_PORT_SD_SLOT           0u
#define SDMMC_PORTSEL_UNK10          (1u << 10)

#define TMIO_HCLK_HZ                 67027964u
#define REG_TIMER_VAL(n)              (*(vu16*)(0x10003000u + ((n) * 4u)))
#define TIMER_TICKS_PER_MS            67028ull

#define CMD_ACMD                     (1u << 6)
#define CMD_RESP_AUTO                (0u << 8)
#define CMD_RESP_NONE                (3u << 8)
#define CMD_RESP_R1                  (4u << 8)
#define CMD_RESP_R1B                 (5u << 8)
#define CMD_RESP_R2                  (6u << 8)
#define CMD_RESP_R3                  (7u << 8)
#define CMD_RESP_R6                  CMD_RESP_R1
#define CMD_RESP_R7                  CMD_RESP_R1
#define CMD_RESP_MASK                (7u << 8)
#define CMD_DATA_EN                  (1u << 11)
#define CMD_DATA_READ                (1u << 12)
#define CMD_DATA_WRITE               0u
#define CMD_MULTI_BLOCK             (1u << 13)

#define STATUS_RESP_END              (1u << 0)
#define STATUS_DATA_END              (1u << 2)
#define STATUS_REMOVE                (1u << 3)
#define STATUS_INSERT                (1u << 4)
#define STATUS_DETECT                (1u << 5)
#define STATUS_NO_WRPROT             (1u << 7)
#define STATUS_DAT3_REMOVE           (1u << 8)
#define STATUS_DAT3_INSERT           (1u << 9)
#define STATUS_DAT3_DETECT           (1u << 10)
#define STATUS_ERR_CMD_IDX           (1u << 16)
#define STATUS_ERR_CRC               (1u << 17)
#define STATUS_ERR_STOP_BIT          (1u << 18)
#define STATUS_ERR_DATA_TIMEOUT      (1u << 19)
#define STATUS_ERR_RX_OVERF          (1u << 20)
#define STATUS_ERR_TX_UNDERF         (1u << 21)
#define STATUS_ERR_CMD_TIMEOUT       (1u << 22)
#define STATUS_SD_BUSY               (1u << 23)
#define STATUS_RX_RDY                (1u << 24)
#define STATUS_TX_REQ                (1u << 25)
#define STATUS_CMD_BUSY              (1u << 30)
#define STATUS_ERR_ILL_ACC           (1u << 31)
#define STATUS_MASK_ERR              (STATUS_ERR_ILL_ACC | STATUS_ERR_CMD_TIMEOUT | STATUS_ERR_TX_UNDERF | \
                                     STATUS_ERR_RX_OVERF | STATUS_ERR_DATA_TIMEOUT | STATUS_ERR_STOP_BIT | \
                                     STATUS_ERR_CRC | STATUS_ERR_CMD_IDX)

#define STOP_STOP                    (1u << 0)

#define SD_CLK_DIV_2                 0u
#define SD_CLK_DIV_4                 1u
#define SD_CLK_DIV_8                 (1u << 1)
#define SD_CLK_DIV_16                (1u << 2)
#define SD_CLK_DIV_32                (1u << 3)
#define SD_CLK_DIV_64                (1u << 4)
#define SD_CLK_DIV_128               (1u << 5)
#define SD_CLK_DIV_256               (1u << 6)
#define SD_CLK_DIV_512               (1u << 7)
#define SD_CLK_EN                    (1u << 8)
#define SD_CLK_PWR_SAVE              (1u << 9)

#define SD_OPTION_BUS_WIDTH1         (1u << 15)
#define SD_OPTION_UNK14              (1u << 14)
#define SD_OPTION_DEFAULT_TIMEOUT    (14u << 4)
#define SD_OPTION_DEFAULT_DETECT     9u
#define SD_OPTION_PROBE_4BIT          0x40E8u
#define SD_OPTION_4BIT               SD_OPTION_PROBE_4BIT
#define SD_OPTION_1BIT               (SD_OPTION_BUS_WIDTH1 | SD_OPTION_PROBE_4BIT)

#define OCR_BUSY                     (1u << 31)
#define OCR_CCS                      (1u << 30)
#define OCR_3V2_3V4                  0x00300000u
#define OCR_HCS                      (1u << 30)
#define SD_CMD8_PATTERN              0x000001AAu
#define SD_ACMD41_ARG_HC             (OCR_HCS | OCR_3V2_3V4)
#define SD_ACMD41_ARG_SC             (OCR_3V2_3V4)

#define SECTOR_SIZE_BYTES            512u
#define MULTI_WRITE_CHUNK_SECTORS    4u
#define MULTI_WRITE_LARGE8_SECTORS   8u
#define MULTI_WRITE_LARGE16_SECTORS  16u
#define MULTI_WRITE_LARGE32_SECTORS  32u
#define MULTI_WRITE_LARGE64_SECTORS  64u
#define FLAT_FAST3_SECTORS     8u
#define FLAT_FAST3_PROBE_AFTER_SUCCESSES 16u
#define WARMUP_TRANSFER_TRIGGER_SECTORS     3u
#define WARMUP_TRANSFER_SECTORS             1u
#define CTX2_SPLIT_PAIR_LIMIT               0u
#define WORDS_PER_SECTOR             (SECTOR_SIZE_BYTES / 4u)
#define HALFWORDS_PER_SECTOR         (SECTOR_SIZE_BYTES / 2u)

#define SDMMC_DEBUG_FLAG_PRESENT         (1u << 0)
#define SDMMC_DEBUG_FLAG_INITIALIZED     (1u << 1)
#define SDMMC_DEBUG_FLAG_HIGH_CAPACITY   (1u << 2)
#define SDMMC_DEBUG_FLAG_WRITE_PROTECTED (1u << 3)

#define WAIT_TIMEOUT_SHORT           0x00040000u
#define WAIT_TIMEOUT_MEDIUM          0x00400000u
#define WAIT_TIMEOUT_LONG            0x04000000u

#define DATA_END_DIAG_MAX_RECORDS    64u
#define DATA_END_DIAG_PHASE_PRE_DE   0x02u
#define DATA_END_DIAG_PHASE_POST_DE  0x03u
#define DATA_END_DIAG_PHASE_POST_BUSY 0x04u
#define DATA_END_DIAG_PHASE_POST_CMD 0x05u
#define DATA_END_DIAG_PHASE_POST_TXREQ_FIRST 0x06u
#define DATA_END_DIAG_PHASE_POST_FIFO_FIRST 0x07u
#define DATA_END_DIAG_PHASE_POST_TXREQ_LAST 0x08u
#define DATA_END_DIAG_PHASE_POST_FIFO_LAST 0x09u
#define DATA_END_DIAG_PHASE_POST_FIFO_LAST_BURST1 0x0Au
#define DATA_END_DIAG_PHASE_POST_FIFO_LAST_HALF 0x0Bu
#define DATA_END_DIAG_PHASE_POST_FIFO_LAST_FINAL 0x0Cu
#define DATA_END_DIAG_PHASE_POST_FIFO_LAST_HALF_PLUS8 0x0Du
#define DATA_END_DIAG_PHASE_POST_FIFO_LAST_HALF_PLUS32 0x0Eu
#define DATA_END_DIAG_PHASE_POST_FIFO_LAST_PRE_FINAL8 0x0Fu
#define DATA_END_DIAG_PHASE_POST_FIFO_LAST_AFTER_FINAL 0x10u
#define DATA_END_DIAG_PHASE_POST_FIFO_LAST_AFTER_FIRST 0x11u
#define DATA_END_DIAG_PHASE_POST_FIFO_LAST_PRE_LAST 0x12u
#define DATA_END_DIAG_PHASE_POST_FIFO_LAST_AFTER_TICKS 0x13u
#define DATA_END_DIAG_PHASE_POST_FIFO_LAST_BEFORE_FIRST 0x14u
#define DATA_END_DIAG_PHASE_POST_FIFO_LAST_POST_FIRST 0x15u
#define DATA_END_DIAG_PHASE_POST_FIFO_LAST_BEFORE_PRE_LAST 0x16u
#define DATA_END_DIAG_PHASE_POST_FIFO_LAST_AFTER_FINAL_RECHECK 0x17u
#define DATA_END_DIAG_PHASE_POST_FIFO_LAST_AFTER_TICKS_RECHECK 0x18u
#define DATA_END_DIAG_PHASE_POST_FIFO_LAST_BEFORE_FIRST_RECHECK 0x19u
#define DATA_END_DIAG_PHASE_POST_FIFO_LAST_AFTER_FIRST_RECHECK 0x1Au
#define DATA_END_DIAG_PHASE_POST_FIFO_LAST_BEFORE_T0 0x1Bu
#define DATA_END_DIAG_PHASE_POST_FIFO_LAST_AFTER_T0 0x1Cu
#define DATA_END_DIAG_PHASE_POST_FIFO_LAST_AFTER_T1 0x1Du
#define DATA_END_DIAG_PHASE_POST_FIFO_LAST_AFTER_T1_RECHECK 0x1Eu
#define DATA_END_DIAG_PHASE_TX_FAIL  0x81u
#define DATA_END_DIAG_PHASE_DE_FAIL  0x82u
#define DATA_END_DIAG_PHASE_BUSY_FAIL 0x83u

#define DATA_END_TRACE_MAX_RECORDS   96u
#define DATA_END_TRACE_SEQ_LIMIT     4u
#define DATA_END_TRACE_PHASE_START   0x10u
#define DATA_END_TRACE_PHASE_CHANGE  0x11u
#define DATA_END_TRACE_PHASE_HIT     0x12u
#define DATA_END_TRACE_PHASE_TIMEOUT 0x13u
#define DATA_END_TRACE_PHASE_ERROR   0x14u
#define DATA_END_TRACE_PHASE_DROP    0x15u
#define DATA_END_TRACE_PHASE_PRE_BUSY_WAIT 0x16u
#define DATA_END_TRACE_PHASE_PRE_START 0x17u
#define DATA_END_TRACE_PHASE_POST_START 0x18u
#define DATA_END_TRACE_PHASE_POST_BUSY_SNAP 0x19u
#define DATA_END_TRACE_PHASE_PRE_CMD_IDLE 0x1Au
#define DATA_END_TRACE_PHASE_POST_CMD_IDLE 0x1Bu
#define DATA_END_TRACE_PHASE_PRE_ACK 0x1Cu
#define DATA_END_TRACE_PHASE_POST_ACK 0x1Du
#define DATA_END_TRACE_PHASE_POST_RESTORE 0x1Eu
#define DATA_END_TRACE_PHASE_POST_CLEAR 0x1Fu
#define DATA_END_WAIT_DETAIL_MAX_RECORDS 32u
#define DATA_END_TRANSFER_CONTEXT_MAX_RECORDS 64u
#define WRITE_CALL_RECORD_MAX               96u
#define WRITE_STEP_RECORD_MAX               192u
#define TRY4_FAILURE_RECORD_MAX              8u
#define TRY3_SUCCESS_RECORD_MAX              1u

#define WRITE_STEP_PATH_TRY64               0x40u
#define WRITE_STEP_PATH_TRY32               0x20u
#define WRITE_STEP_PATH_TRY16               0x10u
#define WRITE_STEP_PATH_TRY8                0x08u
#define WRITE_STEP_PATH_TRY4                0x04u
#define WRITE_STEP_PATH_TRY3                0x03u
#define WRITE_STEP_PATH_TRY2                0x02u
#define WRITE_STEP_PATH_SINGLE              0x01u
#define WRITE_STEP_PATH_BOUNCE_SINGLE       0x81u
#define WRITE_STEP_PATH_WARMUP              0x90u
#define WRITE_STEP_PATH_FLAT3               0x91u
#define WRITE_CALL_FLAG_ALIGNED             (1u << 0)
#define WRITE_CALL_FLAG_MULTI_ENABLED       (1u << 1)

/* TMIO-like SD/MMC register view used by the 3DS SD host. Field offsets are
 * kept explicit so diagnostics can record the exact controller state.
 */
typedef struct tmio_regs_s
{
    vu16 sd_cmd;             /* 0x000 */
    vu16 sd_portsel;         /* 0x002 */
    vu32 sd_arg;             /* 0x004 */
    vu16 sd_stop;            /* 0x008 */
    vu16 sd_blockcount;      /* 0x00A */
    vu32 sd_resp[4];         /* 0x00C */
    vu32 sd_status;          /* 0x01C */
    vu32 sd_status_mask;     /* 0x020 */
    vu16 sd_clk_ctrl;        /* 0x024 */
    vu16 sd_blocklen;        /* 0x026 */
    vu16 sd_option;          /* 0x028 */
    uint8_t _pad_02A[2];
    vu32 sd_err_status;      /* 0x02C */
    vu16 sd_fifo16;          /* 0x030 */
    uint8_t _pad_032[0xD8 - 0x32];
    vu16 dma_ext_mode;       /* 0x0D8 */
    uint8_t _pad_0DA[6];
    vu16 soft_rst;           /* 0x0E0 */
    uint8_t _pad_0E2[0x0F6 - 0x0E2];
    vu16 ext_wrprot;         /* 0x0F6 */
    vu16 ext_cdet;           /* 0x0F8 */
    vu16 ext_cdet_dat3;      /* 0x0FA */
    vu16 ext_cdet_mask;      /* 0x0FC */
    vu16 ext_cdet_dat3_mask; /* 0x0FE */
    vu16 sd_fifo32_cnt;      /* 0x100 */
    uint8_t _pad_102[2];
    vu16 sd_blocklen32;      /* 0x104 */
    uint8_t _pad_106[2];
    vu16 sd_blockcount32;    /* 0x108 */
    uint8_t _pad_10A[2];
    vu32 sd_fifo32;          /* 0x10C */
} tmio_regs_t;

typedef struct sdmmc_state_s
{
    uint8_t initialized;
    uint8_t present;
    uint8_t high_capacity;
    uint8_t write_protected;
    uint16_t rca;
    uint16_t _reserved;
    uint32_t sector_count;
    uint32_t last_ocr;
    uint16_t command_classes;
    uint8_t high_speed;
    uint8_t multi_write_enabled;
    uint8_t multi_write_try3_state;
    uint8_t multi_write_try8_state;
    uint8_t multi_write_try16_state;
    uint8_t multi_write_try32_state;
    uint8_t multi_write_try64_state;
    uint8_t flat_fast3_write_state;
    uint8_t acmd23_state;
    uint8_t fifo32_write_state;
    uint8_t _pad_state;
    uint32_t last_status;
    uint32_t last_error;
} sdmmc_state_t;

typedef enum tmio_transfer_dir_e
{
    TMIO_TRANSFER_DIR_NONE = 0,
    TMIO_TRANSFER_DIR_READ = 1,
    TMIO_TRANSFER_DIR_WRITE = 2
} tmio_transfer_dir_t;

typedef struct tmio_transfer_s
{
    void *buffer;
    uint16_t block_len;
    uint16_t block_count;
    uint16_t cmd_index;
    uint16_t stop_flags;
    tmio_transfer_dir_t direction;
    uint8_t use_auto_cmd;
    uint8_t _reserved;
} tmio_transfer_t;

#define TMIO_TRANSFER_FLAG_FORCE_MULTI_BLOCK 0x01u
#define TMIO_TRANSFER_FLAG_PREFER_FIFO32     0x02u

static sdmmc_state_t g_sdmmc;
static uint32_t g_sector_bounce[WORDS_PER_SECTOR];
static uint32_t g_perf_mw_attempts;
static uint32_t g_perf_mw_successes;
static uint32_t g_perf_mw_failures;
static uint32_t g_perf_mw_ok_sectors;
static uint32_t g_perf_sw_sectors;
static uint32_t g_perf_last_mw_rc;
static uint32_t g_perf_flat_attempts;
static uint32_t g_perf_flat_successes;
static uint32_t g_perf_flat_failures;
static uint64_t g_perf_wait_tx_ticks;
static uint64_t g_perf_fifo_ticks;
static uint64_t g_perf_data_end_ticks;
static uint64_t g_perf_busy_ticks;
static fatfs_3ds_sdmmc_diag_record_t g_data_end_diag_records[DATA_END_DIAG_MAX_RECORDS];
static uint32_t g_data_end_diag_count;
static uint32_t g_data_end_diag_overflow;
static uint32_t g_data_end_diag_seq;
static uint32_t g_data_end_diag_active_seq;
static uint32_t g_data_end_diag_active_sector;
static uint32_t g_data_end_diag_active_count;
static uint8_t g_data_end_diag_active;
static uint32_t g_data_end_diag_fifo_block_index;
static uint32_t g_data_end_diag_fifo_block_written_halfwords;
static uint32_t g_data_end_diag_fifo_transfer_written_halfwords;
static uint32_t g_data_end_diag_fifo_block_halfwords;
static uint32_t g_data_end_diag_fifo_total_halfwords;
static fatfs_3ds_sdmmc_wait_trace_record_t g_data_end_wait_trace_records[DATA_END_TRACE_MAX_RECORDS];
static uint32_t g_data_end_wait_trace_count;
static uint32_t g_data_end_wait_trace_overflow;
static fatfs_3ds_sdmmc_data_end_wait_record_t g_data_end_wait_detail_records[DATA_END_WAIT_DETAIL_MAX_RECORDS];
static uint32_t g_data_end_wait_detail_count;
static uint32_t g_data_end_wait_detail_overflow;
static fatfs_3ds_sdmmc_transfer_context_record_t g_transfer_context_records[DATA_END_TRANSFER_CONTEXT_MAX_RECORDS];
static uint32_t g_transfer_context_count;
static uint32_t g_transfer_context_overflow;
static fatfs_3ds_sdmmc_write_call_record_t g_write_call_records[WRITE_CALL_RECORD_MAX];
static uint32_t g_write_call_count;
static uint32_t g_write_call_overflow;
static fatfs_3ds_sdmmc_write_step_record_t g_write_step_records[WRITE_STEP_RECORD_MAX];
static uint32_t g_write_step_count;
static uint32_t g_write_step_overflow;
static fatfs_3ds_sdmmc_try4_failure_record_t g_try4_failure_records[TRY4_FAILURE_RECORD_MAX];
static uint32_t g_try4_failure_count;
static uint32_t g_try4_failure_overflow;
static fatfs_3ds_sdmmc_try4_failure_record_t g_try3_success_records[TRY3_SUCCESS_RECORD_MAX];
static uint32_t g_try3_success_count;
static uint32_t g_try3_success_overflow;
static uint32_t g_write_call_seq;
static uint32_t g_user_write_seq;
static uint32_t g_user_write_offset_lo;
static uint32_t g_user_write_offset_hi;
static uint32_t g_user_write_requested_bytes;
static uint32_t g_try4_capture_call_seq;
static uint32_t g_try4_capture_remaining_before;
static fatfs_3ds_sdmmc_wait_summary_t g_wait_summary;
static fatfs_3ds_sdmmc_warmup_info_t g_warmup_info;

/* Diagnostic recorder for FatFs write calls. These records are empirical
 * performance data, not part of any public 3DS file format.
 */
#if DUMP3DS_ENABLE_SDMMC_DIAG
static uint32_t data_end_wait_trace_read_datactl32(tmio_regs_t *regs)
{
    return *(volatile const uint32_t *)((uintptr_t)regs + 0x100u);
}

static uint32_t data_end_wait_trace_status_stat0(uint32_t status)
{
    return status & 0x0000FFFFu;
}

static uint32_t data_end_wait_trace_status_stat1(uint32_t status)
{
    return (status >> 16) & 0x0000FFFFu;
}

static void wait_summary_add_polls(uint32_t *lo, uint32_t *hi, uint32_t polls_total)
{
    uint64_t total = (((uint64_t)(*hi)) << 32) | (uint64_t)(*lo);

    total += (uint64_t)polls_total;
    *lo = (uint32_t)(total & 0xFFFFFFFFull);
    *hi = (uint32_t)(total >> 32);
}
#endif

static void data_end_diag_reset(void)
{
    uint32_t i;

    g_data_end_diag_count = 0u;
    g_data_end_diag_overflow = 0u;
    g_data_end_diag_seq = 0u;
    g_data_end_diag_active_seq = 0u;
    g_data_end_diag_active_sector = 0u;
    g_data_end_diag_active_count = 0u;
    g_data_end_diag_active = 0u;
    g_data_end_diag_fifo_block_index = 0u;
    g_data_end_diag_fifo_block_written_halfwords = 0u;
    g_data_end_diag_fifo_transfer_written_halfwords = 0u;
    g_data_end_diag_fifo_block_halfwords = 0u;
    g_data_end_diag_fifo_total_halfwords = 0u;
    g_data_end_wait_trace_count = 0u;
    g_data_end_wait_trace_overflow = 0u;
    g_data_end_wait_detail_count = 0u;
    g_data_end_wait_detail_overflow = 0u;
    g_transfer_context_count = 0u;
    g_transfer_context_overflow = 0u;
    g_write_call_count = 0u;
    g_write_call_overflow = 0u;
    g_write_step_count = 0u;
    g_write_step_overflow = 0u;
    g_try4_failure_count = 0u;
    g_try4_failure_overflow = 0u;
    g_try3_success_count = 0u;
    g_try3_success_overflow = 0u;
    g_write_call_seq = 0u;
    g_user_write_seq = 0u;
    g_user_write_offset_lo = 0u;
    g_user_write_offset_hi = 0u;
    g_user_write_requested_bytes = 0u;
    g_try4_capture_call_seq = 0u;
    g_try4_capture_remaining_before = 0u;

    g_wait_summary.data_end_waits = 0u;
    g_wait_summary.data_end_total_polls_lo = 0u;
    g_wait_summary.data_end_total_polls_hi = 0u;
    g_wait_summary.data_end_max_polls = 0u;
    g_wait_summary.data_end_max_seq = 0u;
    g_wait_summary.data_end_max_sector = 0u;
    g_wait_summary.data_end_max_count = 0u;
    g_wait_summary.data_end_max_status = 0u;
    g_wait_summary.data_end_max_err_status = 0u;
    g_wait_summary.busy_waits = 0u;
    g_wait_summary.busy_total_polls_lo = 0u;
    g_wait_summary.busy_total_polls_hi = 0u;
    g_wait_summary.busy_max_polls = 0u;
    g_wait_summary.busy_max_seq = 0u;
    g_wait_summary.busy_max_sector = 0u;
    g_wait_summary.busy_max_count = 0u;
    g_wait_summary.busy_max_status = 0u;
    g_wait_summary.busy_max_err_status = 0u;

    g_warmup_info.enabled = 0u;
    g_warmup_info.attempted = 0u;
    g_warmup_info.completed = 0u;
    g_warmup_info.seq = 0u;
    g_warmup_info.sector = 0u;
    g_warmup_info.count = 0u;
    g_warmup_info.rc = 0u;
    g_warmup_info.status = 0u;
    g_warmup_info.err_status = 0u;

#if DUMP3DS_ENABLE_SDMMC_DIAG
    for (i = 0u; i < DATA_END_DIAG_MAX_RECORDS; ++i) {
        fatfs_3ds_sdmmc_diag_record_t *rec = &g_data_end_diag_records[i];

        rec->seq = 0u;
        rec->phase = 0u;
        rec->rc = 0u;
        rec->sector = 0u;
        rec->count = 0u;
        rec->cmd = 0u;
        rec->arg = 0u;
        rec->status = 0u;
        rec->err_status = 0u;
        rec->clk_ctrl = 0u;
        rec->option = 0u;
        rec->stop = 0u;
        rec->blocklen = 0u;
        rec->blockcount = 0u;
        rec->blocklen32 = 0u;
        rec->blockcount32 = 0u;
        rec->dma_ext_mode = 0u;
        rec->fifo32_cnt = 0u;
        rec->fifo_block_index = 0u;
        rec->fifo_block_written_halfwords = 0u;
        rec->fifo_transfer_written_halfwords = 0u;
        rec->fifo_block_halfwords = 0u;
        rec->fifo_total_halfwords = 0u;
    }

    for (i = 0u; i < DATA_END_TRACE_MAX_RECORDS; ++i) {
        fatfs_3ds_sdmmc_wait_trace_record_t *rec = &g_data_end_wait_trace_records[i];

        rec->seq = 0u;
        rec->phase = 0u;
        rec->rc = 0u;
        rec->polls_delta = 0u;
        rec->polls_total = 0u;
        rec->status = 0u;
        rec->prev_status = 0u;
        rec->err_status = 0u;
        rec->datactl32 = 0u;
        rec->stat0 = 0u;
        rec->stat1 = 0u;
    }

    for (i = 0u; i < DATA_END_WAIT_DETAIL_MAX_RECORDS; ++i) {
        fatfs_3ds_sdmmc_data_end_wait_record_t *rec = &g_data_end_wait_detail_records[i];

        rec->seq = 0u;
        rec->sector = 0u;
        rec->count = 0u;
        rec->polls = 0u;
        rec->status = 0u;
        rec->err_status = 0u;
    }

    for (i = 0u; i < DATA_END_TRANSFER_CONTEXT_MAX_RECORDS; ++i) {
        fatfs_3ds_sdmmc_transfer_context_record_t *rec = &g_transfer_context_records[i];

        rec->seq = 0u;
        rec->sector = 0u;
        rec->count = 0u;
    }

    for (i = 0u; i < WRITE_CALL_RECORD_MAX; ++i) {
        fatfs_3ds_sdmmc_write_call_record_t *rec = &g_write_call_records[i];

        rec->call_seq = 0u;
        rec->user_write_seq = 0u;
        rec->file_offset_lo = 0u;
        rec->file_offset_hi = 0u;
        rec->requested_bytes = 0u;
        rec->sector = 0u;
        rec->count = 0u;
        rec->flags = 0u;
        rec->result_rc = 0u;
    }

    for (i = 0u; i < WRITE_STEP_RECORD_MAX; ++i) {
        fatfs_3ds_sdmmc_write_step_record_t *rec = &g_write_step_records[i];

        rec->call_seq = 0u;
        rec->user_write_seq = 0u;
        rec->sector = 0u;
        rec->remaining_before = 0u;
        rec->attempt_count = 0u;
        rec->path = 0u;
        rec->rc = 0u;
    }

    for (i = 0u; i < TRY4_FAILURE_RECORD_MAX; ++i) {
        fatfs_3ds_sdmmc_try4_failure_record_t *rec = &g_try4_failure_records[i];

        rec->diag_seq = 0u;
        rec->call_seq = 0u;
        rec->user_write_seq = 0u;
        rec->sector = 0u;
        rec->remaining_before = 0u;
        rec->attempt_count = 0u;
        rec->rc = 0u;
        rec->status = 0u;
        rec->err_status = 0u;
        rec->stat0 = 0u;
        rec->stat1 = 0u;
        rec->datactl32 = 0u;
        rec->cmd = 0u;
        rec->arg = 0u;
        rec->option = 0u;
        rec->stop = 0u;
        rec->blocklen = 0u;
        rec->blockcount = 0u;
        rec->blocklen32 = 0u;
        rec->blockcount32 = 0u;
        rec->fifo32_cnt = 0u;
        rec->resp0 = 0u;
        rec->resp1 = 0u;
        rec->resp2 = 0u;
        rec->resp3 = 0u;
    }

    for (i = 0u; i < TRY3_SUCCESS_RECORD_MAX; ++i)
        g_try3_success_records[i] = g_try4_failure_records[0];
#else
    (void)i;
#endif
}

#if DUMP3DS_ENABLE_SDMMC_DIAG
static void data_end_transfer_context_record(uint32_t seq, uint32_t sector, uint32_t count)
{
    fatfs_3ds_sdmmc_transfer_context_record_t *rec;

    if (g_transfer_context_count >= DATA_END_TRANSFER_CONTEXT_MAX_RECORDS) {
        ++g_transfer_context_overflow;
        return;
    }

    rec = &g_transfer_context_records[g_transfer_context_count++];
    rec->seq = seq;
    rec->sector = sector;
    rec->count = count;
}
#endif

static int write_call_record_begin(uint32_t sector, uint32_t count, uint32_t flags, uint32_t *out_call_seq)
{
#if DUMP3DS_ENABLE_SDMMC_DIAG
    fatfs_3ds_sdmmc_write_call_record_t *rec;
    uint32_t call_seq;
    uint32_t index;

    ++g_write_call_seq;
    call_seq = g_write_call_seq;

    if (out_call_seq != NULL)
        *out_call_seq = call_seq;

    if (g_write_call_count >= WRITE_CALL_RECORD_MAX) {
        ++g_write_call_overflow;
        return -1;
    }

    index = g_write_call_count++;
    rec = &g_write_call_records[index];
    rec->call_seq = call_seq;
    rec->user_write_seq = g_user_write_seq;
    rec->file_offset_lo = g_user_write_offset_lo;
    rec->file_offset_hi = g_user_write_offset_hi;
    rec->requested_bytes = g_user_write_requested_bytes;
    rec->sector = sector;
    rec->count = count;
    rec->flags = flags;
    rec->result_rc = 0xFFFFFFFFu;
    return (int)index;
#else
    (void)sector;
    (void)count;
    (void)flags;
    if (out_call_seq != NULL)
        *out_call_seq = 0u;
    return -1;
#endif
}

static void write_call_record_finish(int record_index, int rc)
{
#if DUMP3DS_ENABLE_SDMMC_DIAG
    if (record_index >= 0 && (uint32_t)record_index < g_write_call_count)
        g_write_call_records[(uint32_t)record_index].result_rc = (uint32_t)rc;
#else
    (void)record_index;
    (void)rc;
#endif
}

static void write_step_record(uint32_t call_seq, uint32_t sector, uint32_t remaining_before, uint32_t attempt_count, uint32_t path, int rc)
{
#if DUMP3DS_ENABLE_SDMMC_DIAG
    fatfs_3ds_sdmmc_write_step_record_t *rec;

    if (g_write_step_count >= WRITE_STEP_RECORD_MAX) {
        ++g_write_step_overflow;
        return;
    }

    rec = &g_write_step_records[g_write_step_count++];
    rec->call_seq = call_seq;
    rec->user_write_seq = g_user_write_seq;
    rec->sector = sector;
    rec->remaining_before = remaining_before;
    rec->attempt_count = attempt_count;
    rec->path = path;
    rec->rc = (uint32_t)rc;
#else
    (void)call_seq;
    (void)sector;
    (void)remaining_before;
    (void)attempt_count;
    (void)path;
    (void)rc;
#endif
}

#if DUMP3DS_ENABLE_SDMMC_DIAG
static void try_record_capture(fatfs_3ds_sdmmc_try4_failure_record_t *rec,
                               tmio_regs_t *regs,
                               const uint32_t resp[4],
                               uint32_t call_seq,
                               uint32_t sector,
                               uint32_t remaining_before,
                               uint32_t attempt_count,
                               int rc)
{
    uint32_t status = 0u;

    rec->diag_seq = g_data_end_diag_active_seq;
    rec->call_seq = call_seq;
    rec->user_write_seq = g_user_write_seq;
    rec->sector = sector;
    rec->remaining_before = remaining_before;
    rec->attempt_count = attempt_count;
    rec->rc = (uint32_t)rc;

    if (regs != NULL) {
        status = regs->sd_status;
        rec->status = status;
        rec->err_status = regs->sd_err_status;
        rec->stat0 = data_end_wait_trace_status_stat0(status);
        rec->stat1 = data_end_wait_trace_status_stat1(status);
        rec->datactl32 = data_end_wait_trace_read_datactl32(regs);
        rec->cmd = regs->sd_cmd;
        rec->arg = regs->sd_arg;
        rec->option = regs->sd_option;
        rec->stop = regs->sd_stop;
        rec->blocklen = regs->sd_blocklen;
        rec->blockcount = regs->sd_blockcount;
        rec->blocklen32 = regs->sd_blocklen32;
        rec->blockcount32 = regs->sd_blockcount32;
        rec->fifo32_cnt = regs->sd_fifo32_cnt;
    } else {
        rec->status = 0u;
        rec->err_status = 0u;
        rec->stat0 = 0u;
        rec->stat1 = 0u;
        rec->datactl32 = 0u;
        rec->cmd = 0u;
        rec->arg = 0u;
        rec->option = 0u;
        rec->stop = 0u;
        rec->blocklen = 0u;
        rec->blockcount = 0u;
        rec->blocklen32 = 0u;
        rec->blockcount32 = 0u;
        rec->fifo32_cnt = 0u;
    }

    rec->resp0 = (resp != NULL) ? resp[0] : 0u;
    rec->resp1 = (resp != NULL) ? resp[1] : 0u;
    rec->resp2 = (resp != NULL) ? resp[2] : 0u;
    rec->resp3 = (resp != NULL) ? resp[3] : 0u;
}
#endif

static void try4_failure_record_capture(tmio_regs_t *regs,
                                        const uint32_t resp[4],
                                        uint32_t call_seq,
                                        uint32_t sector,
                                        uint32_t remaining_before,
                                        uint32_t attempt_count,
                                        int rc)
{
#if DUMP3DS_ENABLE_SDMMC_DIAG
    if (g_try4_failure_count >= TRY4_FAILURE_RECORD_MAX) {
        ++g_try4_failure_overflow;
        return;
    }

    try_record_capture(&g_try4_failure_records[g_try4_failure_count++],
                       regs,
                       resp,
                       call_seq,
                       sector,
                       remaining_before,
                       attempt_count,
                       rc);
#else
    (void)regs;
    (void)resp;
    (void)call_seq;
    (void)sector;
    (void)remaining_before;
    (void)attempt_count;
    (void)rc;
#endif
}

static void try3_success_record_capture(tmio_regs_t *regs,
                                        const uint32_t resp[4],
                                        uint32_t call_seq,
                                        uint32_t sector,
                                        uint32_t remaining_before,
                                        uint32_t attempt_count,
                                        int rc)
{
#if DUMP3DS_ENABLE_SDMMC_DIAG
    if (g_try3_success_count >= TRY3_SUCCESS_RECORD_MAX) {
        ++g_try3_success_overflow;
        return;
    }

    try_record_capture(&g_try3_success_records[g_try3_success_count++],
                       regs,
                       resp,
                       call_seq,
                       sector,
                       remaining_before,
                       attempt_count,
                       rc);
#else
    (void)regs;
    (void)resp;
    (void)call_seq;
    (void)sector;
    (void)remaining_before;
    (void)attempt_count;
    (void)rc;
#endif
}

static void data_end_diag_begin_with_seq(uint32_t seq, uint32_t sector, uint32_t count)
{
#if DUMP3DS_ENABLE_SDMMC_DIAG
    if (seq == 0u)
        seq = ++g_data_end_diag_seq;
    else if (seq > g_data_end_diag_seq)
        g_data_end_diag_seq = seq;

    g_data_end_diag_active_seq = seq;
    g_data_end_diag_active_sector = sector;
    g_data_end_diag_active_count = count;
    g_data_end_diag_active = 1u;
    g_data_end_diag_fifo_block_index = 0u;
    g_data_end_diag_fifo_block_written_halfwords = 0u;
    g_data_end_diag_fifo_transfer_written_halfwords = 0u;
    g_data_end_diag_fifo_block_halfwords = 0u;
    g_data_end_diag_fifo_total_halfwords = 0u;
    data_end_transfer_context_record(seq, sector, count);
#else
    (void)seq;
    (void)sector;
    (void)count;
#endif
}

static void data_end_diag_begin(uint32_t sector, uint32_t count)
{
#if DUMP3DS_ENABLE_SDMMC_DIAG
    data_end_diag_begin_with_seq(g_data_end_diag_seq + 1u, sector, count);
#else
    (void)sector;
    (void)count;
#endif
}

static void data_end_diag_end(void)
{
#if DUMP3DS_ENABLE_SDMMC_DIAG
    g_data_end_diag_active = 0u;
    g_data_end_diag_active_seq = 0u;
    g_data_end_diag_active_sector = 0u;
    g_data_end_diag_active_count = 0u;
#endif
}

static void data_end_diag_set_fifo_progress(uint32_t block_index, uint32_t block_written_halfwords, uint32_t transfer_written_halfwords, uint32_t block_halfwords, uint32_t total_halfwords)
{
#if DUMP3DS_ENABLE_SDMMC_DIAG
    g_data_end_diag_fifo_block_index = block_index;
    g_data_end_diag_fifo_block_written_halfwords = block_written_halfwords;
    g_data_end_diag_fifo_transfer_written_halfwords = transfer_written_halfwords;
    g_data_end_diag_fifo_block_halfwords = block_halfwords;
    g_data_end_diag_fifo_total_halfwords = total_halfwords;
#else
    (void)block_index;
    (void)block_written_halfwords;
    (void)transfer_written_halfwords;
    (void)block_halfwords;
    (void)total_halfwords;
#endif
}

static void data_end_diag_capture(tmio_regs_t *regs, uint32_t phase, int rc)
{
#if DUMP3DS_ENABLE_SDMMC_DIAG
    fatfs_3ds_sdmmc_diag_record_t *rec;

    if (!g_data_end_diag_active)
        return;

    if (g_data_end_diag_count >= DATA_END_DIAG_MAX_RECORDS) {
        ++g_data_end_diag_overflow;
        return;
    }

    rec = &g_data_end_diag_records[g_data_end_diag_count++];
    rec->seq = g_data_end_diag_active_seq;
    rec->phase = phase;
    rec->rc = (uint32_t)rc;
    rec->sector = g_data_end_diag_active_sector;
    rec->count = g_data_end_diag_active_count;

    if (regs != NULL) {
        rec->cmd = regs->sd_cmd;
        rec->arg = regs->sd_arg;
        rec->status = regs->sd_status;
        rec->err_status = regs->sd_err_status;
        rec->clk_ctrl = regs->sd_clk_ctrl;
        rec->option = regs->sd_option;
        rec->stop = regs->sd_stop;
        rec->blocklen = regs->sd_blocklen;
        rec->blockcount = regs->sd_blockcount;
        rec->blocklen32 = regs->sd_blocklen32;
        rec->blockcount32 = regs->sd_blockcount32;
        rec->dma_ext_mode = regs->dma_ext_mode;
        rec->fifo32_cnt = regs->sd_fifo32_cnt;
    } else {
        rec->cmd = 0u;
        rec->arg = 0u;
        rec->status = 0u;
        rec->err_status = 0u;
        rec->clk_ctrl = 0u;
        rec->option = 0u;
        rec->stop = 0u;
        rec->blocklen = 0u;
        rec->blockcount = 0u;
        rec->blocklen32 = 0u;
        rec->blockcount32 = 0u;
        rec->dma_ext_mode = 0u;
        rec->fifo32_cnt = 0u;
    }

    rec->fifo_block_index = g_data_end_diag_fifo_block_index;
    rec->fifo_block_written_halfwords = g_data_end_diag_fifo_block_written_halfwords;
    rec->fifo_transfer_written_halfwords = g_data_end_diag_fifo_transfer_written_halfwords;
    rec->fifo_block_halfwords = g_data_end_diag_fifo_block_halfwords;
    rec->fifo_total_halfwords = g_data_end_diag_fifo_total_halfwords;
#else
    (void)regs;
    (void)phase;
    (void)rc;
#endif
}

static int data_end_wait_trace_enabled(void)
{
#if DUMP3DS_ENABLE_SDMMC_DIAG
    return (g_data_end_diag_active && g_data_end_diag_active_seq <= DATA_END_TRACE_SEQ_LIMIT) ? 1 : 0;
#else
    return 0;
#endif
}

static void data_end_wait_trace_record(tmio_regs_t *regs, uint32_t phase, int rc, uint32_t polls_delta, uint32_t polls_total, uint32_t status, uint32_t prev_status, uint32_t err_status)
{
#if DUMP3DS_ENABLE_SDMMC_DIAG
    fatfs_3ds_sdmmc_wait_trace_record_t *rec;

    if (!g_data_end_diag_active)
        return;

    if (g_data_end_wait_trace_count >= DATA_END_TRACE_MAX_RECORDS) {
        ++g_data_end_wait_trace_overflow;
        return;
    }

    rec = &g_data_end_wait_trace_records[g_data_end_wait_trace_count++];
    rec->seq = g_data_end_diag_active_seq;
    rec->phase = phase;
    rec->rc = (uint32_t)rc;
    rec->polls_delta = polls_delta;
    rec->polls_total = polls_total;
    rec->status = status;
    rec->prev_status = prev_status;
    rec->err_status = err_status;
    rec->datactl32 = (regs != NULL) ? data_end_wait_trace_read_datactl32(regs) : 0u;
    rec->stat0 = data_end_wait_trace_status_stat0(status);
    rec->stat1 = data_end_wait_trace_status_stat1(status);
#else
    (void)regs;
    (void)phase;
    (void)rc;
    (void)polls_delta;
    (void)polls_total;
    (void)status;
    (void)prev_status;
    (void)err_status;
#endif
}

static void data_end_wait_trace_snapshot(tmio_regs_t *regs, uint32_t phase, uint32_t polls_total)
{
#if DUMP3DS_ENABLE_SDMMC_DIAG
    uint32_t status;
    uint32_t err_status;

    if (regs == NULL)
        return;

    status = regs->sd_status;
    err_status = regs->sd_err_status;
    data_end_wait_trace_record(regs, phase, 0, 0u, polls_total, status, status, err_status);
#else
    (void)regs;
    (void)phase;
    (void)polls_total;
#endif
}

#if DUMP3DS_ENABLE_SDMMC_DIAG
static void data_end_wait_detail_record(uint32_t polls_total, uint32_t status, uint32_t err_status)
{
    fatfs_3ds_sdmmc_data_end_wait_record_t *rec;

    if (!g_data_end_diag_active)
        return;

    if (g_data_end_wait_detail_count >= DATA_END_WAIT_DETAIL_MAX_RECORDS) {
        ++g_data_end_wait_detail_overflow;
        return;
    }

    rec = &g_data_end_wait_detail_records[g_data_end_wait_detail_count++];
    rec->seq = g_data_end_diag_active_seq;
    rec->sector = g_data_end_diag_active_sector;
    rec->count = g_data_end_diag_active_count;
    rec->polls = polls_total;
    rec->status = status;
    rec->err_status = err_status;
}
#endif

static void data_end_wait_summary_record(uint32_t polls_total, uint32_t status, uint32_t err_status)
{
#if DUMP3DS_ENABLE_SDMMC_DIAG
    ++g_wait_summary.data_end_waits;
    wait_summary_add_polls(&g_wait_summary.data_end_total_polls_lo,
                           &g_wait_summary.data_end_total_polls_hi,
                           polls_total);

    if (polls_total > g_wait_summary.data_end_max_polls) {
        g_wait_summary.data_end_max_polls = polls_total;
        g_wait_summary.data_end_max_seq = g_data_end_diag_active_seq;
        g_wait_summary.data_end_max_sector = g_data_end_diag_active_sector;
        g_wait_summary.data_end_max_count = g_data_end_diag_active_count;
        g_wait_summary.data_end_max_status = status;
        g_wait_summary.data_end_max_err_status = err_status;
    }

    data_end_wait_detail_record(polls_total, status, err_status);
#else
    (void)polls_total;
    (void)status;
    (void)err_status;
#endif
}

static void busy_wait_summary_record(uint32_t polls_total, uint32_t status, uint32_t err_status)
{
#if DUMP3DS_ENABLE_SDMMC_DIAG
    ++g_wait_summary.busy_waits;
    wait_summary_add_polls(&g_wait_summary.busy_total_polls_lo,
                           &g_wait_summary.busy_total_polls_hi,
                           polls_total);

    if (polls_total > g_wait_summary.busy_max_polls) {
        g_wait_summary.busy_max_polls = polls_total;
        g_wait_summary.busy_max_seq = g_data_end_diag_active_seq;
        g_wait_summary.busy_max_sector = g_data_end_diag_active_sector;
        g_wait_summary.busy_max_count = g_data_end_diag_active_count;
        g_wait_summary.busy_max_status = status;
        g_wait_summary.busy_max_err_status = err_status;
    }
#else
    (void)polls_total;
    (void)status;
    (void)err_status;
#endif
}

static inline tmio_regs_t *sdmmc_regs(void)
{
    return (tmio_regs_t*)SDMMC1_BASE;
}

static void spin_delay(volatile uint32_t count)
{
    while (count--) {
        __asm__ volatile ("" ::: "memory");
    }
}

static void copy_bytes(void *dst, const void *src, uint32_t size)
{
    uint8_t *d = (uint8_t*)dst;
    const uint8_t *s = (const uint8_t*)src;
    uint32_t i;

    for (i = 0; i < size; ++i)
        d[i] = s[i];
}

static int is_halfword_aligned_ptr(const void *ptr)
{
    return ((((uintptr_t)ptr) & 1u) == 0u) ? 1 : 0;
}

static int is_word_aligned_ptr(const void *ptr)
{
    return ((((uintptr_t)ptr) & 3u) == 0u) ? 1 : 0;
}

static uint64_t perf_now_ticks(void)
{
    uint16_t t0;
    uint16_t t1a;
    uint16_t t1b;
    uint16_t t2a;
    uint16_t t2b;
    uint16_t t3a;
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

    return (((uint64_t)t3a) << 48) | (((uint64_t)t2a) << 32) | (((uint64_t)t1a) << 16) | (uint64_t)t0;
}

static uint64_t perf_ticks_to_ms(uint64_t ticks)
{
    return ticks / TIMER_TICKS_PER_MS;
}

static void ack_status(tmio_regs_t *regs, uint32_t bits)
{
    regs->sd_status = ~bits;
}

static void clear_pending_status(tmio_regs_t *regs)
{
    ack_status(regs, STATUS_RESP_END |
                     STATUS_DATA_END |
                     STATUS_INSERT |
                     STATUS_REMOVE |
                     STATUS_MASK_ERR);
}

static int wait_cmd_idle(tmio_regs_t *regs, uint32_t timeout)
{
    while (timeout--) {
        uint32_t st = regs->sd_status;

        if ((st & STATUS_CMD_BUSY) == 0u)
            return 0;
    }

    g_sdmmc.last_status = regs->sd_status;
    g_sdmmc.last_error = regs->sd_err_status;
    return -1;
}

static int wait_status_any(tmio_regs_t *regs, uint32_t bits, uint32_t timeout)
{
    if (bits == STATUS_DATA_END && data_end_wait_trace_enabled()) {
        uint32_t polls_total = 0u;
        uint32_t last_event_poll = 0u;
        uint32_t prev_status = regs->sd_status;
        uint32_t last_status = prev_status;
        int started = 0;

        data_end_wait_trace_snapshot(regs, DATA_END_TRACE_PHASE_PRE_START, polls_total);

        while (timeout--) {
            uint32_t st = regs->sd_status;
            uint32_t err = regs->sd_err_status;
            ++polls_total;

            if (((prev_status & 0x20000000u) != 0u) && ((st & 0x20000000u) == 0u))
                data_end_wait_trace_record(regs, DATA_END_TRACE_PHASE_DROP, 0, 0u, polls_total, st, prev_status, err);

            if (!started) {
                started = 1;
                data_end_wait_trace_record(regs, DATA_END_TRACE_PHASE_START, 0, polls_total, polls_total, st, prev_status, err);
                data_end_wait_trace_snapshot(regs, DATA_END_TRACE_PHASE_POST_START, polls_total);
                last_event_poll = polls_total;
                last_status = st;
            } else if (st != last_status) {
                data_end_wait_trace_record(regs, DATA_END_TRACE_PHASE_CHANGE, 0, polls_total - last_event_poll, polls_total, st, last_status, err);
                last_event_poll = polls_total;
                last_status = st;
            }

            if (st & STATUS_MASK_ERR) {
                data_end_wait_trace_record(regs, DATA_END_TRACE_PHASE_ERROR, -2, polls_total - last_event_poll, polls_total, st, last_status, err);
                data_end_wait_summary_record(polls_total, st, err);
                g_sdmmc.last_status = st;
                g_sdmmc.last_error = err;
                return -2;
            }

            if (st & bits) {
                data_end_wait_trace_record(regs, DATA_END_TRACE_PHASE_HIT, 0, polls_total - last_event_poll, polls_total, st, last_status, err);
                data_end_wait_summary_record(polls_total, st, err);
                g_sdmmc.last_status = st;
                g_sdmmc.last_error = err;
                return 0;
            }

            prev_status = st;
        }

        data_end_wait_trace_record(regs, DATA_END_TRACE_PHASE_TIMEOUT, -3, polls_total - last_event_poll, polls_total, regs->sd_status, last_status, regs->sd_err_status);
        data_end_wait_summary_record(polls_total, regs->sd_status, regs->sd_err_status);
        g_sdmmc.last_status = regs->sd_status;
        g_sdmmc.last_error = regs->sd_err_status;
        return -3;
    }

    while (timeout--) {
        uint32_t st = regs->sd_status;

        if (st & STATUS_MASK_ERR) {
            g_sdmmc.last_status = st;
            g_sdmmc.last_error = regs->sd_err_status;
            return -2;
        }

        if (st & bits) {
            g_sdmmc.last_status = st;
            return 0;
        }
    }

    g_sdmmc.last_status = regs->sd_status;
    g_sdmmc.last_error = regs->sd_err_status;
    return -3;
}

static int wait_tx_req_fast(tmio_regs_t *regs)
{
    uint32_t timeout = WAIT_TIMEOUT_MEDIUM;

    while (timeout--) {
        uint32_t st = regs->sd_status;

        if (st & STATUS_MASK_ERR) {
            g_sdmmc.last_status = st;
            g_sdmmc.last_error = regs->sd_err_status;
            return -2;
        }

        if (st & STATUS_TX_REQ) {
            g_sdmmc.last_status = st;
            return 0;
        }
    }

    g_sdmmc.last_status = regs->sd_status;
    g_sdmmc.last_error = regs->sd_err_status;
    return -3;
}

static int wait_card_not_busy(tmio_regs_t *regs, uint32_t timeout)
{
    uint32_t polls_total = 0u;

    while (timeout--) {
        uint32_t st = regs->sd_status;
        uint32_t err = regs->sd_err_status;
        ++polls_total;

        if (st & STATUS_MASK_ERR) {
            busy_wait_summary_record(polls_total, st, err);
            g_sdmmc.last_status = st;
            g_sdmmc.last_error = err;
            return -4;
        }

        if (st & STATUS_SD_BUSY) {
            busy_wait_summary_record(polls_total, st, err);
            g_sdmmc.last_status = st;
            g_sdmmc.last_error = err;
            return 0;
        }
    }

    busy_wait_summary_record(polls_total, regs->sd_status, regs->sd_err_status);
    g_sdmmc.last_status = regs->sd_status;
    g_sdmmc.last_error = regs->sd_err_status;
    return -5;
}

static void set_clock(tmio_regs_t *regs, uint16_t div, int power_save)
{
    uint16_t value;

    regs->sd_clk_ctrl = 0u;
    spin_delay(4096);

    value = (uint16_t)(div | SD_CLK_EN);
    if (power_save)
        value |= SD_CLK_PWR_SAVE;

    regs->sd_clk_ctrl = value;
    spin_delay(4096);
}

static void set_bus_width(tmio_regs_t *regs, uint32_t width)
{
    regs->sd_option = (width == 4u) ? SD_OPTION_4BIT : SD_OPTION_1BIT;
}

static void tmio_prepare_transfer(tmio_regs_t *regs, const tmio_transfer_t *xfer)
{
    uint16_t block_len = (xfer != NULL) ? xfer->block_len : (uint16_t)SECTOR_SIZE_BYTES;
    uint16_t block_count = (xfer != NULL) ? xfer->block_count : 0u;
    uint16_t stop_flags = (xfer != NULL) ? xfer->stop_flags : 0u;

    regs->sd_stop = stop_flags;
    regs->sd_blocklen = block_len;
    regs->sd_blockcount = block_count;
    regs->sd_blocklen32 = block_len;
    regs->sd_blockcount32 = block_count;
    clear_pending_status(regs);
}

static uint16_t tmio_make_data_command(const tmio_transfer_t *xfer)
{
    uint16_t cmd;

    if (xfer == NULL)
        return 0u;

    cmd = xfer->cmd_index;
    if (xfer->direction == TMIO_TRANSFER_DIR_READ)
        cmd = (uint16_t)(cmd | CMD_RESP_R1 | CMD_DATA_EN | CMD_DATA_READ);
    else if (xfer->direction == TMIO_TRANSFER_DIR_WRITE)
        cmd = (uint16_t)(cmd | CMD_RESP_R1 | CMD_DATA_EN | CMD_DATA_WRITE);
    else
        cmd = (uint16_t)(cmd | CMD_RESP_R1);

    if (xfer->use_auto_cmd &&
        (xfer->block_count > 1u || (xfer->_reserved & TMIO_TRANSFER_FLAG_FORCE_MULTI_BLOCK) != 0u))
        cmd = (uint16_t)(cmd | CMD_MULTI_BLOCK);

    return cmd;
}

static int issue_command(tmio_regs_t *regs, uint16_t cmd, uint32_t arg, uint32_t out_resp[4]);
static int send_app_command(tmio_regs_t *regs, uint16_t acmd, uint32_t arg, uint32_t out_resp[4]);
static void set_clock(tmio_regs_t *regs, uint16_t div, int power_save);

static void copy_response(tmio_regs_t *regs, uint32_t out_resp[4])
{
    uint32_t i;

    if (out_resp == NULL)
        return;

    for (i = 0; i < 4u; ++i)
        out_resp[i] = regs->sd_resp[i];
}

static int tmio_issue_transfer_command(tmio_regs_t *regs, const tmio_transfer_t *xfer, uint32_t arg, uint32_t out_resp[4])
{
    if (xfer == NULL)
        return -80;

    return issue_command(regs, tmio_make_data_command(xfer), arg, out_resp);
}

static int tmio_transfer_read16(tmio_regs_t *regs, const tmio_transfer_t *xfer)
{
    uint16_t *dst16 = (uint16_t*)xfer->buffer;
    uint32_t total_halfwords;
    uint32_t i;
    int rc;

    if (xfer == NULL || xfer->buffer == NULL || xfer->block_len == 0u || xfer->block_count == 0u)
        return -81;

    total_halfwords = ((uint32_t)xfer->block_len * (uint32_t)xfer->block_count) >> 1;

    rc = wait_status_any(regs, STATUS_RX_RDY, WAIT_TIMEOUT_LONG);
    if (rc != 0)
        return rc;

    for (i = 0; i < total_halfwords; ++i)
        dst16[i] = regs->sd_fifo16;

    data_end_diag_capture(regs, DATA_END_DIAG_PHASE_PRE_DE, 0);
    rc = wait_status_any(regs, STATUS_DATA_END, WAIT_TIMEOUT_LONG);
    if (rc != 0) {
        data_end_diag_capture(regs, DATA_END_DIAG_PHASE_DE_FAIL, rc);
        return rc;
    }
    data_end_diag_capture(regs, DATA_END_DIAG_PHASE_POST_DE, 0);

    if (g_data_end_diag_active && g_data_end_diag_active_seq == 0u) {
        data_end_wait_trace_snapshot(regs, DATA_END_TRACE_PHASE_PRE_BUSY_WAIT, 0u);
        rc = wait_card_not_busy(regs, WAIT_TIMEOUT_LONG);
        if (rc != 0) {
            data_end_diag_capture(regs, DATA_END_DIAG_PHASE_BUSY_FAIL, rc);
            return rc;
        }
        data_end_diag_capture(regs, DATA_END_DIAG_PHASE_POST_BUSY, 0);
        data_end_wait_trace_snapshot(regs, DATA_END_TRACE_PHASE_POST_BUSY_SNAP, 0u);
    }

    data_end_wait_trace_snapshot(regs, DATA_END_TRACE_PHASE_PRE_ACK, 0u);
    ack_status(regs, STATUS_DATA_END | STATUS_RX_RDY);
    data_end_wait_trace_snapshot(regs, DATA_END_TRACE_PHASE_POST_ACK, 0u);
    return 0;
}

static int tmio_transfer_write16(tmio_regs_t *regs, const tmio_transfer_t *xfer)
{
    const uint8_t *src8 = (const uint8_t*)xfer->buffer;
    const uint8_t *blk_src8;
    volatile uint16_t *fifo16;
    uint32_t blk;
    uint32_t total_blocks;
    uint32_t block_halfwords;
    uint32_t total_halfwords;
    uint64_t t0;
    int rc;

    if (xfer == NULL || xfer->buffer == NULL || xfer->block_len == 0u || xfer->block_count == 0u)
        return -82;

    fifo16 = &regs->sd_fifo16;
    blk_src8 = src8;
    total_blocks = (uint32_t)xfer->block_count;
    block_halfwords = (uint32_t)xfer->block_len >> 1;
    total_halfwords = total_blocks * block_halfwords;

    for (blk = 0u; blk < total_blocks; ++blk) {
        const uint16_t *src16 = (const uint16_t*)(const void*)blk_src8;
        uint32_t halfwords = block_halfwords;
        uint32_t written_halfwords = 0u;
        uint32_t half_mark = (block_halfwords >= 2u) ? (block_halfwords >> 1) : 1u;
        uint32_t is_last_block = ((blk + 1u) == total_blocks) ? 1u : 0u;
        uint32_t diag_last_burst1_done = 0u;
        uint32_t diag_last_half_done = 0u;
        uint32_t diag_last_half_plus8_done = 0u;
        uint32_t diag_last_half_plus32_done = 0u;
        uint32_t diag_last_pre_final8_done = 0u;
        uint64_t t0;

        t0 = perf_now_ticks();
        rc = wait_tx_req_fast(regs);
        g_perf_wait_tx_ticks += perf_now_ticks() - t0;
        if (rc != 0) {
            data_end_diag_capture(regs, DATA_END_DIAG_PHASE_TX_FAIL, rc);
            return rc;
        }

        ack_status(regs, STATUS_TX_REQ);

        if (blk == 0u) {
            data_end_diag_set_fifo_progress(blk, 0u, (blk * block_halfwords), block_halfwords, total_halfwords);
            data_end_diag_capture(regs, DATA_END_DIAG_PHASE_POST_TXREQ_FIRST, 0);
        }
        if (is_last_block != 0u) {
            data_end_diag_set_fifo_progress(blk, 0u, (blk * block_halfwords), block_halfwords, total_halfwords);
            data_end_diag_capture(regs, DATA_END_DIAG_PHASE_POST_TXREQ_LAST, 0);
        }

        t0 = perf_now_ticks();
        while (halfwords >= 8u) {
            *fifo16 = src16[0];
            *fifo16 = src16[1];
            *fifo16 = src16[2];
            *fifo16 = src16[3];
            *fifo16 = src16[4];
            *fifo16 = src16[5];
            *fifo16 = src16[6];
            *fifo16 = src16[7];
            src16 += 8;
            halfwords -= 8u;
            written_halfwords += 8u;
            if (is_last_block != 0u) {
                if (diag_last_burst1_done == 0u) {
                    data_end_diag_set_fifo_progress(blk, written_halfwords, (blk * block_halfwords) + written_halfwords, block_halfwords, total_halfwords);
                    data_end_diag_capture(regs, DATA_END_DIAG_PHASE_POST_FIFO_LAST_BURST1, 0);
                    diag_last_burst1_done = 1u;
                }
                if (diag_last_half_done == 0u && written_halfwords >= half_mark) {
                    data_end_diag_set_fifo_progress(blk, written_halfwords, (blk * block_halfwords) + written_halfwords, block_halfwords, total_halfwords);
                    data_end_diag_capture(regs, DATA_END_DIAG_PHASE_POST_FIFO_LAST_HALF, 0);
                    diag_last_half_done = 1u;
                }
                if (diag_last_half_plus8_done == 0u && written_halfwords >= (half_mark + 8u)) {
                    data_end_diag_set_fifo_progress(blk, written_halfwords, (blk * block_halfwords) + written_halfwords, block_halfwords, total_halfwords);
                    data_end_diag_capture(regs, DATA_END_DIAG_PHASE_POST_FIFO_LAST_HALF_PLUS8, 0);
                    diag_last_half_plus8_done = 1u;
                }
                if (diag_last_half_plus32_done == 0u && written_halfwords >= (half_mark + 32u)) {
                    data_end_diag_set_fifo_progress(blk, written_halfwords, (blk * block_halfwords) + written_halfwords, block_halfwords, total_halfwords);
                    data_end_diag_capture(regs, DATA_END_DIAG_PHASE_POST_FIFO_LAST_HALF_PLUS32, 0);
                    diag_last_half_plus32_done = 1u;
                }
                if (diag_last_pre_final8_done == 0u && written_halfwords >= (block_halfwords - 8u)) {
                    data_end_diag_set_fifo_progress(blk, written_halfwords, (blk * block_halfwords) + written_halfwords, block_halfwords, total_halfwords);
                    data_end_diag_capture(regs, DATA_END_DIAG_PHASE_POST_FIFO_LAST_PRE_FINAL8, 0);
                    diag_last_pre_final8_done = 1u;
                }
            }
        }

        while (halfwords != 0u) {
            *fifo16 = *src16;
            ++src16;
            --halfwords;
            ++written_halfwords;
            if (is_last_block != 0u) {
                if (diag_last_burst1_done == 0u) {
                    data_end_diag_set_fifo_progress(blk, written_halfwords, (blk * block_halfwords) + written_halfwords, block_halfwords, total_halfwords);
                    data_end_diag_capture(regs, DATA_END_DIAG_PHASE_POST_FIFO_LAST_BURST1, 0);
                    diag_last_burst1_done = 1u;
                }
                if (diag_last_half_done == 0u && written_halfwords >= half_mark) {
                    data_end_diag_set_fifo_progress(blk, written_halfwords, (blk * block_halfwords) + written_halfwords, block_halfwords, total_halfwords);
                    data_end_diag_capture(regs, DATA_END_DIAG_PHASE_POST_FIFO_LAST_HALF, 0);
                    diag_last_half_done = 1u;
                }
                if (diag_last_half_plus8_done == 0u && written_halfwords >= (half_mark + 8u)) {
                    data_end_diag_set_fifo_progress(blk, written_halfwords, (blk * block_halfwords) + written_halfwords, block_halfwords, total_halfwords);
                    data_end_diag_capture(regs, DATA_END_DIAG_PHASE_POST_FIFO_LAST_HALF_PLUS8, 0);
                    diag_last_half_plus8_done = 1u;
                }
                if (diag_last_half_plus32_done == 0u && written_halfwords >= (half_mark + 32u)) {
                    data_end_diag_set_fifo_progress(blk, written_halfwords, (blk * block_halfwords) + written_halfwords, block_halfwords, total_halfwords);
                    data_end_diag_capture(regs, DATA_END_DIAG_PHASE_POST_FIFO_LAST_HALF_PLUS32, 0);
                    diag_last_half_plus32_done = 1u;
                }
                if (diag_last_pre_final8_done == 0u && written_halfwords >= (block_halfwords - 8u)) {
                    data_end_diag_set_fifo_progress(blk, written_halfwords, (blk * block_halfwords) + written_halfwords, block_halfwords, total_halfwords);
                    data_end_diag_capture(regs, DATA_END_DIAG_PHASE_POST_FIFO_LAST_PRE_FINAL8, 0);
                    diag_last_pre_final8_done = 1u;
                }
            }
        }
        if (is_last_block != 0u) {
            data_end_diag_set_fifo_progress(blk, written_halfwords, (blk * block_halfwords) + written_halfwords, block_halfwords, total_halfwords);
            data_end_diag_capture(regs, DATA_END_DIAG_PHASE_POST_FIFO_LAST_FINAL, 0);
            data_end_diag_set_fifo_progress(blk, written_halfwords, (blk * block_halfwords) + written_halfwords, block_halfwords, total_halfwords);
            data_end_diag_capture(regs, DATA_END_DIAG_PHASE_POST_FIFO_LAST_AFTER_FINAL, 0);
            data_end_diag_set_fifo_progress(blk, written_halfwords, (blk * block_halfwords) + written_halfwords, block_halfwords, total_halfwords);
            data_end_diag_capture(regs, DATA_END_DIAG_PHASE_POST_FIFO_LAST_AFTER_FINAL_RECHECK, 0);
            data_end_diag_set_fifo_progress(blk, written_halfwords, (blk * block_halfwords) + written_halfwords, block_halfwords, total_halfwords);
            data_end_diag_capture(regs, DATA_END_DIAG_PHASE_POST_FIFO_LAST_BEFORE_T0, 0);
        }
        uint64_t t1 = perf_now_ticks();
        if (is_last_block != 0u) {
            data_end_diag_set_fifo_progress(blk, written_halfwords, (blk * block_halfwords) + written_halfwords, block_halfwords, total_halfwords);
            data_end_diag_capture(regs, DATA_END_DIAG_PHASE_POST_FIFO_LAST_AFTER_T0, 0);
        }
        uint64_t t2 = perf_now_ticks();
        if (is_last_block != 0u) {
            data_end_diag_set_fifo_progress(blk, written_halfwords, (blk * block_halfwords) + written_halfwords, block_halfwords, total_halfwords);
            data_end_diag_capture(regs, DATA_END_DIAG_PHASE_POST_FIFO_LAST_AFTER_T1, 0);
            data_end_diag_set_fifo_progress(blk, written_halfwords, (blk * block_halfwords) + written_halfwords, block_halfwords, total_halfwords);
            data_end_diag_capture(regs, DATA_END_DIAG_PHASE_POST_FIFO_LAST_AFTER_T1_RECHECK, 0);
        }
        g_perf_fifo_ticks += t2 - t1;

        if (is_last_block != 0u) {
            data_end_diag_set_fifo_progress(blk, written_halfwords, (blk * block_halfwords) + written_halfwords, block_halfwords, total_halfwords);
            data_end_diag_capture(regs, DATA_END_DIAG_PHASE_POST_FIFO_LAST_AFTER_TICKS, 0);
            data_end_diag_set_fifo_progress(blk, written_halfwords, (blk * block_halfwords) + written_halfwords, block_halfwords, total_halfwords);
            data_end_diag_capture(regs, DATA_END_DIAG_PHASE_POST_FIFO_LAST_AFTER_TICKS_RECHECK, 0);
        }

        if (blk == 0u) {
            if (is_last_block != 0u) {
                data_end_diag_set_fifo_progress(blk, written_halfwords, (blk * block_halfwords) + written_halfwords, block_halfwords, total_halfwords);
                data_end_diag_capture(regs, DATA_END_DIAG_PHASE_POST_FIFO_LAST_BEFORE_FIRST, 0);
                data_end_diag_set_fifo_progress(blk, written_halfwords, (blk * block_halfwords) + written_halfwords, block_halfwords, total_halfwords);
                data_end_diag_capture(regs, DATA_END_DIAG_PHASE_POST_FIFO_LAST_BEFORE_FIRST_RECHECK, 0);
            }
            data_end_diag_set_fifo_progress(blk, written_halfwords, (blk * block_halfwords) + written_halfwords, block_halfwords, total_halfwords);
            data_end_diag_capture(regs, DATA_END_DIAG_PHASE_POST_FIFO_FIRST, 0);
            if (is_last_block != 0u) {
                data_end_diag_set_fifo_progress(blk, written_halfwords, (blk * block_halfwords) + written_halfwords, block_halfwords, total_halfwords);
                data_end_diag_capture(regs, DATA_END_DIAG_PHASE_POST_FIFO_LAST_POST_FIRST, 0);
                data_end_diag_set_fifo_progress(blk, written_halfwords, (blk * block_halfwords) + written_halfwords, block_halfwords, total_halfwords);
                data_end_diag_capture(regs, DATA_END_DIAG_PHASE_POST_FIFO_LAST_AFTER_FIRST, 0);
                data_end_diag_set_fifo_progress(blk, written_halfwords, (blk * block_halfwords) + written_halfwords, block_halfwords, total_halfwords);
                data_end_diag_capture(regs, DATA_END_DIAG_PHASE_POST_FIFO_LAST_AFTER_FIRST_RECHECK, 0);
            }
        }
        if (is_last_block != 0u) {
            data_end_diag_set_fifo_progress(blk, written_halfwords, (blk * block_halfwords) + written_halfwords, block_halfwords, total_halfwords);
            data_end_diag_capture(regs, DATA_END_DIAG_PHASE_POST_FIFO_LAST_BEFORE_PRE_LAST, 0);
            data_end_diag_set_fifo_progress(blk, written_halfwords, (blk * block_halfwords) + written_halfwords, block_halfwords, total_halfwords);
            data_end_diag_capture(regs, DATA_END_DIAG_PHASE_POST_FIFO_LAST_PRE_LAST, 0);
            data_end_diag_set_fifo_progress(blk, written_halfwords, (blk * block_halfwords) + written_halfwords, block_halfwords, total_halfwords);
            data_end_diag_capture(regs, DATA_END_DIAG_PHASE_POST_FIFO_LAST, 0);
        }

        blk_src8 += (uint32_t)xfer->block_len;
    }

    data_end_diag_set_fifo_progress((total_blocks != 0u) ? (total_blocks - 1u) : 0u, block_halfwords, total_halfwords, block_halfwords, total_halfwords);
    data_end_diag_capture(regs, DATA_END_DIAG_PHASE_PRE_DE, 0);
    t0 = perf_now_ticks();
    rc = wait_status_any(regs, STATUS_DATA_END, WAIT_TIMEOUT_LONG);
    g_perf_data_end_ticks += perf_now_ticks() - t0;
    if (rc != 0) {
        data_end_diag_capture(regs, DATA_END_DIAG_PHASE_DE_FAIL, rc);
        return rc;
    }
    data_end_diag_capture(regs, DATA_END_DIAG_PHASE_POST_DE, 0);
    data_end_wait_trace_snapshot(regs, DATA_END_TRACE_PHASE_PRE_ACK, 0u);
    ack_status(regs, STATUS_DATA_END | STATUS_TX_REQ);
    data_end_wait_trace_snapshot(regs, DATA_END_TRACE_PHASE_POST_ACK, 0u);
    return 0;
}

static int tmio_transfer_write32(tmio_regs_t *regs, const tmio_transfer_t *xfer)
{
    const uint32_t *src32 = (const uint32_t*)xfer->buffer;
    volatile uint32_t *fifo32;
    uint32_t blk;
    uint32_t total_blocks;
    uint32_t block_words;
    int rc;

    if (xfer == NULL || xfer->buffer == NULL || xfer->block_len == 0u || xfer->block_count == 0u)
        return -82;

    if (((uint32_t)xfer->block_len & 3u) != 0u || !is_word_aligned_ptr(xfer->buffer))
        return tmio_transfer_write16(regs, xfer);

    fifo32 = &regs->sd_fifo32;
    total_blocks = (uint32_t)xfer->block_count;
    block_words = (uint32_t)xfer->block_len >> 2;

    for (blk = 0u; blk < total_blocks; ++blk) {
        uint32_t words = block_words;
        uint64_t t0 = perf_now_ticks();

        rc = wait_tx_req_fast(regs);
        g_perf_wait_tx_ticks += perf_now_ticks() - t0;
        if (rc != 0) {
            data_end_diag_capture(regs, DATA_END_DIAG_PHASE_TX_FAIL, rc);
            return rc;
        }

        ack_status(regs, STATUS_TX_REQ);

        t0 = perf_now_ticks();
        while (words >= 8u) {
            *fifo32 = src32[0];
            *fifo32 = src32[1];
            *fifo32 = src32[2];
            *fifo32 = src32[3];
            *fifo32 = src32[4];
            *fifo32 = src32[5];
            *fifo32 = src32[6];
            *fifo32 = src32[7];
            src32 += 8;
            words -= 8u;
        }

        while (words != 0u) {
            *fifo32 = *src32;
            ++src32;
            --words;
        }

        g_perf_fifo_ticks += perf_now_ticks() - t0;
    }

    data_end_diag_capture(regs, DATA_END_DIAG_PHASE_PRE_DE, 0);
    {
        uint64_t t0 = perf_now_ticks();
        rc = wait_status_any(regs, STATUS_DATA_END, WAIT_TIMEOUT_LONG);
        g_perf_data_end_ticks += perf_now_ticks() - t0;
    }
    if (rc != 0) {
        data_end_diag_capture(regs, DATA_END_DIAG_PHASE_DE_FAIL, rc);
        return rc;
    }

    data_end_diag_capture(regs, DATA_END_DIAG_PHASE_POST_DE, 0);
    data_end_wait_trace_snapshot(regs, DATA_END_TRACE_PHASE_PRE_ACK, 0u);
    ack_status(regs, STATUS_DATA_END | STATUS_TX_REQ);
    data_end_wait_trace_snapshot(regs, DATA_END_TRACE_PHASE_POST_ACK, 0u);
    return 0;
}

static int tmio_exec_transfer(tmio_regs_t *regs, const tmio_transfer_t *xfer, uint32_t arg, uint32_t out_resp[4])
{
    int rc;

    if (xfer == NULL)
        return -83;

    tmio_prepare_transfer(regs, xfer);
    rc = tmio_issue_transfer_command(regs, xfer, arg, out_resp);
    if (rc != 0)
        return rc;

    if (xfer->direction == TMIO_TRANSFER_DIR_WRITE)
        data_end_diag_capture(regs, DATA_END_DIAG_PHASE_POST_CMD, 0);

    if (xfer->direction == TMIO_TRANSFER_DIR_READ)
        return tmio_transfer_read16(regs, xfer);
    if (xfer->direction == TMIO_TRANSFER_DIR_WRITE) {
        if ((xfer->_reserved & TMIO_TRANSFER_FLAG_PREFER_FIFO32) != 0u &&
            is_word_aligned_ptr(xfer->buffer) &&
            (((uint32_t)xfer->block_len & 3u) == 0u))
            return tmio_transfer_write32(regs, xfer);

        return tmio_transfer_write16(regs, xfer);
    }

    return 0;
}

static int tmio_exec_transfer_recorded(tmio_regs_t *regs, const tmio_transfer_t *xfer, uint32_t arg, uint32_t sector, uint32_t count, uint32_t seq_override, int use_seq_override, uint32_t out_resp[4])
{
    if (use_seq_override)
        data_end_diag_begin_with_seq(seq_override, sector, count);
    else
        data_end_diag_begin(sector, count);

    return tmio_exec_transfer(regs, xfer, arg, out_resp);
}

static int read_data_block_raw(tmio_regs_t *regs, uint16_t cmd, uint32_t arg, void *dst, uint16_t block_len)
{
    tmio_transfer_t xfer;

    if (dst == NULL || (block_len & 1u) != 0u)
        return -30;

    xfer.buffer = dst;
    xfer.block_len = block_len;
    xfer.block_count = 1u;
    xfer.cmd_index = (uint16_t)(cmd & 0x003Fu);
    xfer.stop_flags = 0u;
    xfer.direction = TMIO_TRANSFER_DIR_READ;
    xfer.use_auto_cmd = 0u;
    xfer._reserved = 0u;

    return tmio_exec_transfer(regs, &xfer, arg, NULL);
}

static void restore_default_block_io(tmio_regs_t *regs)
{
    regs->sd_stop = 0u;
    regs->sd_blocklen = (uint16_t)SECTOR_SIZE_BYTES;
    regs->sd_blockcount = 0u;
    regs->sd_blocklen32 = (uint16_t)SECTOR_SIZE_BYTES;
    regs->sd_blockcount32 = 0u;
}

static void restore_runtime_port_state(tmio_regs_t *regs)
{
    regs->sd_portsel = (uint16_t)(SDMMC_PORTSEL_UNK10 | SDMMC_PORT_SD_SLOT);
    regs->sd_status_mask = (uint32_t)((1u << 27) | STATUS_TX_REQ | STATUS_RX_RDY | STATUS_DAT3_INSERT | STATUS_DAT3_REMOVE);
    regs->sd_option = SD_OPTION_4BIT;
    regs->dma_ext_mode = 1u;
    regs->ext_cdet_mask = 0x00DBu;
    regs->ext_cdet_dat3_mask = 0x00DBu;
    set_clock(regs, g_sdmmc.high_speed ? SD_CLK_DIV_2 : SD_CLK_DIV_4, 1);
    restore_default_block_io(regs);
    clear_pending_status(regs);
}

static void recover_data_path(tmio_regs_t *regs)
{
    regs->sd_stop = STOP_STOP;
    spin_delay(1024);
    regs->soft_rst = 0u;
    spin_delay(4096);
    regs->soft_rst = 1u;
    spin_delay(4096);
    restore_runtime_port_state(regs);
}

static void recover_multi_write_card_state(tmio_regs_t *regs)
{
    uint32_t resp[4];

    recover_data_path(regs);
    (void)issue_command(regs, (uint16_t)(12u | CMD_RESP_R1B), 0u, resp);
    (void)issue_command(regs, (uint16_t)(13u | CMD_RESP_R1), (uint32_t)g_sdmmc.rca << 16, resp);
    (void)issue_command(regs, (uint16_t)(7u | CMD_RESP_R1B), (uint32_t)g_sdmmc.rca << 16, resp);
    restore_runtime_port_state(regs);
}

static int try_switch_high_speed_sd(tmio_regs_t *regs)
{
    uint8_t switch_status[64];
    int rc;

    if ((g_sdmmc.command_classes & (1u << 10)) == 0u)
        return 0;

    rc = read_data_block_raw(regs,
                             (uint16_t)(6u | CMD_RESP_R1 | CMD_DATA_EN | CMD_DATA_READ),
                             0x80FFFFF1u,
                             switch_status,
                             64u);
    restore_default_block_io(regs);
    if (rc != 0)
        return 0;

    if ((switch_status[13] & 0x02u) == 0u)
        return 0;

    if (((switch_status[16] >> 0) & 0x0Fu) != 1u)
        return 0;

    set_clock(regs, SD_CLK_DIV_2, 1);
    g_sdmmc.high_speed = 1u;
    return 0;
}

static int issue_command(tmio_regs_t *regs, uint16_t cmd, uint32_t arg, uint32_t out_resp[4])
{
    uint32_t resp_kind;
    int rc;

    rc = wait_cmd_idle(regs, WAIT_TIMEOUT_MEDIUM);
    if (rc != 0)
        return rc;

    clear_pending_status(regs);
    regs->sd_arg = arg;
    regs->sd_cmd = cmd;

    resp_kind = (uint32_t)(cmd & CMD_RESP_MASK);
    if (resp_kind == CMD_RESP_NONE) {
        rc = wait_cmd_idle(regs, WAIT_TIMEOUT_MEDIUM);
        g_sdmmc.last_status = regs->sd_status;
        return rc;
    }

    rc = wait_status_any(regs, STATUS_RESP_END, WAIT_TIMEOUT_MEDIUM);
    if (rc != 0)
        return rc;

    copy_response(regs, out_resp);
    ack_status(regs, STATUS_RESP_END);

    if (resp_kind == CMD_RESP_R1B)
        return wait_card_not_busy(regs, WAIT_TIMEOUT_LONG);

    return 0;
}

static uint32_t response_extract_bits(const uint32_t resp[4], uint32_t start, uint32_t size)
{
    uint32_t idx;
    uint32_t shift;
    uint32_t value;

    if (size == 0u)
        return 0u;

    idx = 3u - (start >> 5);
    shift = start & 31u;
    value = resp[idx] >> shift;

    if ((size + shift) > 32u && idx > 0u)
        value |= resp[idx - 1u] << (32u - shift);

    if (size >= 32u)
        return value;

    return value & ((1u << size) - 1u);
}

static int read_single_sector_raw(tmio_regs_t *regs, uint32_t sector, uint32_t *dst_words)
{
    tmio_transfer_t xfer;
    uint32_t addr = g_sdmmc.high_capacity ? sector : (sector * SECTOR_SIZE_BYTES);

    xfer.buffer = dst_words;
    xfer.block_len = (uint16_t)SECTOR_SIZE_BYTES;
    xfer.block_count = 1u;
    xfer.cmd_index = 17u;
    xfer.stop_flags = 0u;
    xfer.direction = TMIO_TRANSFER_DIR_READ;
    xfer.use_auto_cmd = 0u;
    xfer._reserved = 0u;

    return tmio_exec_transfer(regs, &xfer, addr, NULL);
}

static int maybe_do_initial_warmup_transfer(tmio_regs_t *regs, uint32_t sector, const uint8_t *src, uint32_t count)
{
    tmio_transfer_t xfer;
    uint32_t addr;
    int rc;

    if (regs == NULL || src == NULL)
        return 0;

    if (g_warmup_info.attempted != 0u)
        return 0;

    if (count != WARMUP_TRANSFER_TRIGGER_SECTORS)
        return 0;

    g_warmup_info.enabled = 1u;
    g_warmup_info.attempted = 1u;
    g_warmup_info.completed = 0u;
    g_warmup_info.seq = g_data_end_diag_seq + 1u;
    g_warmup_info.sector = sector;
    g_warmup_info.count = WARMUP_TRANSFER_SECTORS;

    addr = g_sdmmc.high_capacity ? sector : (sector * SECTOR_SIZE_BYTES);

    xfer.buffer = (void*)src;
    xfer.block_len = (uint16_t)SECTOR_SIZE_BYTES;
    xfer.block_count = (uint16_t)WARMUP_TRANSFER_SECTORS;
    xfer.cmd_index = 25u;
    xfer.stop_flags = 0x0100u;
    xfer.direction = TMIO_TRANSFER_DIR_WRITE;
    xfer.use_auto_cmd = 1u;
    xfer._reserved = TMIO_TRANSFER_FLAG_FORCE_MULTI_BLOCK;

    rc = tmio_exec_transfer_recorded(regs, &xfer, addr, sector, WARMUP_TRANSFER_SECTORS, 0u, 0, NULL);
    g_warmup_info.rc = (uint32_t)rc;
    g_warmup_info.status = regs->sd_status;
    g_warmup_info.err_status = regs->sd_err_status;

    if (rc == 0) {
        g_warmup_info.completed = 1u;
        g_warmup_info.status = regs->sd_status;
        g_warmup_info.err_status = regs->sd_err_status;
        data_end_diag_end();
        return 1;
    }

    data_end_diag_end();
    recover_multi_write_card_state(regs);
    return rc;
}

static int write_single_sector_raw(tmio_regs_t *regs, uint32_t sector, const uint32_t *src_words)
{
    tmio_transfer_t xfer;
    uint32_t addr = g_sdmmc.high_capacity ? sector : (sector * SECTOR_SIZE_BYTES);

    xfer.buffer = (void*)src_words;
    xfer.block_len = (uint16_t)SECTOR_SIZE_BYTES;
    xfer.block_count = 1u;
    xfer.cmd_index = 24u;
    xfer.stop_flags = 0u;
    xfer.direction = TMIO_TRANSFER_DIR_WRITE;
    xfer.use_auto_cmd = 0u;
    xfer._reserved = 0u;

    return tmio_exec_transfer(regs, &xfer, addr, NULL);
}

/* Multi-block SD write path. The 3-sector fallback is an empirical stability
 * choice from retail hardware tests.
 */
static int write_multi_sector_raw_auto(tmio_regs_t *regs, uint32_t sector, const uint8_t *src, uint32_t count)
{
    tmio_transfer_t xfer;
    uint32_t addr = g_sdmmc.high_capacity ? sector : (sector * SECTOR_SIZE_BYTES);
    uint32_t resp[4];
    int rc;

    if (count < 2u || !is_halfword_aligned_ptr(src))
        return -40;

    if (g_sdmmc.acmd23_state != 2u) {
        rc = send_app_command(regs, (uint16_t)(23u | CMD_RESP_R1), count, resp);
        if (rc == 0) {
            g_sdmmc.acmd23_state = 1u;
        } else if (g_sdmmc.acmd23_state == 0u) {
            g_sdmmc.acmd23_state = 2u;
        }
    }

    xfer.buffer = (void*)src;
    xfer.block_len = (uint16_t)SECTOR_SIZE_BYTES;
    xfer.block_count = (uint16_t)count;
    xfer.cmd_index = 25u;
    xfer.stop_flags = 0x0100u;
    xfer.direction = TMIO_TRANSFER_DIR_WRITE;
    xfer.use_auto_cmd = 1u;
    xfer._reserved = 0u;

    rc = tmio_exec_transfer_recorded(regs, &xfer, addr, sector, count, 0u, 0, resp);
    if (rc == 0) {
        data_end_diag_end();
        return 0;
    }

    if (count == MULTI_WRITE_CHUNK_SECTORS)
        try4_failure_record_capture(regs, resp, g_try4_capture_call_seq, sector, g_try4_capture_remaining_before, count, rc);
    data_end_diag_end();
    recover_multi_write_card_state(regs);
    return rc;
}

static int write_multi_sector_raw_flat3(tmio_regs_t *regs, uint32_t sector, const uint8_t *src)
{
    uint32_t addr = g_sdmmc.high_capacity ? sector : (sector * SECTOR_SIZE_BYTES);
    const uint8_t *blk_src8;
    volatile uint16_t *fifo16;
    uint32_t blk;
    uint32_t resp[4];
    int rc;

    if (!is_halfword_aligned_ptr(src))
        return -42;

    data_end_diag_begin(sector, (uint32_t)FLAT_FAST3_SECTORS);
    regs->sd_stop = 0u;
    regs->sd_blocklen = (uint16_t)SECTOR_SIZE_BYTES;
    regs->sd_blockcount = (uint16_t)FLAT_FAST3_SECTORS;
    regs->sd_blocklen32 = (uint16_t)SECTOR_SIZE_BYTES;
    regs->sd_blockcount32 = (uint16_t)FLAT_FAST3_SECTORS;
    clear_pending_status(regs);

    rc = issue_command(regs, (uint16_t)(25u | CMD_RESP_R1 | CMD_DATA_EN | CMD_MULTI_BLOCK), addr, resp);
    if (rc != 0) {
        recover_multi_write_card_state(regs);
        return rc;
    }

    fifo16 = &regs->sd_fifo16;
    blk_src8 = src;

    for (blk = 0u; blk < (uint32_t)FLAT_FAST3_SECTORS; ++blk) {
        const uint16_t *src16 = (const uint16_t*)(const void*)blk_src8;
        uint32_t halfwords = HALFWORDS_PER_SECTOR;
        uint64_t t0;

        t0 = perf_now_ticks();
        rc = wait_tx_req_fast(regs);
        g_perf_wait_tx_ticks += perf_now_ticks() - t0;
        if (rc != 0) {
            data_end_diag_capture(regs, DATA_END_DIAG_PHASE_TX_FAIL, rc);
            data_end_diag_end();
            recover_multi_write_card_state(regs);
            return rc;
        }

        ack_status(regs, STATUS_TX_REQ);

        t0 = perf_now_ticks();
        while (halfwords >= 8u) {
            *fifo16 = src16[0];
            *fifo16 = src16[1];
            *fifo16 = src16[2];
            *fifo16 = src16[3];
            *fifo16 = src16[4];
            *fifo16 = src16[5];
            *fifo16 = src16[6];
            *fifo16 = src16[7];
            src16 += 8;
            halfwords -= 8u;
        }

        while (halfwords != 0u) {
            *fifo16 = *src16;
            ++src16;
            --halfwords;
        }
        g_perf_fifo_ticks += perf_now_ticks() - t0;

        blk_src8 += SECTOR_SIZE_BYTES;
    }

    data_end_diag_capture(regs, DATA_END_DIAG_PHASE_PRE_DE, 0);
    {
        uint64_t t0 = perf_now_ticks();
        rc = wait_status_any(regs, STATUS_DATA_END, WAIT_TIMEOUT_LONG);
        g_perf_data_end_ticks += perf_now_ticks() - t0;
    }
    if (rc != 0) {
        data_end_diag_capture(regs, DATA_END_DIAG_PHASE_DE_FAIL, rc);
        data_end_diag_end();
        recover_multi_write_card_state(regs);
        return rc;
    }
    data_end_diag_capture(regs, DATA_END_DIAG_PHASE_POST_DE, 0);
    data_end_wait_trace_snapshot(regs, DATA_END_TRACE_PHASE_PRE_ACK, 0u);
    ack_status(regs, STATUS_DATA_END | STATUS_TX_REQ);
    data_end_wait_trace_snapshot(regs, DATA_END_TRACE_PHASE_POST_ACK, 0u);
    data_end_diag_end();
    return 0;
}

static int send_app_command(tmio_regs_t *regs, uint16_t acmd, uint32_t arg, uint32_t out_resp[4])
{
    int rc;
    uint32_t resp[4];

    rc = issue_command(regs,
                       (uint16_t)(55u | CMD_RESP_R1),
                       (uint32_t)g_sdmmc.rca << 16,
                       resp);
    if (rc != 0)
        return rc;

    return issue_command(regs, (uint16_t)(acmd | CMD_ACMD), arg, out_resp);
}

static int power_on_sd_slot(tmio_regs_t *regs)
{
    uint16_t ctl;

    ctl = REG_CFG9_SDMMC_CTL;
    ctl &= (uint16_t)~(SDMMC_CTL_SD_SLOT_POWER_OFF | SDMMC_CTL_ALT_TO_ARM11);
    ctl |= (uint16_t)(SDMMC_CTL_USE_CONTROLLER1 | (1u << 6));
    REG_CFG9_SDMMC_CTL = ctl;

    spin_delay(TMIO_HCLK_HZ / 12u);

    regs->sd_portsel = (uint16_t)(SDMMC_PORTSEL_UNK10 | SDMMC_PORT_SD_SLOT);
    regs->soft_rst = 0u;
    spin_delay(4096);
    regs->soft_rst = 1u;
    spin_delay(4096);

    regs->sd_status_mask = (uint32_t)((1u << 27) | STATUS_TX_REQ | STATUS_RX_RDY | STATUS_DAT3_INSERT | STATUS_DAT3_REMOVE);
    regs->sd_option = SD_OPTION_1BIT;
    regs->dma_ext_mode = 1u;
    regs->ext_cdet_mask = 0x00DBu;
    regs->ext_cdet_dat3_mask = 0x00DBu;
    regs->sd_stop = 0u;
    regs->sd_blocklen = (uint16_t)SECTOR_SIZE_BYTES;
    regs->sd_blockcount = 0u;
    regs->sd_blocklen32 = (uint16_t)SECTOR_SIZE_BYTES;
    regs->sd_blockcount32 = 0u;
    clear_pending_status(regs);
    set_clock(regs, SD_CLK_DIV_128, 0);

    spin_delay(TMIO_HCLK_HZ / 10u);

    if ((regs->sd_status & STATUS_DETECT) == 0u) {
        uint32_t timeout = TMIO_HCLK_HZ * 2u;

        while (timeout--) {
            if (regs->sd_status & STATUS_DETECT)
                break;
        }
    }

    g_sdmmc.present = (regs->sd_status & STATUS_DETECT) ? 1u : 0u;
    g_sdmmc.write_protected = (regs->sd_status & STATUS_NO_WRPROT) ? 0u : 1u;

    return g_sdmmc.present ? 0 : -10;
}

static int detect_sector_count(tmio_regs_t *regs)
{
    uint32_t csd[4];
    uint32_t csd_structure;
    uint32_t c_size;
    int rc;

    rc = issue_command(regs, (uint16_t)(9u | CMD_RESP_R2), (uint32_t)g_sdmmc.rca << 16, csd);
    if (rc != 0)
        return rc;

    csd_structure = response_extract_bits(csd, 126u, 2u);
    g_sdmmc.command_classes = (uint16_t)response_extract_bits(csd, 84u, 12u);
    if (csd_structure == 1u) {
        c_size = response_extract_bits(csd, 48u, 22u);
        g_sdmmc.sector_count = (c_size + 1u) << 10;
        return 0;
    }

    if (csd_structure == 0u) {
        uint32_t read_bl_len = response_extract_bits(csd, 80u, 4u);
        uint32_t c_size_mult = response_extract_bits(csd, 47u, 3u);
        uint32_t block_len;
        uint32_t mult;
        uint32_t blocknr;

        c_size = response_extract_bits(csd, 62u, 12u);
        block_len = 1u << read_bl_len;
        mult = 1u << (c_size_mult + 2u);
        blocknr = (c_size + 1u) * mult;
        g_sdmmc.sector_count = (blocknr * block_len) / SECTOR_SIZE_BYTES;
        return 0;
    }

    g_sdmmc.sector_count = 0u;
    return -11;
}

int fatfs_3ds_sdmmc_init(void)
{
    tmio_regs_t *regs = sdmmc_regs();
    uint32_t resp[4];
    uint32_t ocr;
    uint32_t acmd41_arg;
    uint32_t i;
    int rc;

    g_sdmmc.initialized = 0u;
    g_sdmmc.high_capacity = 0u;
    g_sdmmc.sector_count = 0u;
    g_sdmmc.rca = 0u;
    g_sdmmc.command_classes = 0u;
    g_sdmmc.high_speed = 0u;
    g_sdmmc.multi_write_enabled = 1u;
    g_sdmmc.multi_write_try3_state = 0u;
    g_sdmmc.multi_write_try8_state = 0u;
    g_sdmmc.multi_write_try16_state = 0u;
    g_sdmmc.multi_write_try32_state = 0u;
    g_sdmmc.multi_write_try64_state = 0u;
    g_sdmmc.flat_fast3_write_state = 0u;
    g_sdmmc.acmd23_state = 0u;
    g_sdmmc.fifo32_write_state = 1u;
    g_sdmmc.last_status = 0u;
    g_sdmmc.last_error = 0u;
    g_perf_mw_attempts = 0u;
    g_perf_mw_successes = 0u;
    g_perf_mw_failures = 0u;
    g_perf_mw_ok_sectors = 0u;
    g_perf_sw_sectors = 0u;
    g_perf_last_mw_rc = 0u;
    g_perf_flat_attempts = 0u;
    g_perf_flat_successes = 0u;
    g_perf_flat_failures = 0u;
    g_perf_wait_tx_ticks = 0u;
    g_perf_fifo_ticks = 0u;
    g_perf_data_end_ticks = 0u;
    g_perf_busy_ticks = 0u;
    data_end_diag_reset();

    rc = power_on_sd_slot(regs);
    if (rc != 0)
        return rc;

    rc = issue_command(regs, (uint16_t)(0u | CMD_RESP_NONE), 0u, NULL);
    if (rc != 0)
        return rc;

    spin_delay(TMIO_HCLK_HZ / 400u);

    rc = issue_command(regs, (uint16_t)(8u | CMD_RESP_R7), SD_CMD8_PATTERN, resp);
    acmd41_arg = SD_ACMD41_ARG_HC;
    if (rc != 0)
        acmd41_arg = SD_ACMD41_ARG_SC;

    for (i = 0; i < 1000u; ++i) {
        rc = send_app_command(regs, (uint16_t)(41u | CMD_RESP_R3), acmd41_arg, resp);
        if (rc == 0) {
            ocr = resp[0];
            g_sdmmc.last_ocr = ocr;
            if (ocr & OCR_BUSY)
                break;
        }
        spin_delay(TMIO_HCLK_HZ / 2000u);
    }

    if (i == 1000u)
        return -20;

    g_sdmmc.high_capacity = (resp[0] & OCR_CCS) ? 1u : 0u;

    rc = issue_command(regs, (uint16_t)(2u | CMD_RESP_R2), 0u, resp);
    if (rc != 0)
        return rc;

    rc = issue_command(regs, (uint16_t)(3u | CMD_RESP_R6), 0u, resp);
    if (rc != 0)
        return rc;

    g_sdmmc.rca = (uint16_t)(resp[0] >> 16);
    if (g_sdmmc.rca == 0u)
        return -21;

    (void)detect_sector_count(regs);

    rc = issue_command(regs, (uint16_t)(7u | CMD_RESP_R1B), (uint32_t)g_sdmmc.rca << 16, resp);
    if (rc != 0)
        return rc;

    if (!g_sdmmc.high_capacity) {
        rc = issue_command(regs, (uint16_t)(16u | CMD_RESP_R1), SECTOR_SIZE_BYTES, resp);
        if (rc != 0)
            return rc;
    }

    rc = send_app_command(regs, (uint16_t)(6u | CMD_RESP_R1), 2u, resp);
    if (rc == 0)
        set_bus_width(regs, 4u);
    else
        set_bus_width(regs, 1u);

    set_clock(regs, SD_CLK_DIV_4, 1);
    (void)try_switch_high_speed_sd(regs);

    g_sdmmc.present = 1u;
    g_sdmmc.write_protected = (regs->sd_status & STATUS_NO_WRPROT) ? 0u : 1u;
    g_sdmmc.multi_write_enabled = 1u;
    if (g_sdmmc.acmd23_state > 2u)
        g_sdmmc.acmd23_state = 0u;
    g_sdmmc.initialized = 1u;
    return 0;
}

int fatfs_3ds_sdmmc_get_status(uint8_t *out_present, uint8_t *out_initialized, uint8_t *out_write_protected)
{
    tmio_regs_t *regs = sdmmc_regs();
    uint32_t st;

    st = regs->sd_status;
    g_sdmmc.present = (st & STATUS_DETECT) ? 1u : 0u;
    g_sdmmc.write_protected = (st & STATUS_NO_WRPROT) ? 0u : 1u;

    if (!g_sdmmc.present)
        g_sdmmc.initialized = 0u;

    if (out_present)
        *out_present = g_sdmmc.present;
    if (out_initialized)
        *out_initialized = g_sdmmc.initialized;
    if (out_write_protected)
        *out_write_protected = g_sdmmc.write_protected;

    return 0;
}

int fatfs_3ds_sdmmc_read_sectors(void *buff, uint32_t sector, uint32_t count)
{
    tmio_regs_t *regs = sdmmc_regs();
    uint8_t *dst = (uint8_t*)buff;
    uint32_t i;
    int rc;

    if (buff == NULL || count == 0u)
        return -30;

    if (!g_sdmmc.initialized) {
        rc = fatfs_3ds_sdmmc_init();
        if (rc != 0)
            return rc;
    }

    if (is_halfword_aligned_ptr(buff)) {
        for (i = 0; i < count; ++i) {
            rc = read_single_sector_raw(regs, sector + i, (uint32_t*)(void*)(dst + (i * SECTOR_SIZE_BYTES)));
            if (rc != 0)
                return rc;
        }
        return 0;
    }

    for (i = 0; i < count; ++i) {
        rc = read_single_sector_raw(regs, sector + i, g_sector_bounce);
        if (rc != 0)
            return rc;

        copy_bytes(dst + (i * SECTOR_SIZE_BYTES), g_sector_bounce, SECTOR_SIZE_BYTES);
    }

    return 0;
}

int fatfs_3ds_sdmmc_write_sectors(const void *buff, uint32_t sector, uint32_t count)
{
    tmio_regs_t *regs = sdmmc_regs();
    const uint8_t *src = (const uint8_t*)buff;
    uint32_t i;
    int rc;
    uint32_t write_call_seq = 0u;
    uint32_t write_call_flags = 0u;
    int write_call_index = -1;

    if (buff == NULL || count == 0u)
        return -40;

    if (!g_sdmmc.initialized) {
        rc = fatfs_3ds_sdmmc_init();
        if (rc != 0)
            return rc;
    }

    if (g_sdmmc.write_protected)
        return -41;

    if (is_halfword_aligned_ptr(buff))
        write_call_flags |= WRITE_CALL_FLAG_ALIGNED;
    if (g_sdmmc.multi_write_enabled)
        write_call_flags |= WRITE_CALL_FLAG_MULTI_ENABLED;
    write_call_index = write_call_record_begin(sector, count, write_call_flags, &write_call_seq);

    if (is_halfword_aligned_ptr(buff)) {
        uint32_t done = 0u;
        while (done < count) {
            uint32_t remain = count - done;

            if (g_sdmmc.multi_write_enabled && remain >= 2u) {
                if (0 && remain >= FLAT_FAST3_SECTORS && remain != 4u && g_sdmmc.flat_fast3_write_state != 1u) {
                    int probe_flat3 = 0;

                    if (g_sdmmc.flat_fast3_write_state == 2u)
                        probe_flat3 = 1;
                    else if (g_perf_mw_successes >= FLAT_FAST3_PROBE_AFTER_SUCCESSES)
                        probe_flat3 = 1;

                    if (probe_flat3) {
                        g_perf_mw_attempts += 1u;
                        g_perf_flat_attempts += 1u;
                        rc = write_multi_sector_raw_flat3(regs, sector + done, src + (done * SECTOR_SIZE_BYTES));
                        write_step_record(write_call_seq, sector + done, remain, FLAT_FAST3_SECTORS, WRITE_STEP_PATH_FLAT3, rc);
                        if (rc == 0) {
                            g_perf_mw_successes += 1u;
                            g_perf_mw_ok_sectors += FLAT_FAST3_SECTORS;
                            g_perf_flat_successes += 1u;
                            g_sdmmc.flat_fast3_write_state = 2u;
                            g_sdmmc.multi_write_try3_state = 2u;
                            done += FLAT_FAST3_SECTORS;
                            continue;
                        }

                        g_perf_mw_failures += 1u;
                        g_perf_flat_failures += 1u;
                        g_perf_last_mw_rc = (uint32_t)rc;
                        g_sdmmc.flat_fast3_write_state = 1u;
                    }
                }

                {
                    uint32_t request_sector = sector + done;
                    const uint8_t *request_src = src + (done * SECTOR_SIZE_BYTES);
                    uint32_t attempt_options[7];
                    uint32_t option_count = 0u;
                    uint32_t option_index;
                    int multi_ok = 0;

                    if (remain >= MULTI_WRITE_LARGE64_SECTORS &&
                        g_sdmmc.multi_write_try64_state != 1u)
                        attempt_options[option_count++] = MULTI_WRITE_LARGE64_SECTORS;

                    if (remain >= MULTI_WRITE_LARGE32_SECTORS &&
                        g_sdmmc.multi_write_try32_state != 1u &&
                        (g_sdmmc.multi_write_try32_state == 2u ||
                         g_sdmmc.multi_write_try16_state == 2u ||
                         g_perf_mw_successes >= 16u))
                        attempt_options[option_count++] = MULTI_WRITE_LARGE32_SECTORS;

                    if (remain >= MULTI_WRITE_LARGE16_SECTORS &&
                        g_sdmmc.multi_write_try16_state != 1u &&
                        (g_sdmmc.multi_write_try16_state == 2u ||
                         g_sdmmc.multi_write_try8_state == 2u ||
                         g_perf_mw_successes >= 8u))
                        attempt_options[option_count++] = MULTI_WRITE_LARGE16_SECTORS;

                    if (remain >= MULTI_WRITE_LARGE8_SECTORS &&
                        g_sdmmc.multi_write_try8_state != 1u)
                        attempt_options[option_count++] = MULTI_WRITE_LARGE8_SECTORS;

                    if (remain >= MULTI_WRITE_CHUNK_SECTORS)
                        attempt_options[option_count++] = MULTI_WRITE_CHUNK_SECTORS;

                    if (remain >= 3u && remain != MULTI_WRITE_CHUNK_SECTORS &&
                        g_sdmmc.multi_write_try3_state != 1u)
                        attempt_options[option_count++] = 3u;

                    if (remain >= 2u)
                        attempt_options[option_count++] = 2u;

                    for (option_index = 0u; option_index < option_count; ++option_index) {
                        uint32_t attempt = attempt_options[option_index];
                        uint32_t path = attempt;

                        if (attempt == MULTI_WRITE_LARGE64_SECTORS)
                            path = WRITE_STEP_PATH_TRY64;
                        else if (attempt == MULTI_WRITE_LARGE32_SECTORS)
                            path = WRITE_STEP_PATH_TRY32;
                        else if (attempt == MULTI_WRITE_LARGE16_SECTORS)
                            path = WRITE_STEP_PATH_TRY16;
                        else if (attempt == MULTI_WRITE_LARGE8_SECTORS)
                            path = WRITE_STEP_PATH_TRY8;
                        else if (attempt == MULTI_WRITE_CHUNK_SECTORS)
                            path = WRITE_STEP_PATH_TRY4;
                        else if (attempt == 3u)
                            path = WRITE_STEP_PATH_TRY3;
                        else if (attempt == 2u)
                            path = WRITE_STEP_PATH_TRY2;

                        if (attempt == WARMUP_TRANSFER_TRIGGER_SECTORS) {
                            rc = maybe_do_initial_warmup_transfer(regs, request_sector, request_src, attempt);
                            write_step_record(write_call_seq, request_sector, remain, attempt, WRITE_STEP_PATH_WARMUP, rc);
                            if (rc < 0) {
                                write_call_record_finish(write_call_index, rc);
                                return rc;
                            }
                            if (rc > 0) {
                                g_perf_mw_attempts += 1u;
                                g_perf_mw_successes += 1u;
                                g_perf_mw_ok_sectors += WARMUP_TRANSFER_SECTORS;
                                done += WARMUP_TRANSFER_SECTORS;
                                multi_ok = 1;
                                break;
                            }
                        }

                        g_perf_mw_attempts += 1u;
                        g_try4_capture_call_seq = write_call_seq;
                        g_try4_capture_remaining_before = remain;
                        rc = write_multi_sector_raw_auto(regs, request_sector, request_src, attempt);
                        g_try4_capture_call_seq = 0u;
                        g_try4_capture_remaining_before = 0u;
                        write_step_record(write_call_seq, request_sector, remain, attempt, path, rc);
                        if (rc == 0) {
                            if (attempt == 3u)
                                try3_success_record_capture(regs, NULL, write_call_seq, request_sector, remain, attempt, rc);
                            g_perf_mw_successes += 1u;
                            g_perf_mw_ok_sectors += attempt;
                            if (attempt == 3u)
                                g_sdmmc.multi_write_try3_state = 2u;
                            else if (attempt == MULTI_WRITE_LARGE8_SECTORS)
                                g_sdmmc.multi_write_try8_state = 2u;
                            else if (attempt == MULTI_WRITE_LARGE16_SECTORS)
                                g_sdmmc.multi_write_try16_state = 2u;
                            else if (attempt == MULTI_WRITE_LARGE32_SECTORS)
                                g_sdmmc.multi_write_try32_state = 2u;
                            else if (attempt == MULTI_WRITE_LARGE64_SECTORS)
                                g_sdmmc.multi_write_try64_state = 2u;
                            done += attempt;
                            multi_ok = 1;
                            break;
                        }

                        g_perf_mw_failures += 1u;
                        g_perf_last_mw_rc = (uint32_t)rc;
                        if (attempt == 3u)
                            g_sdmmc.multi_write_try3_state = 1u;
                        else if (attempt == MULTI_WRITE_LARGE8_SECTORS)
                            g_sdmmc.multi_write_try8_state = 1u;
                        else if (attempt == MULTI_WRITE_LARGE16_SECTORS)
                            g_sdmmc.multi_write_try16_state = 1u;
                        else if (attempt == MULTI_WRITE_LARGE32_SECTORS)
                            g_sdmmc.multi_write_try32_state = 1u;
                        else if (attempt == MULTI_WRITE_LARGE64_SECTORS)
                            g_sdmmc.multi_write_try64_state = 1u;
                    }

                    if (multi_ok != 0)
                        continue;

                    g_sdmmc.multi_write_enabled = 0u;
                }
            }

            rc = write_single_sector_raw(regs, sector + done, (const uint32_t*)(const void*)(src + (done * SECTOR_SIZE_BYTES)));
            write_step_record(write_call_seq, sector + done, remain, 1u, WRITE_STEP_PATH_SINGLE, rc);
            if (rc != 0) {
                write_call_record_finish(write_call_index, rc);
                return rc;
            }
            g_perf_sw_sectors += 1u;
            done += 1u;
        }
        write_call_record_finish(write_call_index, 0);
        return 0;
    }

    for (i = 0; i < count; ++i) {
        copy_bytes(g_sector_bounce, src + (i * SECTOR_SIZE_BYTES), SECTOR_SIZE_BYTES);
        rc = write_single_sector_raw(regs, sector + i, g_sector_bounce);
        write_step_record(write_call_seq, sector + i, count - i, 1u, WRITE_STEP_PATH_BOUNCE_SINGLE, rc);
        if (rc != 0) {
            write_call_record_finish(write_call_index, rc);
            return rc;
        }
        g_perf_sw_sectors += 1u;
    }

    write_call_record_finish(write_call_index, 0);
    return 0;
}

int fatfs_3ds_sdmmc_sync(void)
{
    if (!g_sdmmc.initialized)
        return 0;

    return wait_card_not_busy(sdmmc_regs(), WAIT_TIMEOUT_LONG);
}

int fatfs_3ds_sdmmc_get_sector_count(uint32_t *out_sector_count)
{
    if (out_sector_count == NULL)
        return -50;

    if (!g_sdmmc.initialized) {
        int rc = fatfs_3ds_sdmmc_init();
        if (rc != 0)
            return rc;
    }

    if (g_sdmmc.sector_count == 0u)
        return -51;

    *out_sector_count = g_sdmmc.sector_count;
    return 0;
}

int fatfs_3ds_sdmmc_get_sector_size(uint16_t *out_sector_size)
{
    if (out_sector_size == NULL)
        return -60;

    *out_sector_size = (uint16_t)SECTOR_SIZE_BYTES;
    return 0;
}

int fatfs_3ds_sdmmc_get_erase_block_size(uint32_t *out_erase_block_size)
{
    if (out_erase_block_size == NULL)
        return -70;

    *out_erase_block_size = 1u;
    return 0;
}

int fatfs_3ds_sdmmc_get_perf(uint32_t *out_mw_attempts, uint32_t *out_mw_successes,
                             uint32_t *out_mw_failures, uint32_t *out_mw_ok_sectors,
	                         uint32_t *out_sw_sectors, uint32_t *out_last_mw_rc,
	                         uint32_t *out_flat_attempts, uint32_t *out_flat_successes,
	                         uint32_t *out_flat_failures, uint64_t *out_wait_tx_ms,
	                         uint64_t *out_fifo_ms, uint64_t *out_data_end_ms, uint64_t *out_busy_ms)
{
    if (out_mw_attempts)
        *out_mw_attempts = g_perf_mw_attempts;
    if (out_mw_successes)
        *out_mw_successes = g_perf_mw_successes;
    if (out_mw_failures)
        *out_mw_failures = g_perf_mw_failures;
    if (out_mw_ok_sectors)
        *out_mw_ok_sectors = g_perf_mw_ok_sectors;
    if (out_sw_sectors)
        *out_sw_sectors = g_perf_sw_sectors;
    if (out_last_mw_rc)
        *out_last_mw_rc = g_perf_last_mw_rc;
    if (out_flat_attempts)
        *out_flat_attempts = g_perf_flat_attempts;
    if (out_flat_successes)
        *out_flat_successes = g_perf_flat_successes;
    if (out_flat_failures)
        *out_flat_failures = g_perf_flat_failures;
    if (out_wait_tx_ms)
        *out_wait_tx_ms = perf_ticks_to_ms(g_perf_wait_tx_ticks);
    if (out_fifo_ms)
        *out_fifo_ms = perf_ticks_to_ms(g_perf_fifo_ticks);
    if (out_data_end_ms)
        *out_data_end_ms = perf_ticks_to_ms(g_perf_data_end_ticks);
    if (out_busy_ms)
        *out_busy_ms = perf_ticks_to_ms(g_perf_busy_ticks);
    return 0;
}

int fatfs_3ds_sdmmc_get_diag(fatfs_3ds_sdmmc_diag_record_t *out_records, uint32_t max_records, uint32_t *out_count, uint32_t *out_overflow)
{
    uint32_t i;
    uint32_t count = g_data_end_diag_count;

    if (out_count != NULL)
        *out_count = count;
    if (out_overflow != NULL)
        *out_overflow = g_data_end_diag_overflow;

    if (out_records == NULL || max_records == 0u)
        return 0;

    if (count > max_records)
        count = max_records;

    for (i = 0u; i < count; ++i)
        out_records[i] = g_data_end_diag_records[i];

    return 0;
}

int fatfs_3ds_sdmmc_get_wait_trace(fatfs_3ds_sdmmc_wait_trace_record_t *out_records, uint32_t max_records, uint32_t *out_count, uint32_t *out_overflow)
{
    uint32_t i;
    uint32_t count = g_data_end_wait_trace_count;

    if (out_count != NULL)
        *out_count = count;
    if (out_overflow != NULL)
        *out_overflow = g_data_end_wait_trace_overflow;

    if (out_records == NULL || max_records == 0u)
        return 0;

    if (count > max_records)
        count = max_records;

    for (i = 0u; i < count; ++i)
        out_records[i] = g_data_end_wait_trace_records[i];

    return 0;
}

int fatfs_3ds_sdmmc_get_data_end_wait_records(fatfs_3ds_sdmmc_data_end_wait_record_t *out_records, uint32_t max_records, uint32_t *out_count, uint32_t *out_overflow)
{
    uint32_t i;
    uint32_t count = g_data_end_wait_detail_count;

    if (out_count != NULL)
        *out_count = count;
    if (out_overflow != NULL)
        *out_overflow = g_data_end_wait_detail_overflow;

    if (out_records == NULL || max_records == 0u)
        return 0;

    if (count > max_records)
        count = max_records;

    for (i = 0u; i < count; ++i)
        out_records[i] = g_data_end_wait_detail_records[i];

    return 0;
}

int fatfs_3ds_sdmmc_get_transfer_context_records(fatfs_3ds_sdmmc_transfer_context_record_t *out_records, uint32_t max_records, uint32_t *out_count, uint32_t *out_overflow)
{
    uint32_t i;
    uint32_t count = g_transfer_context_count;

    if (out_count != NULL)
        *out_count = count;
    if (out_overflow != NULL)
        *out_overflow = g_transfer_context_overflow;

    if (out_records == NULL || max_records == 0u)
        return 0;

    if (count > max_records)
        count = max_records;

    for (i = 0u; i < count; ++i)
        out_records[i] = g_transfer_context_records[i];

    return 0;
}

void fatfs_3ds_sdmmc_set_user_write_context(uint32_t seq, uint32_t file_offset_lo, uint32_t file_offset_hi, uint32_t requested_bytes)
{
    g_user_write_seq = seq;
    g_user_write_offset_lo = file_offset_lo;
    g_user_write_offset_hi = file_offset_hi;
    g_user_write_requested_bytes = requested_bytes;
}

int fatfs_3ds_sdmmc_get_write_call_records(fatfs_3ds_sdmmc_write_call_record_t *out_records, uint32_t max_records, uint32_t *out_count, uint32_t *out_overflow)
{
    uint32_t i;
    uint32_t count = g_write_call_count;

    if (out_count != NULL)
        *out_count = count;
    if (out_overflow != NULL)
        *out_overflow = g_write_call_overflow;

    if (out_records == NULL || max_records == 0u)
        return 0;

    if (count > max_records)
        count = max_records;

    for (i = 0u; i < count; ++i)
        out_records[i] = g_write_call_records[i];

    return 0;
}

int fatfs_3ds_sdmmc_get_write_step_records(fatfs_3ds_sdmmc_write_step_record_t *out_records, uint32_t max_records, uint32_t *out_count, uint32_t *out_overflow)
{
    uint32_t i;
    uint32_t count = g_write_step_count;

    if (out_count != NULL)
        *out_count = count;
    if (out_overflow != NULL)
        *out_overflow = g_write_step_overflow;

    if (out_records == NULL || max_records == 0u)
        return 0;

    if (count > max_records)
        count = max_records;

    for (i = 0u; i < count; ++i)
        out_records[i] = g_write_step_records[i];

    return 0;
}

int fatfs_3ds_sdmmc_get_try4_failure_records(fatfs_3ds_sdmmc_try4_failure_record_t *out_records, uint32_t max_records, uint32_t *out_count, uint32_t *out_overflow)
{
    uint32_t i;
    uint32_t count = g_try4_failure_count;

    if (out_count != NULL)
        *out_count = count;
    if (out_overflow != NULL)
        *out_overflow = g_try4_failure_overflow;

    if (out_records == NULL || max_records == 0u)
        return 0;

    if (count > max_records)
        count = max_records;

    for (i = 0u; i < count; ++i)
        out_records[i] = g_try4_failure_records[i];

    return 0;
}

int fatfs_3ds_sdmmc_get_try3_success_records(fatfs_3ds_sdmmc_try4_failure_record_t *out_records, uint32_t max_records, uint32_t *out_count, uint32_t *out_overflow)
{
    uint32_t i;
    uint32_t count = g_try3_success_count;

    if (out_count != NULL)
        *out_count = count;
    if (out_overflow != NULL)
        *out_overflow = g_try3_success_overflow;

    if (out_records == NULL || max_records == 0u)
        return 0;

    if (count > max_records)
        count = max_records;

    for (i = 0u; i < count; ++i)
        out_records[i] = g_try3_success_records[i];

    return 0;
}

int fatfs_3ds_sdmmc_get_wait_summary(fatfs_3ds_sdmmc_wait_summary_t *out_summary)
{
    if (out_summary == NULL)
        return -71;

    *out_summary = g_wait_summary;
    return 0;
}

static void warmup_info_refresh_terminal_status(fatfs_3ds_sdmmc_warmup_info_t *info)
{
    uint32_t i;
    uint32_t seq;
    uint32_t fallback_status;
    uint32_t fallback_err_status;
    uint8_t fallback_valid;

    if (info == NULL)
        return;

    if (info->attempted == 0u || info->seq == 0u)
        return;

    seq = info->seq;

    for (i = g_data_end_wait_detail_count; i > 0u; --i) {
        const fatfs_3ds_sdmmc_data_end_wait_record_t *rec = &g_data_end_wait_detail_records[i - 1u];

        if (rec->seq != seq)
            continue;

        info->status = rec->status;
        info->err_status = rec->err_status;
        return;
    }

    fallback_status = info->status;
    fallback_err_status = info->err_status;
    fallback_valid = 0u;

    for (i = g_data_end_diag_count; i > 0u; --i) {
        const fatfs_3ds_sdmmc_diag_record_t *rec = &g_data_end_diag_records[i - 1u];

        if (rec->seq != seq)
            continue;

        if (rec->phase == DATA_END_DIAG_PHASE_POST_BUSY || rec->phase == DATA_END_DIAG_PHASE_POST_DE) {
            info->status = rec->status;
            info->err_status = rec->err_status;
            return;
        }

        if (fallback_valid == 0u) {
            fallback_status = rec->status;
            fallback_err_status = rec->err_status;
            fallback_valid = 1u;
        }
    }

    if (fallback_valid != 0u) {
        info->status = fallback_status;
        info->err_status = fallback_err_status;
    }
}

int fatfs_3ds_sdmmc_get_warmup_info(fatfs_3ds_sdmmc_warmup_info_t *out_info)
{
    if (out_info == NULL)
        return -72;

    *out_info = g_warmup_info;
    warmup_info_refresh_terminal_status(out_info);
    return 0;
}

int fatfs_3ds_sdmmc_get_debug(uint32_t *out_last_status, uint32_t *out_last_error, uint32_t *out_last_ocr, uint32_t *out_sector_count, uint32_t *out_rca, uint32_t *out_flags)
{
    uint32_t flags = 0u;

    if (g_sdmmc.present)
        flags |= SDMMC_DEBUG_FLAG_PRESENT;
    if (g_sdmmc.initialized)
        flags |= SDMMC_DEBUG_FLAG_INITIALIZED;
    if (g_sdmmc.high_capacity)
        flags |= SDMMC_DEBUG_FLAG_HIGH_CAPACITY;
    if (g_sdmmc.write_protected)
        flags |= SDMMC_DEBUG_FLAG_WRITE_PROTECTED;

    if (out_last_status)
        *out_last_status = g_sdmmc.last_status;
    if (out_last_error)
        *out_last_error = g_sdmmc.last_error;
    if (out_last_ocr)
        *out_last_ocr = g_sdmmc.last_ocr;
    if (out_sector_count)
        *out_sector_count = g_sdmmc.sector_count;
    if (out_rca)
        *out_rca = (uint32_t)g_sdmmc.rca;
    if (out_flags)
        *out_flags = flags;

    return 0;
}
