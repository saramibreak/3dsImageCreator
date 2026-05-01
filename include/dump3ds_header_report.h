// SPDX-License-Identifier: Apache-2.0
/* TXT report generator for NCSD, NCCH, ExeFS and RomFS.
 * Public basis: the decoded member names and offsets are based on 3dbrew and
 * GBATEK file-format notes. Decryption/probe results are reported separately
 * as diagnostics because some AES register-order details are hardware-verified
 * rather than fully described by the public pages.
 */
#ifndef DUMP3DS_HEADER_REPORT_H
#define DUMP3DS_HEADER_REPORT_H

#include "ff.h"
#include <stdint.h>

FRESULT dump3ds_export_header_info_file(const char *base_path,
                                        const BYTE *header_chunk,
                                        uint32_t *initial_data_words,
                                        uint32_t *id1,
                                        uint32_t *id2);

#endif
