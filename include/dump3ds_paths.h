// SPDX-License-Identifier: Apache-2.0
#ifndef DUMP3DS_PATHS_H
#define DUMP3DS_PATHS_H

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

void dump3ds_build_path_from_initial(const uint8_t *initial_data, char *out, uint32_t cap);
void dump3ds_build_segment_path(const char *base_path, uint32_t segment_index, bool split, char *out, uint32_t cap);

#ifdef __cplusplus
}
#endif

#endif
