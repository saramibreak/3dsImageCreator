// SPDX-License-Identifier: Apache-2.0
/* Dump output path helpers.
 * These routines keep cart-title based file naming and split-file suffix
 * generation outside main.c. They do not touch card or SD controller state.
 */
#include "dump3ds_paths.h"
#include <stdint.h>
#include <stdbool.h>

void dump3ds_build_path_from_initial(const uint8_t *initial_data, char *out, uint32_t cap)
{
    static const char fallback[] = "0:/GAMECART.3DS";
    uint32_t i;
    uint32_t pos = 0u;
    uint32_t name_len = 0u;

    if (!out || cap == 0u)
        return;

    for (i = 0u; i < cap; ++i)
        out[i] = '\0';

    if (!initial_data || cap <= (uint32_t)sizeof(fallback)) {
        for (i = 0u; i + 1u < cap && fallback[i] != '\0'; ++i)
            out[i] = fallback[i];
        return;
    }
    out[pos++] = '0';
    out[pos++] = ':';
    out[pos++] = '/';

    for (i = 0u; i < 16u && pos + 5u < cap && name_len < 8u; ++i) {
        char c = (char)initial_data[0x150u + i];
        if (c == '\0')
            break;

        if ((c >= 'a') && (c <= 'z'))
            c = (char)(c - ('a' - 'A'));

        if (((c >= 'A') && (c <= 'Z')) || ((c >= '0') && (c <= '9'))) {
            out[pos++] = c;
            ++name_len;
        }
    }
    if (name_len == 0u) {
        for (i = 0u; i + 1u < cap && fallback[i] != '\0'; ++i)
            out[i] = fallback[i];
        return;
    }
    out[pos++] = '.';
    out[pos++] = '3';
    out[pos++] = 'D';
    out[pos++] = 'S';
    out[pos] = '\0';
}

void dump3ds_build_segment_path(const char *base_path, uint32_t segment_index, bool split, char *out, uint32_t cap)
{
    uint32_t i = 0u;
    uint32_t pos = 0u;

    if (!out || cap == 0u)
        return;

    while (pos + 1u < cap && base_path && base_path[i] != '\0')
        out[pos++] = base_path[i++];

    if (!split) {
        out[pos] = '\0';
        return;
    }

    if (pos + 4u < cap) {
        uint32_t suffix_index = segment_index + 1u;

        out[pos++] = '.';
        out[pos++] = (char)('0' + ((suffix_index / 100u) % 10u));
        out[pos++] = (char)('0' + ((suffix_index / 10u) % 10u));
        out[pos++] = (char)('0' + (suffix_index % 10u));
    }
    out[pos] = '\0';
}
