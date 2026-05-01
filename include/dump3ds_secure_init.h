// SPDX-License-Identifier: Apache-2.0
/* 3DS gamecard secure-seed setup helpers.
 * Public basis: 3dbrew and GBATEK describe command 82h returning the NCSD
 * Initial Data block, retail keyslot 0x3B for AES-CCM seed decryption, the
 * development-card zero-key path, and the CTRCARD secure-seed registers.
 * Register ordering details not fully specified there are kept in the .c file
 * as retail-hardware-validated behavior.
 */
#ifndef DUMP3DS_SECURE_INIT_H
#define DUMP3DS_SECURE_INIT_H

#include <stdbool.h>
#include <stdint.h>

uint32_t dump3ds_secure_bswap32(uint32_t value);

int dump3ds_secure_load_seed(const uint32_t seed_words[4], bool enable_command_crypto);

int dump3ds_secure_prepare_seed_from_initial(const uint32_t initial_words[16],
                                             uint32_t card_id2,
                                             uint32_t out_seed_words[4],
                                             uint32_t *out_mac_valid);

#endif
