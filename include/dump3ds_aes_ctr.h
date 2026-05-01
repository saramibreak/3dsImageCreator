// SPDX-License-Identifier: Apache-2.0
/* Hardware AES-CTR helpers for NCCH section probes.
 * Public basis: 3dbrew/GBATEK document the 3DS AES register block, keyslots,
 * AES_IV/CTR use, and the NCCH section encryption model. The exact register
 * write ordering used here is validated by retail-hardware observations: the
 * decrypted ExeFS header exposes expected entries and the decrypted RomFS
 * header exposes the IVFC magic.
 */
#ifndef DUMP3DS_AES_CTR_H
#define DUMP3DS_AES_CTR_H

#include "ff.h"
#include <stdbool.h>
#include <stdint.h>

int dump3ds_aes_prepare_keyslot_y(uint32_t keyslot,
                                  const BYTE keyy[0x10],
                                  bool input_big_endian,
                                  bool input_normal_order);

int dump3ds_aes_crypt_ctr_range(uint32_t keyslot,
                                const BYTE keyy[0x10],
                                const BYTE initial_ctr[0x10],
                                uint64_t stream_offset_bytes,
                                const BYTE *src,
                                BYTE *dst,
                                uint32_t size,
                                bool io_big_endian,
                                bool io_normal_order,
                                bool ctr_little_endian);

#endif
