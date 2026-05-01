// SPDX-License-Identifier: Apache-2.0
/* Helpers for interpreting NCSD/NCCH/ExeFS/RomFS public formats.
 * Public basis: media-unit fields, NCCH content crypto flags, IVFC/RomFS level
 * layout, and ExeFS/RomFS tables follow 3dbrew/GBATEK. Extra CTR variants are
 * diagnostic probes retained to document which interpretation matched hardware.
 */
#include "dump3ds_formats.h"

uint32_t pack_le32_from_bytes(const BYTE *p)
{
    return ((uint32_t)p[0]) |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

uint16_t pack_le16_from_bytes(const BYTE *p)
{
    return (uint16_t)(((uint16_t)p[0]) |
                      ((uint16_t)p[1] << 8));
}

uint64_t pack_le64_from_bytes(const BYTE *p)
{
    return ((uint64_t)p[0]) |
           ((uint64_t)p[1] << 8) |
           ((uint64_t)p[2] << 16) |
           ((uint64_t)p[3] << 24) |
           ((uint64_t)p[4] << 32) |
           ((uint64_t)p[5] << 40) |
           ((uint64_t)p[6] << 48) |
           ((uint64_t)p[7] << 56);
}

/* Map NCCH crypto flags to candidate content keyslots using public NCCH
 * descriptions. Unknown values are reported as unknown rather than guessed.
 */
uint32_t dump3ds_ncch_content_keyslot_guess(const ncch_header_copy_t *ncch, bool *out_known)
{
    uint32_t slot = 0xFFFFFFFFu;
    bool known = false;

    if (ncch) {
        switch ((uint32_t)ncch->crypto_2nd_keyslot) {
        case 0x00u:
            slot = 0x2Cu;
            known = true;
            break;
        case 0x01u:
            slot = 0x25u;
            known = true;
            break;
        case 0x0Au:
            slot = 0x18u;
            known = true;
            break;
        case 0x0Bu:
            slot = 0x1Bu;
            known = true;
            break;
        default:
            break;
        }
    }

    if (out_known)
        *out_known = known;
    return slot;
}

/* Build the default NCCH CTR for a section. Public NCCH docs define the v1
 * offset-based form and the newer partition-id plus section-id form.
 */
void dump3ds_build_ncch_ctr_guess(const ncch_header_copy_t *ncch,
                                         uint32_t region_offset_bytes,
                                         BYTE region_magic,
                                         BYTE out_ctr[0x10])
{
    uint32_t version;
    uint32_t i;

    if (!out_ctr)
        return;

    for (i = 0u; i < 0x10u; ++i)
        out_ctr[i] = 0u;

    if (!ncch)
        return;

    version = (uint32_t)pack_le16_from_bytes(ncch->version);
    if (version == 1u) {
        for (i = 0u; i < 8u; ++i)
            out_ctr[i] = ncch->partition_id[i];
        out_ctr[12] = (BYTE)((region_offset_bytes >> 24) & 0xFFu);
        out_ctr[13] = (BYTE)((region_offset_bytes >> 16) & 0xFFu);
        out_ctr[14] = (BYTE)((region_offset_bytes >> 8) & 0xFFu);
        out_ctr[15] = (BYTE)((region_offset_bytes >> 0) & 0xFFu);
    } else {
        for (i = 0u; i < 8u; ++i)
            out_ctr[i] = ncch->partition_id[7u - i];
        out_ctr[8] = region_magic;
    }
}

static void dump3ds_add_unique_u32(uint32_t *values, uint32_t *count, uint32_t cap, uint32_t value)
{
    uint32_t i;

    if (!values || !count || *count >= cap)
        return;

    for (i = 0u; i < *count; ++i) {
        if (values[i] == value)
            return;
    }

    values[*count] = value;
    *count = *count + 1u;
}

/* Keep diagnostic alternatives alongside the public-flag-derived keyslot so
 * TXT output can prove which candidate produced valid ExeFS/RomFS structures.
 */
uint32_t dump3ds_collect_ncch_keyslot_candidates(const ncch_header_copy_t *ncch,
                                                        uint32_t out_slots[8])
{
    uint32_t count = 0u;
    uint32_t guessed_slot;
    bool known = false;

    if (!out_slots)
        return 0u;

    guessed_slot = dump3ds_ncch_content_keyslot_guess(ncch, &known);
    if (known)
        dump3ds_add_unique_u32(out_slots, &count, 8u, guessed_slot);

    dump3ds_add_unique_u32(out_slots, &count, 8u, 0x2Cu);
    dump3ds_add_unique_u32(out_slots, &count, 8u, 0x25u);
    dump3ds_add_unique_u32(out_slots, &count, 8u, 0x18u);
    dump3ds_add_unique_u32(out_slots, &count, 8u, 0x1Bu);

    return count;
}

const char *dump3ds_get_ncch_ctr_variant_name(uint32_t variant)
{
    switch (variant) {
    case 0u:
        return "version_default";
    case 1u:
        return "version_alt_order";
    case 2u:
        return "force_v2_pid_rev_region8";
    case 3u:
        return "force_v2_pid_norm_region8";
    case 4u:
        return "force_v1_pid_norm_off_be";
    case 5u:
        return "force_v1_pid_rev_off_be";
    case 6u:
        return "force_v1_pid_norm_off_le";
    case 7u:
        return "force_v1_pid_rev_off_le";
    case 8u:
        return "force_v2_pid_rev_region15";
    case 9u:
        return "force_v2_pid_norm_region15";
    case 10u:
        return "force_v1_pid_norm_mu_be";
    case 11u:
        return "force_v1_pid_rev_mu_be";
    case 12u:
        return "force_v1_pid_norm_mu_le";
    case 13u:
        return "force_v1_pid_rev_mu_le";
    case 14u:
        return "force_v2_pid_rev_region12";
    case 15u:
        return "force_v2_pid_norm_region12";
    default:
        return "unknown";
    }
}

/* Diagnostic CTR variants. variant 0 is the public-format interpretation; the
 * others document hardware-validation probes and should remain diagnostic.
 */
void dump3ds_build_ncch_ctr_variant(const ncch_header_copy_t *ncch,
                                           uint32_t region_offset_bytes,
                                           BYTE region_magic,
                                           uint32_t variant,
                                           BYTE out_ctr[0x10])
{
    uint32_t i;

    if (!out_ctr)
        return;

    for (i = 0u; i < 0x10u; ++i)
        out_ctr[i] = 0u;

    if (!ncch)
        return;

    switch (variant) {
    case 0u:
        dump3ds_build_ncch_ctr_guess(ncch, region_offset_bytes, region_magic, out_ctr);
        break;
    case 1u:
        if ((uint32_t)pack_le16_from_bytes(ncch->version) == 1u) {
            for (i = 0u; i < 8u; ++i)
                out_ctr[i] = ncch->partition_id[7u - i];
            out_ctr[12] = (BYTE)((region_offset_bytes >> 24) & 0xFFu);
            out_ctr[13] = (BYTE)((region_offset_bytes >> 16) & 0xFFu);
            out_ctr[14] = (BYTE)((region_offset_bytes >> 8) & 0xFFu);
            out_ctr[15] = (BYTE)((region_offset_bytes >> 0) & 0xFFu);
        } else {
            for (i = 0u; i < 8u; ++i)
                out_ctr[i] = ncch->partition_id[i];
            out_ctr[8] = region_magic;
        }
        break;
    case 2u:
        for (i = 0u; i < 8u; ++i)
            out_ctr[i] = ncch->partition_id[7u - i];
        out_ctr[8] = region_magic;
        break;
    case 3u:
        for (i = 0u; i < 8u; ++i)
            out_ctr[i] = ncch->partition_id[i];
        out_ctr[8] = region_magic;
        break;
    case 4u:
        for (i = 0u; i < 8u; ++i)
            out_ctr[i] = ncch->partition_id[i];
        out_ctr[12] = (BYTE)((region_offset_bytes >> 24) & 0xFFu);
        out_ctr[13] = (BYTE)((region_offset_bytes >> 16) & 0xFFu);
        out_ctr[14] = (BYTE)((region_offset_bytes >> 8) & 0xFFu);
        out_ctr[15] = (BYTE)((region_offset_bytes >> 0) & 0xFFu);
        break;
    case 5u:
        for (i = 0u; i < 8u; ++i)
            out_ctr[i] = ncch->partition_id[7u - i];
        out_ctr[12] = (BYTE)((region_offset_bytes >> 24) & 0xFFu);
        out_ctr[13] = (BYTE)((region_offset_bytes >> 16) & 0xFFu);
        out_ctr[14] = (BYTE)((region_offset_bytes >> 8) & 0xFFu);
        out_ctr[15] = (BYTE)((region_offset_bytes >> 0) & 0xFFu);
        break;
    case 6u:
        for (i = 0u; i < 8u; ++i)
            out_ctr[i] = ncch->partition_id[i];
        out_ctr[12] = (BYTE)((region_offset_bytes >> 0) & 0xFFu);
        out_ctr[13] = (BYTE)((region_offset_bytes >> 8) & 0xFFu);
        out_ctr[14] = (BYTE)((region_offset_bytes >> 16) & 0xFFu);
        out_ctr[15] = (BYTE)((region_offset_bytes >> 24) & 0xFFu);
        break;
    case 7u:
        for (i = 0u; i < 8u; ++i)
            out_ctr[i] = ncch->partition_id[7u - i];
        out_ctr[12] = (BYTE)((region_offset_bytes >> 0) & 0xFFu);
        out_ctr[13] = (BYTE)((region_offset_bytes >> 8) & 0xFFu);
        out_ctr[14] = (BYTE)((region_offset_bytes >> 16) & 0xFFu);
        out_ctr[15] = (BYTE)((region_offset_bytes >> 24) & 0xFFu);
        break;
    case 8u:
        for (i = 0u; i < 8u; ++i)
            out_ctr[i] = ncch->partition_id[7u - i];
        out_ctr[15] = region_magic;
        break;
    case 9u:
        for (i = 0u; i < 8u; ++i)
            out_ctr[i] = ncch->partition_id[i];
        out_ctr[15] = region_magic;
        break;
    case 10u: {
        uint32_t region_offset_media_units = region_offset_bytes >> 9;
        for (i = 0u; i < 8u; ++i)
            out_ctr[i] = ncch->partition_id[i];
        out_ctr[12] = (BYTE)((region_offset_media_units >> 24) & 0xFFu);
        out_ctr[13] = (BYTE)((region_offset_media_units >> 16) & 0xFFu);
        out_ctr[14] = (BYTE)((region_offset_media_units >> 8) & 0xFFu);
        out_ctr[15] = (BYTE)((region_offset_media_units >> 0) & 0xFFu);
        break;
    }
    case 11u: {
        uint32_t region_offset_media_units = region_offset_bytes >> 9;
        for (i = 0u; i < 8u; ++i)
            out_ctr[i] = ncch->partition_id[7u - i];
        out_ctr[12] = (BYTE)((region_offset_media_units >> 24) & 0xFFu);
        out_ctr[13] = (BYTE)((region_offset_media_units >> 16) & 0xFFu);
        out_ctr[14] = (BYTE)((region_offset_media_units >> 8) & 0xFFu);
        out_ctr[15] = (BYTE)((region_offset_media_units >> 0) & 0xFFu);
        break;
    }
    case 12u: {
        uint32_t region_offset_media_units = region_offset_bytes >> 9;
        for (i = 0u; i < 8u; ++i)
            out_ctr[i] = ncch->partition_id[i];
        out_ctr[12] = (BYTE)((region_offset_media_units >> 0) & 0xFFu);
        out_ctr[13] = (BYTE)((region_offset_media_units >> 8) & 0xFFu);
        out_ctr[14] = (BYTE)((region_offset_media_units >> 16) & 0xFFu);
        out_ctr[15] = (BYTE)((region_offset_media_units >> 24) & 0xFFu);
        break;
    }
    case 13u: {
        uint32_t region_offset_media_units = region_offset_bytes >> 9;
        for (i = 0u; i < 8u; ++i)
            out_ctr[i] = ncch->partition_id[7u - i];
        out_ctr[12] = (BYTE)((region_offset_media_units >> 0) & 0xFFu);
        out_ctr[13] = (BYTE)((region_offset_media_units >> 8) & 0xFFu);
        out_ctr[14] = (BYTE)((region_offset_media_units >> 16) & 0xFFu);
        out_ctr[15] = (BYTE)((region_offset_media_units >> 24) & 0xFFu);
        break;
    }
    case 14u:
        for (i = 0u; i < 8u; ++i)
            out_ctr[i] = ncch->partition_id[7u - i];
        out_ctr[12] = region_magic;
        break;
    case 15u:
        for (i = 0u; i < 8u; ++i)
            out_ctr[i] = ncch->partition_id[i];
        out_ctr[12] = region_magic;
        break;
    default:
        dump3ds_build_ncch_ctr_guess(ncch, region_offset_bytes, region_magic, out_ctr);
        break;
    }
}

static uint64_t dump3ds_align_up_u64(uint64_t value, uint64_t align)
{
    if (align == 0u)
        return value;
    return (value + align - 1u) & ~(align - 1u);
}

/* RomFS Level3 is not located directly at the logical offset field in the
 * IVFC header; public RomFS notes place it after the IVFC header/master hash,
 * aligned to the Level3 block size.
 */
uint64_t dump3ds_romfs_level3_physical_offset(const romfs_ivfc_header_t *ivfc)
{
    uint32_t master_hash_size;
    uint32_t block_size_log2;
    uint64_t block_size;

    if (!ivfc)
        return 0u;

    master_hash_size = pack_le32_from_bytes(ivfc->master_hash_size);
    block_size_log2 = pack_le32_from_bytes(ivfc->level3_block_size_log2);
    if (block_size_log2 >= 63u)
        return 0u;

    block_size = 1ull << block_size_log2;
    return dump3ds_align_up_u64(0x60ull + (uint64_t)master_hash_size, block_size);
}
