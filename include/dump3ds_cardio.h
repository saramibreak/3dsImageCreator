// SPDX-License-Identifier: Apache-2.0
/* Card I/O boundary used by the header report module.
 * Public basis: GBATEK documents the NTRCARD-to-CTRCARD transition, 16-byte
 * CTRCARD commands, and byte-addressed card reads. The functions here hide
 * the low-level command transport from the NCSD/NCCH report writer.
 */
#ifndef DUMP3DS_CARDIO_H
#define DUMP3DS_CARDIO_H

#include "ff.h"
#include <stdint.h>

int dump3ds_read_bf_window(uint32_t byte_address,
                           uint8_t *dst,
                           uint32_t byte_count,
                           uint32_t *out_words_read,
                           uint32_t *out_idle_rd,
                           uint32_t *out_start_rd,
                           uint32_t *out_final_rd);

int dump3ds_reenter_secure(uint32_t *initial_data, uint32_t *id1, uint32_t *id2);

void ctrcard0_bus_recover(void);

#endif
