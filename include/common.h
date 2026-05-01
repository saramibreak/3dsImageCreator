// SPDX-License-Identifier: Apache-2.0
/* Shared ARM9->ARM11 status words.
 * This is a project-local mailbox layout, not a 3DS file-format structure.
 * It is intentionally small so the ARM11 UI can display status values that
 * ARM9 records during the card and SD transfer flow.
 */
#define SHARED_REPORT ((volatile uint32_t*)0x1FFBF000u)

enum {
    ST_BOOT            = 0x1000,
    ST_ARM9_ENTER      = 0x1001,
    ST_SLOT_PROBE      = 0x1010,
    ST_POWER_ON        = 0x1020,
    ST_NTR_READY       = 0x1030,
    ST_ID1_OK          = 0x1041,
    ST_ID2_OK          = 0x1042,
    ST_CTR_ENTERED     = 0x1050,
    ST_82_OK           = 0x1060,
    ST_82_CRC_WARN     = 0x1061,

    ST_ERR_PROBE       = 0xE010,
    ST_ERR_POWER       = 0xE020,
    ST_ERR_ID1         = 0xE041,
    ST_ERR_ID2         = 0xE042,
    ST_ERR_CTR         = 0xE050,
    ST_ERR_82          = 0xE060,
};
