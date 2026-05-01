// SPDX-License-Identifier: Apache-2.0
/* Human-readable 3DS header and file-system report writer.
 * Public basis: NCSD, CardInfo, NCCH, ExeFS and RomFS member offsets follow
 * 3dbrew/GBATEK. Lines marked derived are calculated from those fields; lines
 * marked diagnostic are probe results or hardware-validation data.
 */
#include "dump3ds_header_report.h"
#include "dump3ds_aes_ctr.h"
#include "dump3ds_cardio.h"
#include "dump3ds_config.h"
#include "dump3ds_formats.h"
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

static BYTE g_dump3ds_romfs_level3_probe[DUMP3DS_ROMFS_LEVEL3_PROBE_SIZE] __attribute__((aligned(DUMP3DS_BUF_ALIGN)));
static BYTE g_dump3ds_romfs_level3_decrypt[DUMP3DS_ROMFS_LEVEL3_PROBE_SIZE] __attribute__((aligned(DUMP3DS_BUF_ALIGN)));

static void dump3ds_fill_bytes_ff(BYTE *dst, uint32_t len)
{
    uint32_t i;

    if (!dst)
        return;

    for (i = 0u; i < len; ++i)
        dst[i] = 0xFFu;
}

static int dump3ds_txt_append_char(char *dst, int pos, int cap, char c)
{
    if (pos + 1 < cap)
        dst[pos] = c;
    return pos + 1;
}

static int dump3ds_txt_append_str(char *dst, int pos, int cap, const char *s)
{
    while (s && *s != '\0') {
        pos = dump3ds_txt_append_char(dst, pos, cap, *s);
        ++s;
    }
    return pos;
}

static int dump3ds_txt_append_dec_u64(char *dst, int pos, int cap, uint64_t value)
{
    char digits[32];
    int count = 0;
    if (value == 0u) {
        digits[count++] = '0';
    } else {
        while (value != 0u && count < (int)sizeof(digits)) {
            digits[count++] = (char)('0' + (char)(value % 10u));
            value /= 10u;
        }
    }
    while (count-- > 0)
        pos = dump3ds_txt_append_char(dst, pos, cap, digits[count]);
    return pos;
}

static int dump3ds_txt_append_hex_byte(char *dst, int pos, int cap, BYTE value)
{
    static const char k_hex[] = "0123456789ABCDEF";
    pos = dump3ds_txt_append_char(dst, pos, cap, k_hex[(value >> 4) & 0x0F]);
    pos = dump3ds_txt_append_char(dst, pos, cap, k_hex[value & 0x0F]);
    return pos;
}

static int dump3ds_txt_append_hex_u16(char *dst, int pos, int cap, uint16_t value)
{
    pos = dump3ds_txt_append_hex_byte(dst, pos, cap, (BYTE)((value >> 8) & 0xFFu));
    pos = dump3ds_txt_append_hex_byte(dst, pos, cap, (BYTE)(value & 0xFFu));
    return pos;
}

static int dump3ds_txt_append_hex_u32(char *dst, int pos, int cap, uint32_t value)
{
    pos = dump3ds_txt_append_hex_byte(dst, pos, cap, (BYTE)((value >> 24) & 0xFFu));
    pos = dump3ds_txt_append_hex_byte(dst, pos, cap, (BYTE)((value >> 16) & 0xFFu));
    pos = dump3ds_txt_append_hex_byte(dst, pos, cap, (BYTE)((value >> 8) & 0xFFu));
    pos = dump3ds_txt_append_hex_byte(dst, pos, cap, (BYTE)(value & 0xFFu));
    return pos;
}

static int dump3ds_txt_append_hex_u64(char *dst, int pos, int cap, uint64_t value)
{
    pos = dump3ds_txt_append_hex_u32(dst, pos, cap, (uint32_t)(value >> 32));
    pos = dump3ds_txt_append_hex_u32(dst, pos, cap, (uint32_t)(value & 0xFFFFFFFFu));
    return pos;
}

static int dump3ds_txt_append_ascii_bytes(char *dst, int pos, int cap, const BYTE *data, uint32_t len)
{
    uint32_t i;
    pos = dump3ds_txt_append_char(dst, pos, cap, '"');
    for (i = 0u; i < len; ++i) {
        BYTE c = data[i];
        if (c == 0u)
            break;
        pos = dump3ds_txt_append_char(dst, pos, cap, (char)((c >= 0x20u && c <= 0x7Eu) ? c : '.'));
    }
    pos = dump3ds_txt_append_char(dst, pos, cap, '"');
    return pos;
}

static void dump3ds_txt_terminate(char *dst, int pos, int cap)
{
    if (cap <= 0)
        return;
    if (pos < 0)
        pos = 0;
    if (pos >= cap)
        pos = cap - 1;
    dst[pos] = '\0';
}

static FRESULT dump3ds_write_text(FIL *fp, const char *text)
{
    UINT bw = 0u;
    uint32_t len = 0u;
    FRESULT fr;
    while (text[len] != '\0')
        ++len;
    fr = f_write(fp, text, (UINT)len, &bw);
    if (fr != FR_OK)
        return fr;
    if (bw != (UINT)len)
        return FR_DISK_ERR;
    return FR_OK;
}

static FIL *g_dump3ds_txt_diag_fp = (FIL *)0;
static uint32_t g_dump3ds_txt_route_diagnostic = 0u;

static bool dump3ds_diagnostic_report_enabled(void)
{
#if DUMP3DS_ENABLE_DIAGNOSTIC_REPORT
    return true;
#else
    return false;
#endif
}

static bool dump3ds_txt_starts_with(const char *text, const char *prefix)
{
    uint32_t i = 0u;
    if (!text || !prefix)
        return false;
    while (prefix[i] != '\0') {
        if (text[i] != prefix[i])
            return false;
        ++i;
    }
    return true;
}

static FRESULT dump3ds_write_line_direct(FIL *fp, const char *text)
{
    FRESULT fr = dump3ds_write_text(fp, text);
    if (fr != FR_OK)
        return fr;
    return dump3ds_write_text(fp, "\r\n");
}

static FRESULT dump3ds_write_line(FIL *fp, const char *text)
{
    FIL *target = fp;
    if (dump3ds_txt_starts_with(text, "; diagnostic:")) {
        if (!dump3ds_diagnostic_report_enabled())
            return FR_OK;
        if (g_dump3ds_txt_route_diagnostic && g_dump3ds_txt_diag_fp)
            target = g_dump3ds_txt_diag_fp;
    }
    return dump3ds_write_line_direct(target, text);
}

static uint64_t g_dump3ds_txt_partition_base[8];
static uint64_t g_dump3ds_txt_exefs_base[8];
static uint64_t g_dump3ds_txt_romfs_base[8];
static uint64_t g_dump3ds_txt_romfs_level3_base[8];
static uint64_t g_dump3ds_txt_romfs_root_dir_base[8];
static uint64_t g_dump3ds_txt_romfs_root_first_child_dir_base[8];
static uint64_t g_dump3ds_txt_romfs_root_first_file_base[8];

static bool dump3ds_parse_decimal_u32_until(const char **pp, char stop_ch, uint32_t *out_value)
{
    const char *p = *pp;
    uint32_t value = 0u;
    bool any = false;

    while (*p >= '0' && *p <= '9') {
        value = (value * 10u) + (uint32_t)(*p - '0');
        ++p;
        any = true;
    }

    if (!any || *p != stop_ch)
        return false;

    *pp = p + 1;
    if (out_value)
        *out_value = value;
    return true;
}

static bool dump3ds_parse_section_index(const char *section, const char *prefix, uint32_t *out_index)
{
    const char *p;
    uint32_t index;
    uint32_t prefix_len;

    if (!section || !prefix)
        return false;

    prefix_len = (uint32_t)strlen(prefix);
    if (strncmp(section, prefix, prefix_len) != 0)
        return false;

    p = section + prefix_len;
    if (!dump3ds_parse_decimal_u32_until(&p, ']', &index))
        return false;
    if (*p != '\0' || index >= 8u)
        return false;

    if (out_index)
        *out_index = index;
    return true;
}

static bool dump3ds_parse_indexed_name(const char *name, const char *prefix, const char **out_after, uint32_t *out_index)
{
    const char *p;
    uint32_t index;
    uint32_t prefix_len;

    if (!name || !prefix)
        return false;

    prefix_len = (uint32_t)strlen(prefix);
    if (strncmp(name, prefix, prefix_len) != 0)
        return false;

    p = name + prefix_len;
    if (!dump3ds_parse_decimal_u32_until(&p, ']', &index))
        return false;

    if (out_after)
        *out_after = p;
    if (out_index)
        *out_index = index;
    return true;
}

static bool dump3ds_ncsd_member_offset(const char *name, uint64_t *out_offset)
{
    uint32_t index;
    const char *after;

    if (strcmp(name, "signature") == 0) { *out_offset = 0x000ull; return true; }
    if (strcmp(name, "magic_ascii") == 0 || strcmp(name, "magic_raw") == 0) { *out_offset = 0x100ull; return true; }
    if (strcmp(name, "image_size_media_units") == 0) { *out_offset = 0x104ull; return true; }
    if (strcmp(name, "media_id") == 0) { *out_offset = 0x108ull; return true; }
    if (strcmp(name, "partition_fs_type") == 0) { *out_offset = 0x110ull; return true; }
    if (strcmp(name, "partition_crypt_type") == 0) { *out_offset = 0x118ull; return true; }
    if (dump3ds_parse_indexed_name(name, "partition_table[", &after, &index) && index < 8u) {
        if (strcmp(after, ".offset_media_units") == 0) { *out_offset = 0x120ull + ((uint64_t)index * 8ull); return true; }
        if (strcmp(after, ".size_media_units") == 0) { *out_offset = 0x124ull + ((uint64_t)index * 8ull); return true; }
    }
    if (strcmp(name, "exheader_sha256") == 0) { *out_offset = 0x160ull; return true; }
    if (strcmp(name, "additional_header_size") == 0) { *out_offset = 0x180ull; return true; }
    if (strcmp(name, "sector_zero_offset") == 0) { *out_offset = 0x184ull; return true; }
    if (strcmp(name, "backup_write_wait_time") == 0) { *out_offset = 0x188ull; return true; }
    if (strcmp(name, "save_crypto_method") == 0) { *out_offset = 0x189ull; return true; }
    if (strcmp(name, "partition_flag_18a") == 0) { *out_offset = 0x18Aull; return true; }
    if (strcmp(name, "media_card_device_sdk3") == 0) { *out_offset = 0x18Bull; return true; }
    if (strcmp(name, "media_platform_index") == 0) { *out_offset = 0x18Cull; return true; }
    if (strcmp(name, "media_type_index") == 0) { *out_offset = 0x18Dull; return true; }
    if (strcmp(name, "media_unit_size_shift") == 0) { *out_offset = 0x18Eull; return true; }
    if (strcmp(name, "media_card_device_sdk2") == 0) { *out_offset = 0x18Full; return true; }
    if (dump3ds_parse_indexed_name(name, "partition_id_table[", &after, &index) && index < 8u && *after == '\0') {
        *out_offset = 0x190ull + ((uint64_t)index * 8ull);
        return true;
    }
    if (strcmp(name, "reserved_1d0") == 0) { *out_offset = 0x1D0ull; return true; }
    if (strcmp(name, "reserved_1f0") == 0) { *out_offset = 0x1F0ull; return true; }
    if (strcmp(name, "card_device_flag_1fe") == 0) { *out_offset = 0x1FEull; return true; }
    if (strcmp(name, "card_device_flag_1ff") == 0) { *out_offset = 0x1FFull; return true; }

    return false;
}

static bool dump3ds_cardinfo_member_offset(const char *name, uint64_t *out_offset)
{
    if (strcmp(name, "writable_address_media_units") == 0) { *out_offset = 0x200ull; return true; }
    if (strcmp(name, "card_info_bitmask") == 0) { *out_offset = 0x204ull; return true; }
    if (strcmp(name, "reserved_208") == 0) { *out_offset = 0x208ull; return true; }
    if (strcmp(name, "filled_size") == 0) { *out_offset = 0x300ull; return true; }
    if (strcmp(name, "reserved_304") == 0) { *out_offset = 0x304ull; return true; }
    if (strcmp(name, "title_version") == 0) { *out_offset = 0x310ull; return true; }
    if (strcmp(name, "card_revision") == 0) { *out_offset = 0x312ull; return true; }
    if (strcmp(name, "reserved_314") == 0) { *out_offset = 0x314ull; return true; }
    if (strcmp(name, "cver_title_id") == 0) { *out_offset = 0x320ull; return true; }
    if (strcmp(name, "cver_title_version") == 0) { *out_offset = 0x328ull; return true; }
    if (strcmp(name, "reserved_32A") == 0) { *out_offset = 0x32Aull; return true; }
    return false;
}

static bool dump3ds_initialdata_member_offset(const char *name, uint64_t *out_offset)
{
    if (strcmp(name, "seed") == 0 || strcmp(name, "seed_title_id_le") == 0) { *out_offset = 0x1000ull; return true; }
    if (strcmp(name, "seed_reserved_08") == 0) { *out_offset = 0x1008ull; return true; }
    if (strcmp(name, "title_key_encrypted") == 0) { *out_offset = 0x1010ull; return true; }
    if (strcmp(name, "aes_ccm_mac") == 0) { *out_offset = 0x1020ull; return true; }
    if (strcmp(name, "aes_ccm_nonce") == 0) { *out_offset = 0x1030ull; return true; }
    if (strcmp(name, "reserved_03C") == 0) { *out_offset = 0x103Cull; return true; }
    if (strcmp(name, "ncch_header_copy") == 0) { *out_offset = 0x1100ull; return true; }
    return false;
}

static bool dump3ds_ncch_member_relative_offset(const char *name, uint64_t *out_offset)
{
    if (strcmp(name, "magic_ascii") == 0 || strcmp(name, "magic_raw") == 0) { *out_offset = 0x000ull; return true; }
    if (strcmp(name, "content_size_media_units") == 0) { *out_offset = 0x004ull; return true; }
    if (strcmp(name, "partition_id") == 0) { *out_offset = 0x008ull; return true; }
    if (strcmp(name, "maker_code_ascii") == 0 || strcmp(name, "maker_code_raw") == 0) { *out_offset = 0x010ull; return true; }
    if (strcmp(name, "version") == 0) { *out_offset = 0x012ull; return true; }
    if (strcmp(name, "seeddb_checksum") == 0) { *out_offset = 0x014ull; return true; }
    if (strcmp(name, "program_id") == 0) { *out_offset = 0x018ull; return true; }
    if (strcmp(name, "reserved_120") == 0) { *out_offset = 0x020ull; return true; }
    if (strcmp(name, "logo_region_hash") == 0) { *out_offset = 0x030ull; return true; }
    if (strcmp(name, "product_code_ascii") == 0 || strcmp(name, "product_code_raw") == 0) { *out_offset = 0x050ull; return true; }
    if (strcmp(name, "extended_header_hash") == 0) { *out_offset = 0x060ull; return true; }
    if (strcmp(name, "extended_header_size_minus_400") == 0) { *out_offset = 0x080ull; return true; }
    if (strcmp(name, "reserved_184") == 0) { *out_offset = 0x084ull; return true; }
    if (strcmp(name, "reserved_188_18A") == 0) { *out_offset = 0x088ull; return true; }
    if (strcmp(name, "crypto_2nd_keyslot") == 0) { *out_offset = 0x08Bull; return true; }
    if (strcmp(name, "content_platform") == 0) { *out_offset = 0x08Cull; return true; }
    if (strcmp(name, "content_type") == 0) { *out_offset = 0x08Dull; return true; }
    if (strcmp(name, "content_unit_size_shift") == 0) { *out_offset = 0x08Eull; return true; }
    if (strcmp(name, "flags_18F") == 0) { *out_offset = 0x08Full; return true; }
    if (strcmp(name, "plain_region_offset_media_units") == 0) { *out_offset = 0x090ull; return true; }
    if (strcmp(name, "plain_region_size_media_units") == 0) { *out_offset = 0x094ull; return true; }
    if (strcmp(name, "logo_region_offset_media_units") == 0) { *out_offset = 0x098ull; return true; }
    if (strcmp(name, "logo_region_size_media_units") == 0) { *out_offset = 0x09Cull; return true; }
    if (strcmp(name, "exefs_offset_media_units") == 0) { *out_offset = 0x0A0ull; return true; }
    if (strcmp(name, "exefs_total_size_media_units") == 0) { *out_offset = 0x0A4ull; return true; }
    if (strcmp(name, "exefs_header_size_media_units") == 0) { *out_offset = 0x0A8ull; return true; }
    if (strcmp(name, "reserved_1AC") == 0) { *out_offset = 0x0ACull; return true; }
    if (strcmp(name, "romfs_offset_media_units") == 0) { *out_offset = 0x0B0ull; return true; }
    if (strcmp(name, "romfs_total_size_media_units") == 0) { *out_offset = 0x0B4ull; return true; }
    if (strcmp(name, "romfs_header_size_media_units") == 0) { *out_offset = 0x0B8ull; return true; }
    if (strcmp(name, "reserved_1BC") == 0) { *out_offset = 0x0BCull; return true; }
    if (strcmp(name, "exefs_superblock_hash") == 0) { *out_offset = 0x0C0ull; return true; }
    if (strcmp(name, "romfs_superblock_hash") == 0) { *out_offset = 0x0E0ull; return true; }
    return false;
}

static bool dump3ds_exefs_member_relative_offset(const char *name, uint64_t *out_offset)
{
    uint32_t index;
    const char *after;

    if (strcmp(name, "exefs_first_0x200") == 0 || strcmp(name, "decrypted_exefs_first_0x200") == 0) {
        *out_offset = 0x000ull;
        return true;
    }

    if (dump3ds_parse_indexed_name(name, "raw[", &after, &index) ||
        dump3ds_parse_indexed_name(name, "decrypted[", &after, &index) ||
        dump3ds_parse_indexed_name(name, "raw.file_header[", &after, &index) ||
        dump3ds_parse_indexed_name(name, "decrypted.file_header[", &after, &index)) {
        if (index >= 10u)
            return false;
        if (strcmp(after, ".name_ascii") == 0 || strcmp(after, ".name_raw") == 0) { *out_offset = ((uint64_t)index * 0x10ull); return true; }
        if (strcmp(after, ".offset") == 0) { *out_offset = ((uint64_t)index * 0x10ull) + 0x08ull; return true; }
        if (strcmp(after, ".size") == 0) { *out_offset = ((uint64_t)index * 0x10ull) + 0x0Cull; return true; }
        if (strcmp(after, ".hash") == 0) { *out_offset = 0x0E0ull - ((uint64_t)index * 0x20ull); return true; }
    }

    return false;
}

static bool dump3ds_romfs_ivfc_member_relative_offset(const char *name, uint64_t *out_offset)
{
    if (strcmp(name, "romfs_first_0x200") == 0 || strcmp(name, "decrypted_romfs_first_0x200") == 0) { *out_offset = 0x00ull; return true; }
    if (strcmp(name, "ivfc_magic_ascii") == 0 || strcmp(name, "ivfc_magic_raw") == 0 ||
        strcmp(name, "decrypted_ivfc_magic_ascii") == 0 || strcmp(name, "decrypted_ivfc_magic_raw") == 0) { *out_offset = 0x00ull; return true; }
    if (strcmp(name, "ivfc_magic_number") == 0 || strcmp(name, "decrypted_ivfc_magic_number") == 0) { *out_offset = 0x04ull; return true; }
    if (strcmp(name, "master_hash_size") == 0 || strcmp(name, "decrypted_master_hash_size") == 0) { *out_offset = 0x08ull; return true; }
    if (strcmp(name, "level1_logical_offset") == 0 || strcmp(name, "decrypted_level1_logical_offset") == 0) { *out_offset = 0x0Cull; return true; }
    if (strcmp(name, "level1_hashdata_size") == 0 || strcmp(name, "decrypted_level1_hashdata_size") == 0) { *out_offset = 0x14ull; return true; }
    if (strcmp(name, "level1_block_size_log2") == 0 || strcmp(name, "decrypted_level1_block_size_log2") == 0) { *out_offset = 0x1Cull; return true; }
    if (strcmp(name, "level2_logical_offset") == 0 || strcmp(name, "decrypted_level2_logical_offset") == 0) { *out_offset = 0x24ull; return true; }
    if (strcmp(name, "level2_hashdata_size") == 0 || strcmp(name, "decrypted_level2_hashdata_size") == 0) { *out_offset = 0x2Cull; return true; }
    if (strcmp(name, "level2_block_size_log2") == 0 || strcmp(name, "decrypted_level2_block_size_log2") == 0) { *out_offset = 0x34ull; return true; }
    if (strcmp(name, "level3_logical_offset") == 0 || strcmp(name, "decrypted_level3_logical_offset") == 0) { *out_offset = 0x3Cull; return true; }
    if (strcmp(name, "level3_hashdata_size") == 0 || strcmp(name, "decrypted_level3_hashdata_size") == 0) { *out_offset = 0x44ull; return true; }
    if (strcmp(name, "level3_block_size_log2") == 0 || strcmp(name, "decrypted_level3_block_size_log2") == 0) { *out_offset = 0x4Cull; return true; }
    if (strcmp(name, "optional_info_size") == 0 || strcmp(name, "decrypted_optional_info_size") == 0) { *out_offset = 0x5Cull; return true; }
    return false;
}

static bool dump3ds_romfs_level3_member_relative_offset(const char *name, uint64_t *out_offset)
{
    if (strcmp(name, "level3_first_probe") == 0 || strcmp(name, "decrypted_level3_first_probe") == 0) { *out_offset = 0x00ull; return true; }
    if (strcmp(name, "level3_header_length") == 0 || strcmp(name, "decrypted_level3_header_length") == 0) { *out_offset = 0x00ull; return true; }
    if (strcmp(name, "dir_hash_table_offset") == 0 || strcmp(name, "decrypted_dir_hash_table_offset") == 0) { *out_offset = 0x04ull; return true; }
    if (strcmp(name, "dir_hash_table_length") == 0 || strcmp(name, "decrypted_dir_hash_table_length") == 0) { *out_offset = 0x08ull; return true; }
    if (strcmp(name, "dir_meta_table_offset") == 0 || strcmp(name, "decrypted_dir_meta_table_offset") == 0) { *out_offset = 0x0Cull; return true; }
    if (strcmp(name, "dir_meta_table_length") == 0 || strcmp(name, "decrypted_dir_meta_table_length") == 0) { *out_offset = 0x10ull; return true; }
    if (strcmp(name, "file_hash_table_offset") == 0 || strcmp(name, "decrypted_file_hash_table_offset") == 0) { *out_offset = 0x14ull; return true; }
    if (strcmp(name, "file_hash_table_length") == 0 || strcmp(name, "decrypted_file_hash_table_length") == 0) { *out_offset = 0x18ull; return true; }
    if (strcmp(name, "file_meta_table_offset") == 0 || strcmp(name, "decrypted_file_meta_table_offset") == 0) { *out_offset = 0x1Cull; return true; }
    if (strcmp(name, "file_meta_table_length") == 0 || strcmp(name, "decrypted_file_meta_table_length") == 0) { *out_offset = 0x20ull; return true; }
    if (strcmp(name, "file_data_offset") == 0 || strcmp(name, "decrypted_file_data_offset") == 0) { *out_offset = 0x24ull; return true; }
    return false;
}

static bool dump3ds_romfs_dir_meta_member_relative_offset(const char *after, uint64_t *out_offset)
{
    if (strcmp(after, ".parent_dir_offset") == 0) { *out_offset = 0x00ull; return true; }
    if (strcmp(after, ".sibling_dir_offset") == 0) { *out_offset = 0x04ull; return true; }
    if (strcmp(after, ".child_dir_offset") == 0) { *out_offset = 0x08ull; return true; }
    if (strcmp(after, ".first_file_offset") == 0) { *out_offset = 0x0Cull; return true; }
    if (strcmp(after, ".hash_sibling_offset") == 0) { *out_offset = 0x10ull; return true; }
    if (strcmp(after, ".name_length") == 0) { *out_offset = 0x14ull; return true; }
    if (strcmp(after, ".name_raw") == 0 || strcmp(after, ".name_ascii") == 0) { *out_offset = 0x18ull; return true; }
    return false;
}

static bool dump3ds_romfs_file_meta_member_relative_offset(const char *after, uint64_t *out_offset)
{
    if (strcmp(after, ".parent_dir_offset") == 0) { *out_offset = 0x00ull; return true; }
    if (strcmp(after, ".sibling_file_offset") == 0) { *out_offset = 0x04ull; return true; }
    if (strcmp(after, ".data_offset") == 0) { *out_offset = 0x08ull; return true; }
    if (strcmp(after, ".data_length") == 0) { *out_offset = 0x10ull; return true; }
    if (strcmp(after, ".hash_sibling_offset") == 0) { *out_offset = 0x18ull; return true; }
    if (strcmp(after, ".name_length") == 0) { *out_offset = 0x1Cull; return true; }
    if (strcmp(after, ".name_raw") == 0 || strcmp(after, ".name_ascii") == 0) { *out_offset = 0x20ull; return true; }
    return false;
}

/* Convert a printed member name back to its absolute CCI offset. This is
 * generated from the public structure offsets rather than from C offsetof(),
 * because some printed fields refer to copied NCCH headers or decrypted views.
 */
static bool dump3ds_lookup_txt_member_offset(const char *section, const char *name, uint64_t extra, uint64_t *out_offset)
{
    uint64_t rel;
    uint32_t index;

    if (!section || !name || !out_offset)
        return false;

    if (strcmp(section, "NCSD") == 0) {
        if (dump3ds_ncsd_member_offset(name, &rel)) { *out_offset = rel + extra; return true; }
        return false;
    }

    if (strcmp(section, "CardInfo") == 0) {
        if (dump3ds_cardinfo_member_offset(name, &rel)) { *out_offset = rel + extra; return true; }
        return false;
    }

    if (strcmp(section, "InitialData") == 0) {
        if (dump3ds_initialdata_member_offset(name, &rel)) { *out_offset = rel + extra; return true; }
        return false;
    }

    if (strcmp(section, "NCCH") == 0) {
        if (dump3ds_ncch_member_relative_offset(name, &rel)) { *out_offset = 0x1100ull + rel + extra; return true; }
        return false;
    }

    if (dump3ds_parse_section_index(section, "PartitionNCCH[", &index)) {
        if (strcmp(name, "signature") == 0) { *out_offset = g_dump3ds_txt_partition_base[index] + extra; return true; }
        if (dump3ds_ncch_member_relative_offset(name, &rel)) { *out_offset = g_dump3ds_txt_partition_base[index] + 0x100ull + rel + extra; return true; }
        return false;
    }

    if (dump3ds_parse_section_index(section, "PartitionExeFS[", &index)) {
        if (dump3ds_exefs_member_relative_offset(name, &rel)) { *out_offset = g_dump3ds_txt_exefs_base[index] + rel + extra; return true; }
        return false;
    }

    if (dump3ds_parse_section_index(section, "PartitionRomFS[", &index)) {
        const char *after;
        if (dump3ds_romfs_ivfc_member_relative_offset(name, &rel)) { *out_offset = g_dump3ds_txt_romfs_base[index] + rel + extra; return true; }
        if (dump3ds_romfs_level3_member_relative_offset(name, &rel)) { *out_offset = g_dump3ds_txt_romfs_level3_base[index] + rel + extra; return true; }
        if (strncmp(name, "decrypted_root_dir", 18u) == 0) {
            after = name + 18u;
            if (g_dump3ds_txt_romfs_root_dir_base[index] != 0u &&
                dump3ds_romfs_dir_meta_member_relative_offset(after, &rel)) {
                *out_offset = g_dump3ds_txt_romfs_root_dir_base[index] + rel + extra;
                return true;
            }
        }
        if (strncmp(name, "decrypted_root_first_child_dir", 30u) == 0) {
            after = name + 30u;
            if (g_dump3ds_txt_romfs_root_first_child_dir_base[index] != 0u &&
                dump3ds_romfs_dir_meta_member_relative_offset(after, &rel)) {
                *out_offset = g_dump3ds_txt_romfs_root_first_child_dir_base[index] + rel + extra;
                return true;
            }
        }
        if (strncmp(name, "decrypted_root_first_file", 25u) == 0) {
            after = name + 25u;
            if (g_dump3ds_txt_romfs_root_first_file_base[index] != 0u &&
                dump3ds_romfs_file_meta_member_relative_offset(after, &rel)) {
                *out_offset = g_dump3ds_txt_romfs_root_first_file_base[index] + rel + extra;
                return true;
            }
        }
        return false;
    }

    return false;
}

static int dump3ds_txt_append_offset_prefix(char *line, int pos, int cap, uint64_t offset)
{
    if (offset <= 0xFFFFFFFFull)
        pos = dump3ds_txt_append_hex_u32(line, pos, cap, (uint32_t)offset);
    else
        pos = dump3ds_txt_append_hex_u64(line, pos, cap, offset);
    pos = dump3ds_txt_append_char(line, pos, cap, 'h');
    pos = dump3ds_txt_append_char(line, pos, cap, ':');
    pos = dump3ds_txt_append_char(line, pos, cap, ' ');
    return pos;
}

/* The report deliberately separates real file-format members from calculated
 * values and probe output, so published TXT files show which numbers are on
 * disk and which were derived during analysis.
 */
typedef enum dump3ds_txt_value_kind_t {
    DUMP3DS_TXT_VALUE_MEMBER = 0,
    DUMP3DS_TXT_VALUE_DERIVED = 1,
    DUMP3DS_TXT_VALUE_DIAGNOSTIC = 2
} dump3ds_txt_value_kind_t;

static bool dump3ds_txt_name_contains(const char *name, const char *needle)
{
    return (name && needle && strstr(name, needle) != NULL);
}

static bool dump3ds_txt_name_ends_with(const char *name, const char *suffix)
{
    uint32_t name_len;
    uint32_t suffix_len;
    if (!name || !suffix)
        return false;
    name_len = (uint32_t)strlen(name);
    suffix_len = (uint32_t)strlen(suffix);
    if (suffix_len > name_len)
        return false;
    return strcmp(name + name_len - suffix_len, suffix) == 0;
}

static dump3ds_txt_value_kind_t dump3ds_classify_nonmember_txt_value(const char *section, const char *name)
{
    (void)section;

    if (!name)
        return DUMP3DS_TXT_VALUE_DIAGNOSTIC;

    if (dump3ds_txt_name_contains(name, "romfs_entry[") ||
        dump3ds_txt_name_contains(name, ".path") ||
        dump3ds_txt_name_contains(name, ".type"))
        return DUMP3DS_TXT_VALUE_DERIVED;

    if (dump3ds_txt_name_ends_with(name, "_bytes") ||
        dump3ds_txt_name_ends_with(name, "_offset_bytes") ||
        dump3ds_txt_name_ends_with(name, "_absolute_offset_bytes") ||
        dump3ds_txt_name_ends_with(name, "_physical_offset") ||
        dump3ds_txt_name_ends_with(name, "_logical_offset") ||
        dump3ds_txt_name_ends_with(name, "_total_size_bytes") ||
        dump3ds_txt_name_ends_with(name, "_data_offset") ||
        dump3ds_txt_name_ends_with(name, "_data_length") ||
        dump3ds_txt_name_contains(name, "offset_media_units") ||
        dump3ds_txt_name_contains(name, "size_media_units") ||
        dump3ds_txt_name_contains(name, "data_absolute_offset") ||
        dump3ds_txt_name_contains(name, "relative_offset") ||
        dump3ds_txt_name_contains(name, "absolute_offset"))
        return DUMP3DS_TXT_VALUE_DERIVED;

    if (dump3ds_txt_name_contains(name, "read_rc") ||
        dump3ds_txt_name_contains(name, "read_words") ||
        dump3ds_txt_name_contains(name, "decrypt_rc") ||
        dump3ds_txt_name_contains(name, "decrypt_candidate") ||
        dump3ds_txt_name_contains(name, "decrypt_best") ||
        dump3ds_txt_name_contains(name, "decrypt_attempt") ||
        dump3ds_txt_name_contains(name, "aes_diag") ||
        dump3ds_txt_name_contains(name, "guess") ||
        dump3ds_txt_name_contains(name, "candidate") ||
        dump3ds_txt_name_contains(name, "valid") ||
        dump3ds_txt_name_contains(name, "present_in_probe") ||
        dump3ds_txt_name_contains(name, "truncated") ||
        dump3ds_txt_name_contains(name, "complete") ||
        dump3ds_txt_name_contains(name, "count") ||
        dump3ds_txt_name_contains(name, "keyslot") ||
        dump3ds_txt_name_contains(name, "ctr") ||
        dump3ds_txt_name_contains(name, "rc") ||
        dump3ds_txt_name_contains(name, "probe_size") ||
        strcmp(name, "partition_index") == 0)
        return DUMP3DS_TXT_VALUE_DIAGNOSTIC;

    return DUMP3DS_TXT_VALUE_DIAGNOSTIC;
}

static int dump3ds_txt_begin_key(char *line, int cap, const char *section, const char *name)
{
    int pos = 0;
    uint64_t member_offset = 0u;
    if (dump3ds_lookup_txt_member_offset(section, name, 0u, &member_offset)) {
        pos = dump3ds_txt_append_offset_prefix(line, pos, cap, member_offset);
    } else {
        dump3ds_txt_value_kind_t kind = dump3ds_classify_nonmember_txt_value(section, name);
        if (kind == DUMP3DS_TXT_VALUE_DERIVED)
            pos = dump3ds_txt_append_str(line, pos, cap, "; derived: ");
        else if (kind == DUMP3DS_TXT_VALUE_DIAGNOSTIC)
            pos = dump3ds_txt_append_str(line, pos, cap, "; diagnostic: ");
    }
    if (section && section[0] != '\0') {
        pos = dump3ds_txt_append_str(line, pos, cap, section);
        pos = dump3ds_txt_append_char(line, pos, cap, '.');
    }
    pos = dump3ds_txt_append_str(line, pos, cap, name);
    pos = dump3ds_txt_append_str(line, pos, cap, " = ");
    return pos;
}
static FRESULT dump3ds_write_hex_u32_line(FIL *fp, const char *section, const char *name, uint32_t value)
{
    char line[256];
    int pos = dump3ds_txt_begin_key(line, (int)sizeof(line), section, name);
    pos = dump3ds_txt_append_str(line, pos, (int)sizeof(line), "0x");
    pos = dump3ds_txt_append_hex_u32(line, pos, (int)sizeof(line), value);
    dump3ds_txt_terminate(line, pos, (int)sizeof(line));
    return dump3ds_write_line(fp, line);
}

static FRESULT dump3ds_write_hex_u16_line(FIL *fp, const char *section, const char *name, uint16_t value)
{
    char line[256];
    int pos = dump3ds_txt_begin_key(line, (int)sizeof(line), section, name);
    pos = dump3ds_txt_append_str(line, pos, (int)sizeof(line), "0x");
    pos = dump3ds_txt_append_hex_u16(line, pos, (int)sizeof(line), value);
    dump3ds_txt_terminate(line, pos, (int)sizeof(line));
    return dump3ds_write_line(fp, line);
}

static FRESULT dump3ds_write_hex_u64_line(FIL *fp, const char *section, const char *name, uint64_t value)
{
    char line[256];
    int pos = dump3ds_txt_begin_key(line, (int)sizeof(line), section, name);
    pos = dump3ds_txt_append_str(line, pos, (int)sizeof(line), "0x");
    pos = dump3ds_txt_append_hex_u64(line, pos, (int)sizeof(line), value);
    dump3ds_txt_terminate(line, pos, (int)sizeof(line));
    return dump3ds_write_line(fp, line);
}

static FRESULT dump3ds_write_dec_u64_line(FIL *fp, const char *section, const char *name, uint64_t value)
{
    char line[256];
    int pos = dump3ds_txt_begin_key(line, (int)sizeof(line), section, name);
    pos = dump3ds_txt_append_dec_u64(line, pos, (int)sizeof(line), value);
    dump3ds_txt_terminate(line, pos, (int)sizeof(line));
    return dump3ds_write_line(fp, line);
}

static FRESULT dump3ds_write_ascii_line(FIL *fp, const char *section, const char *name, const BYTE *data, uint32_t len)
{
    char line[256];
    int pos = dump3ds_txt_begin_key(line, (int)sizeof(line), section, name);
    pos = dump3ds_txt_append_ascii_bytes(line, pos, (int)sizeof(line), data, len);
    dump3ds_txt_terminate(line, pos, (int)sizeof(line));
    return dump3ds_write_line(fp, line);
}

static FRESULT dump3ds_write_plain_string_line(FIL *fp, const char *section, const char *name, const char *value)
{
    char line[256];
    int pos = dump3ds_txt_begin_key(line, (int)sizeof(line), section, name);
    pos = dump3ds_txt_append_char(line, pos, (int)sizeof(line), '"');
    pos = dump3ds_txt_append_str(line, pos, (int)sizeof(line), value ? value : "");
    pos = dump3ds_txt_append_char(line, pos, (int)sizeof(line), '"');
    dump3ds_txt_terminate(line, pos, (int)sizeof(line));
    return dump3ds_write_line(fp, line);
}

static FRESULT dump3ds_write_hex_bytes_chunked(FIL *fp, const char *section, const char *name, const BYTE *data, uint32_t len, uint32_t chunk_size)
{
    uint32_t offset = 0u;
    FRESULT fr;
    if (chunk_size == 0u)
        chunk_size = len;
    while (offset < len) {
        char line[512];
        uint32_t end = offset + chunk_size;
        uint32_t i;
        int pos;
        if (end > len)
            end = len;
        pos = 0;
        {
            uint64_t member_offset = 0u;
            if (dump3ds_lookup_txt_member_offset(section, name, (uint64_t)offset, &member_offset)) {
                pos = dump3ds_txt_append_offset_prefix(line, pos, (int)sizeof(line), member_offset);
            } else {
                dump3ds_txt_value_kind_t kind = dump3ds_classify_nonmember_txt_value(section, name);
                if (kind == DUMP3DS_TXT_VALUE_DERIVED)
                    pos = dump3ds_txt_append_str(line, pos, (int)sizeof(line), "; derived: ");
                else
                    pos = dump3ds_txt_append_str(line, pos, (int)sizeof(line), "; diagnostic: ");
            }
        }
        if (section && section[0] != '\0') {
            pos = dump3ds_txt_append_str(line, pos, (int)sizeof(line), section);
            pos = dump3ds_txt_append_char(line, pos, (int)sizeof(line), '.');
        }
        pos = dump3ds_txt_append_str(line, pos, (int)sizeof(line), name);
        if (len > chunk_size) {
            pos = dump3ds_txt_append_char(line, pos, (int)sizeof(line), '[');
            pos = dump3ds_txt_append_dec_u64(line, pos, (int)sizeof(line), offset);
            pos = dump3ds_txt_append_char(line, pos, (int)sizeof(line), '-');
            pos = dump3ds_txt_append_dec_u64(line, pos, (int)sizeof(line), end - 1u);
            pos = dump3ds_txt_append_char(line, pos, (int)sizeof(line), ']');
        }
        pos = dump3ds_txt_append_str(line, pos, (int)sizeof(line), " = 0x");
        for (i = offset; i < end; ++i)
            pos = dump3ds_txt_append_hex_byte(line, pos, (int)sizeof(line), data[i]);
        dump3ds_txt_terminate(line, pos, (int)sizeof(line));
        fr = dump3ds_write_line(fp, line);
        if (fr != FR_OK)
            return fr;
        offset = end;
    }
    return FR_OK;
}

static FRESULT dump3ds_write_header_banner(FIL *fp, const char *title)
{
    FRESULT fr = dump3ds_write_line(fp, title);
    if (fr != FR_OK)
        return fr;
    return dump3ds_write_line(fp, "----------------------------------------");
}
static FRESULT dump3ds_write_utf16le_ascii_line(FIL *fp, const char *section, const char *name, const BYTE *data, uint32_t byte_len)
{
    char line[256];
    uint32_t i;
    int pos = dump3ds_txt_begin_key(line, (int)sizeof(line), section, name);
    pos = dump3ds_txt_append_char(line, pos, (int)sizeof(line), '"');
    for (i = 0u; i + 1u < byte_len; i += 2u) {
        uint16_t ch = (uint16_t)data[i] | ((uint16_t)data[i + 1u] << 8);
        char out = '.';
        if (ch == 0u)
            break;
        if (ch >= 0x20u && ch <= 0x7Eu)
            out = (char)ch;
        pos = dump3ds_txt_append_char(line, pos, (int)sizeof(line), out);
    }
    pos = dump3ds_txt_append_char(line, pos, (int)sizeof(line), '"');
    dump3ds_txt_terminate(line, pos, (int)sizeof(line));
    return dump3ds_write_line(fp, line);
}

static void dump3ds_build_subfield_name(const char *prefix, const char *suffix, char *out, uint32_t cap)
{
    int pos = 0;
    if (!out || cap == 0u)
        return;
    if (prefix && prefix[0] != '\0') {
        pos = dump3ds_txt_append_str(out, pos, (int)cap, prefix);
        pos = dump3ds_txt_append_char(out, pos, (int)cap, '.');
    }
    pos = dump3ds_txt_append_str(out, pos, (int)cap, suffix);
    dump3ds_txt_terminate(out, pos, (int)cap);
}

static bool dump3ds_buffer_has_span(uint32_t buffer_size, uint32_t offset, uint32_t length)
{
    if (offset > buffer_size)
        return false;
    if (length > buffer_size - offset)
        return false;
    return true;
}

static int dump3ds_read_bf_window_retry(uint32_t byte_address,
                                        BYTE *dst,
                                        uint32_t len,
                                        uint32_t *read_words,
                                        uint32_t *initial_data_words,
                                        uint32_t *id1,
                                        uint32_t *id2)
{
    uint32_t idle_rd = 0u;
    uint32_t start_rd = 0u;
    uint32_t final_rd = 0u;
    int read_rc;
    if (read_words)
        *read_words = 0u;
    dump3ds_fill_bytes_ff(dst, len);
    read_rc = dump3ds_read_bf_window(byte_address, dst, len, read_words, &idle_rd, &start_rd, &final_rd);
    if ((read_rc != 0 || !read_words || *read_words != (len / 4u)) && initial_data_words && id1 && id2) {
        int retry_rc;
        ctrcard0_bus_recover();
        retry_rc = dump3ds_reenter_secure(initial_data_words, id1, id2);
        if (retry_rc == 0) {
            if (read_words)
                *read_words = 0u;
            idle_rd = 0u;
            start_rd = 0u;
            final_rd = 0u;
            dump3ds_fill_bytes_ff(dst, len);
            read_rc = dump3ds_read_bf_window(byte_address, dst, len, read_words, &idle_rd, &start_rd, &final_rd);
        } else {
            read_rc = retry_rc;
        }
    }
    return read_rc;
}

static int dump3ds_read_bf_window_retry_chunked(uint32_t byte_address,
                                                BYTE *dst,
                                                uint32_t len,
                                                uint32_t chunk_size,
                                                uint32_t *read_words,
                                                uint32_t *initial_data_words,
                                                uint32_t *id1,
                                                uint32_t *id2)
{
    uint32_t total_words = 0u;
    uint32_t offset = 0u;

    if (read_words)
        *read_words = 0u;
    if (!dst)
        return -1;
    if (len == 0u)
        return 0;
    if (chunk_size == 0u)
        chunk_size = 0x1000u;
    chunk_size &= ~3u;
    if (chunk_size == 0u)
        chunk_size = 4u;

    while (offset < len) {
        uint32_t this_len = len - offset;
        uint32_t this_words = 0u;
        int read_rc;

        if (this_len > chunk_size)
            this_len = chunk_size;
        this_len &= ~3u;
        if (this_len == 0u)
            break;

        read_rc = dump3ds_read_bf_window_retry(byte_address + offset,
                                               dst + offset,
                                               this_len,
                                               &this_words,
                                               initial_data_words,
                                               id1,
                                               id2);
        if (read_rc != 0 || this_words != (this_len / 4u)) {
            if (read_words)
                *read_words = total_words + this_words;
            return (read_rc != 0) ? read_rc : -46;
        }

        total_words += this_words;
        offset += this_len;
    }

    if (read_words)
        *read_words = total_words;
    return (offset == len) ? 0 : -46;
}

static FRESULT dump3ds_write_romfs_dir_entry(FIL *fp,
                                             const char *section,
                                             const char *prefix,
                                             const BYTE *level3,
                                             uint32_t level3_size,
                                             uint32_t dir_meta_table_offset,
                                             uint32_t file_meta_table_offset,
                                             uint32_t dir_entry_rel_offset)
{
    char name[64];
    const romfs_dir_meta_fixed_t *dirent;
    uint32_t entry_abs = dir_meta_table_offset + dir_entry_rel_offset;
    uint32_t name_length;
    uint32_t name_padded;
    FRESULT fr;

    dump3ds_build_subfield_name(prefix, "relative_offset", name, (uint32_t)sizeof(name));
    fr = dump3ds_write_hex_u32_line(fp, section, name, dir_entry_rel_offset);
    if (fr != FR_OK)
        return fr;
    dump3ds_build_subfield_name(prefix, "absolute_offset", name, (uint32_t)sizeof(name));
    fr = dump3ds_write_hex_u32_line(fp, section, name, entry_abs);
    if (fr != FR_OK)
        return fr;
    if (!dump3ds_buffer_has_span(level3_size, entry_abs, (uint32_t)sizeof(romfs_dir_meta_fixed_t))) {
        dump3ds_build_subfield_name(prefix, "present_in_probe", name, (uint32_t)sizeof(name));
        return dump3ds_write_dec_u64_line(fp, section, name, 0u);
    }

    dirent = (const romfs_dir_meta_fixed_t *)(level3 + entry_abs);
    dump3ds_build_subfield_name(prefix, "present_in_probe", name, (uint32_t)sizeof(name));
    fr = dump3ds_write_dec_u64_line(fp, section, name, 1u);
    if (fr != FR_OK)
        return fr;
    dump3ds_build_subfield_name(prefix, "parent_dir_offset", name, (uint32_t)sizeof(name));
    fr = dump3ds_write_hex_u32_line(fp, section, name, pack_le32_from_bytes(dirent->parent_dir_offset));
    if (fr != FR_OK)
        return fr;
    dump3ds_build_subfield_name(prefix, "sibling_dir_offset", name, (uint32_t)sizeof(name));
    fr = dump3ds_write_hex_u32_line(fp, section, name, pack_le32_from_bytes(dirent->sibling_dir_offset));
    if (fr != FR_OK)
        return fr;
    dump3ds_build_subfield_name(prefix, "child_dir_offset", name, (uint32_t)sizeof(name));
    fr = dump3ds_write_hex_u32_line(fp, section, name, pack_le32_from_bytes(dirent->child_dir_offset));
    if (fr != FR_OK)
        return fr;
    dump3ds_build_subfield_name(prefix, "first_file_offset", name, (uint32_t)sizeof(name));
    fr = dump3ds_write_hex_u32_line(fp, section, name, pack_le32_from_bytes(dirent->first_file_offset));
    if (fr != FR_OK)
        return fr;
    dump3ds_build_subfield_name(prefix, "hash_sibling_offset", name, (uint32_t)sizeof(name));
    fr = dump3ds_write_hex_u32_line(fp, section, name, pack_le32_from_bytes(dirent->hash_sibling_offset));
    if (fr != FR_OK)
        return fr;
    name_length = pack_le32_from_bytes(dirent->name_length);
    dump3ds_build_subfield_name(prefix, "name_length", name, (uint32_t)sizeof(name));
    fr = dump3ds_write_dec_u64_line(fp, section, name, (uint64_t)name_length);
    if (fr != FR_OK)
        return fr;
    name_padded = (name_length + 3u) & ~3u;
    if (!dump3ds_buffer_has_span(level3_size, entry_abs + (uint32_t)sizeof(romfs_dir_meta_fixed_t), name_padded)) {
        dump3ds_build_subfield_name(prefix, "name_present_in_probe", name, (uint32_t)sizeof(name));
        return dump3ds_write_dec_u64_line(fp, section, name, 0u);
    }
    dump3ds_build_subfield_name(prefix, "name_present_in_probe", name, (uint32_t)sizeof(name));
    fr = dump3ds_write_dec_u64_line(fp, section, name, 1u);
    if (fr != FR_OK)
        return fr;
    if (name_length != 0u) {
        const BYTE *name_ptr = level3 + entry_abs + (uint32_t)sizeof(romfs_dir_meta_fixed_t);
        dump3ds_build_subfield_name(prefix, "name_raw", name, (uint32_t)sizeof(name));
        fr = dump3ds_write_hex_bytes_chunked(fp, section, name, name_ptr, name_length, 32u);
        if (fr != FR_OK)
            return fr;
        dump3ds_build_subfield_name(prefix, "name_ascii", name, (uint32_t)sizeof(name));
        fr = dump3ds_write_utf16le_ascii_line(fp, section, name, name_ptr, name_length);
        if (fr != FR_OK)
            return fr;
    }

    (void)file_meta_table_offset;
    return FR_OK;
}

static FRESULT dump3ds_write_romfs_file_entry(FIL *fp,
                                              const char *section,
                                              const char *prefix,
                                              const BYTE *level3,
                                              uint32_t level3_size,
                                              uint32_t file_meta_table_offset,
                                              uint32_t file_data_offset,
                                              uint32_t file_entry_rel_offset,
                                              uint64_t romfs_absolute_offset_bytes)
{
    char name[64];
    const romfs_file_meta_fixed_t *fileent;
    uint32_t entry_abs = file_meta_table_offset + file_entry_rel_offset;
    uint32_t name_length;
    uint32_t name_padded;
    FRESULT fr;

    dump3ds_build_subfield_name(prefix, "relative_offset", name, (uint32_t)sizeof(name));
    fr = dump3ds_write_hex_u32_line(fp, section, name, file_entry_rel_offset);
    if (fr != FR_OK)
        return fr;
    dump3ds_build_subfield_name(prefix, "absolute_offset", name, (uint32_t)sizeof(name));
    fr = dump3ds_write_hex_u32_line(fp, section, name, entry_abs);
    if (fr != FR_OK)
        return fr;
    if (!dump3ds_buffer_has_span(level3_size, entry_abs, (uint32_t)sizeof(romfs_file_meta_fixed_t))) {
        dump3ds_build_subfield_name(prefix, "present_in_probe", name, (uint32_t)sizeof(name));
        return dump3ds_write_dec_u64_line(fp, section, name, 0u);
    }

    fileent = (const romfs_file_meta_fixed_t *)(level3 + entry_abs);
    dump3ds_build_subfield_name(prefix, "present_in_probe", name, (uint32_t)sizeof(name));
    fr = dump3ds_write_dec_u64_line(fp, section, name, 1u);
    if (fr != FR_OK)
        return fr;
    dump3ds_build_subfield_name(prefix, "parent_dir_offset", name, (uint32_t)sizeof(name));
    fr = dump3ds_write_hex_u32_line(fp, section, name, pack_le32_from_bytes(fileent->parent_dir_offset));
    if (fr != FR_OK)
        return fr;
    dump3ds_build_subfield_name(prefix, "sibling_file_offset", name, (uint32_t)sizeof(name));
    fr = dump3ds_write_hex_u32_line(fp, section, name, pack_le32_from_bytes(fileent->sibling_file_offset));
    if (fr != FR_OK)
        return fr;
    dump3ds_build_subfield_name(prefix, "data_offset", name, (uint32_t)sizeof(name));
    fr = dump3ds_write_hex_u64_line(fp, section, name, pack_le64_from_bytes(fileent->data_offset));
    if (fr != FR_OK)
        return fr;
    dump3ds_build_subfield_name(prefix, "data_length", name, (uint32_t)sizeof(name));
    fr = dump3ds_write_dec_u64_line(fp, section, name, pack_le64_from_bytes(fileent->data_length));
    if (fr != FR_OK)
        return fr;
    dump3ds_build_subfield_name(prefix, "hash_sibling_offset", name, (uint32_t)sizeof(name));
    fr = dump3ds_write_hex_u32_line(fp, section, name, pack_le32_from_bytes(fileent->hash_sibling_offset));
    if (fr != FR_OK)
        return fr;
    name_length = pack_le32_from_bytes(fileent->name_length);
    dump3ds_build_subfield_name(prefix, "name_length", name, (uint32_t)sizeof(name));
    fr = dump3ds_write_dec_u64_line(fp, section, name, (uint64_t)name_length);
    if (fr != FR_OK)
        return fr;
    dump3ds_build_subfield_name(prefix, "data_absolute_offset_bytes", name, (uint32_t)sizeof(name));
    fr = dump3ds_write_hex_u64_line(fp, section, name, romfs_absolute_offset_bytes + (uint64_t)file_data_offset + pack_le64_from_bytes(fileent->data_offset));
    if (fr != FR_OK)
        return fr;
    name_padded = (name_length + 3u) & ~3u;
    if (!dump3ds_buffer_has_span(level3_size, entry_abs + (uint32_t)sizeof(romfs_file_meta_fixed_t), name_padded)) {
        dump3ds_build_subfield_name(prefix, "name_present_in_probe", name, (uint32_t)sizeof(name));
        return dump3ds_write_dec_u64_line(fp, section, name, 0u);
    }
    dump3ds_build_subfield_name(prefix, "name_present_in_probe", name, (uint32_t)sizeof(name));
    fr = dump3ds_write_dec_u64_line(fp, section, name, 1u);
    if (fr != FR_OK)
        return fr;
    if (name_length != 0u) {
        const BYTE *name_ptr = level3 + entry_abs + (uint32_t)sizeof(romfs_file_meta_fixed_t);
        dump3ds_build_subfield_name(prefix, "name_raw", name, (uint32_t)sizeof(name));
        fr = dump3ds_write_hex_bytes_chunked(fp, section, name, name_ptr, name_length, 32u);
        if (fr != FR_OK)
            return fr;
        dump3ds_build_subfield_name(prefix, "name_ascii", name, (uint32_t)sizeof(name));
        fr = dump3ds_write_utf16le_ascii_line(fp, section, name, name_ptr, name_length);
        if (fr != FR_OK)
            return fr;
    }
    return FR_OK;
}

static void dump3ds_build_indexed_subfield_name(const char *prefix,
                                               uint32_t index,
                                               const char *suffix,
                                               char *out,
                                               uint32_t cap)
{
    int pos = 0;
    if (!out || cap == 0u)
        return;
    pos = dump3ds_txt_append_str(out, pos, (int)cap, prefix);
    pos = dump3ds_txt_append_char(out, pos, (int)cap, '[');
    pos = dump3ds_txt_append_dec_u64(out, pos, (int)cap, index);
    pos = dump3ds_txt_append_char(out, pos, (int)cap, ']');
    if (suffix && suffix[0] != '\0') {
        pos = dump3ds_txt_append_char(out, pos, (int)cap, '.');
        pos = dump3ds_txt_append_str(out, pos, (int)cap, suffix);
    }
    dump3ds_txt_terminate(out, pos, (int)cap);
}

static void dump3ds_utf16le_to_ascii_buf(const BYTE *data, uint32_t byte_len, char *out, uint32_t cap)
{
    uint32_t i;
    uint32_t pos = 0u;

    if (!out || cap == 0u)
        return;
    out[0] = '\0';
    if (!data)
        return;

    for (i = 0u; i + 1u < byte_len && pos + 1u < cap; i += 2u) {
        uint16_t ch = (uint16_t)data[i] | ((uint16_t)data[i + 1u] << 8);
        char out_ch = '.';
        if (ch == 0u)
            break;
        if (ch >= 0x20u && ch <= 0x7Eu)
            out_ch = (char)ch;
        out[pos++] = out_ch;
    }
    out[pos] = '\0';
}

static void dump3ds_romfs_join_path(char *out, uint32_t cap, const char *parent, const char *name)
{
    uint32_t pos = 0u;
    uint32_t i = 0u;

    if (!out || cap == 0u)
        return;
    out[0] = '\0';
    if (!parent || parent[0] == '\0')
        parent = "/";
    if (!name)
        name = "";

    if (parent[0] != '/') {
        out[pos++] = '/';
    }
    while (pos + 1u < cap && parent[i] != '\0')
        out[pos++] = parent[i++];
    if (name[0] == '\0') {
        if (pos == 0u && pos + 1u < cap)
            out[pos++] = '/';
        out[pos] = '\0';
        return;
    }
    if (pos == 0u || out[pos - 1u] != '/') {
        if (pos + 1u < cap)
            out[pos++] = '/';
    }
    i = 0u;
    while (pos + 1u < cap && name[i] != '\0')
        out[pos++] = name[i++];
    out[pos] = '\0';
}

static bool dump3ds_romfs_meta_entry_available(uint32_t level3_size,
                                               uint32_t table_offset,
                                               uint32_t table_length,
                                               uint32_t rel_offset,
                                               uint32_t fixed_size,
                                               uint32_t name_length,
                                               uint32_t *entry_abs_out)
{
    uint32_t entry_abs;
    uint32_t entry_size;

    if (entry_abs_out)
        *entry_abs_out = 0u;
    if (rel_offset == 0xFFFFFFFFu)
        return false;
    if (rel_offset > table_length)
        return false;
    if (fixed_size > table_length - rel_offset)
        return false;
    entry_size = fixed_size + ((name_length + 3u) & ~3u);
    if (entry_size < fixed_size)
        return false;
    if (entry_size > table_length - rel_offset)
        return false;
    if (table_offset > level3_size)
        return false;
    if (rel_offset > level3_size - table_offset)
        return false;
    entry_abs = table_offset + rel_offset;
    if (!dump3ds_buffer_has_span(level3_size, entry_abs, entry_size))
        return false;
    if (entry_abs_out)
        *entry_abs_out = entry_abs;
    return true;
}

static FRESULT dump3ds_write_romfs_list_dir_record(FIL *fp,
                                                   const char *section,
                                                   uint32_t index,
                                                   const char *path,
                                                   uint32_t rel_offset,
                                                   uint32_t parent_offset,
                                                   uint32_t first_file_offset,
                                                   uint32_t child_dir_offset)
{
    char field[96];
    FRESULT fr;

    dump3ds_build_indexed_subfield_name("decrypted_romfs_entry", index, "type", field, (uint32_t)sizeof(field));
    fr = dump3ds_write_plain_string_line(fp, section, field, "dir");
    if (fr != FR_OK)
        return fr;
    dump3ds_build_indexed_subfield_name("decrypted_romfs_entry", index, "path", field, (uint32_t)sizeof(field));
    fr = dump3ds_write_plain_string_line(fp, section, field, path);
    if (fr != FR_OK)
        return fr;
    dump3ds_build_indexed_subfield_name("decrypted_romfs_entry", index, "dir_relative_offset", field, (uint32_t)sizeof(field));
    fr = dump3ds_write_hex_u32_line(fp, section, field, rel_offset);
    if (fr != FR_OK)
        return fr;
    dump3ds_build_indexed_subfield_name("decrypted_romfs_entry", index, "parent_dir_offset", field, (uint32_t)sizeof(field));
    fr = dump3ds_write_hex_u32_line(fp, section, field, parent_offset);
    if (fr != FR_OK)
        return fr;
    dump3ds_build_indexed_subfield_name("decrypted_romfs_entry", index, "first_file_offset", field, (uint32_t)sizeof(field));
    fr = dump3ds_write_hex_u32_line(fp, section, field, first_file_offset);
    if (fr != FR_OK)
        return fr;
    dump3ds_build_indexed_subfield_name("decrypted_romfs_entry", index, "child_dir_offset", field, (uint32_t)sizeof(field));
    return dump3ds_write_hex_u32_line(fp, section, field, child_dir_offset);
}

static FRESULT dump3ds_write_romfs_list_file_record(FIL *fp,
                                                    const char *section,
                                                    uint32_t index,
                                                    const char *path,
                                                    uint32_t rel_offset,
                                                    uint32_t parent_offset,
                                                    uint32_t sibling_offset,
                                                    uint64_t data_offset,
                                                    uint64_t data_length,
                                                    uint64_t data_absolute_offset)
{
    char field[96];
    FRESULT fr;

    dump3ds_build_indexed_subfield_name("decrypted_romfs_entry", index, "type", field, (uint32_t)sizeof(field));
    fr = dump3ds_write_plain_string_line(fp, section, field, "file");
    if (fr != FR_OK)
        return fr;
    dump3ds_build_indexed_subfield_name("decrypted_romfs_entry", index, "path", field, (uint32_t)sizeof(field));
    fr = dump3ds_write_plain_string_line(fp, section, field, path);
    if (fr != FR_OK)
        return fr;
    dump3ds_build_indexed_subfield_name("decrypted_romfs_entry", index, "file_relative_offset", field, (uint32_t)sizeof(field));
    fr = dump3ds_write_hex_u32_line(fp, section, field, rel_offset);
    if (fr != FR_OK)
        return fr;
    dump3ds_build_indexed_subfield_name("decrypted_romfs_entry", index, "parent_dir_offset", field, (uint32_t)sizeof(field));
    fr = dump3ds_write_hex_u32_line(fp, section, field, parent_offset);
    if (fr != FR_OK)
        return fr;
    dump3ds_build_indexed_subfield_name("decrypted_romfs_entry", index, "sibling_file_offset", field, (uint32_t)sizeof(field));
    fr = dump3ds_write_hex_u32_line(fp, section, field, sibling_offset);
    if (fr != FR_OK)
        return fr;
    dump3ds_build_indexed_subfield_name("decrypted_romfs_entry", index, "data_offset", field, (uint32_t)sizeof(field));
    fr = dump3ds_write_hex_u64_line(fp, section, field, data_offset);
    if (fr != FR_OK)
        return fr;
    dump3ds_build_indexed_subfield_name("decrypted_romfs_entry", index, "data_length", field, (uint32_t)sizeof(field));
    fr = dump3ds_write_dec_u64_line(fp, section, field, data_length);
    if (fr != FR_OK)
        return fr;
    dump3ds_build_indexed_subfield_name("decrypted_romfs_entry", index, "data_absolute_offset_bytes", field, (uint32_t)sizeof(field));
    return dump3ds_write_hex_u64_line(fp, section, field, data_absolute_offset);
}

static FRESULT dump3ds_write_romfs_file_chain_listing(FIL *fp,
                                                      const char *section,
                                                      const BYTE *level3,
                                                      uint32_t level3_size,
                                                      uint32_t file_meta_table_offset,
                                                      uint32_t file_meta_table_length,
                                                      uint32_t file_data_offset,
                                                      uint64_t romfs_level3_absolute_offset,
                                                      uint32_t first_file_rel,
                                                      const char *dir_path,
                                                      uint32_t *entry_count,
                                                      uint32_t *file_count,
                                                      uint32_t *truncated)
{
    uint32_t file_rel = first_file_rel;
    uint32_t guard = 0u;
    FRESULT fr = FR_OK;

    while (file_rel != 0xFFFFFFFFu) {
        const romfs_file_meta_fixed_t *fileent;
        uint32_t entry_abs;
        uint32_t name_length;
        uint32_t sibling_file_offset;
        uint64_t data_offset;
        uint64_t data_length;
        char name_ascii[128];
        char path[512];

        if (!entry_count || !file_count || !truncated) return FR_INVALID_OBJECT;
        if (*file_count >= DUMP3DS_ROMFS_LIST_MAX_FILES || guard++ >= DUMP3DS_ROMFS_LIST_MAX_FILES) {
            *truncated = 1u;
            break;
        }
        if (file_rel > file_meta_table_length || (uint32_t)sizeof(romfs_file_meta_fixed_t) > file_meta_table_length - file_rel) {
            *truncated = 1u;
            break;
        }
        entry_abs = file_meta_table_offset + file_rel;
        if (!dump3ds_buffer_has_span(level3_size, entry_abs, (uint32_t)sizeof(romfs_file_meta_fixed_t))) {
            *truncated = 1u;
            break;
        }
        fileent = (const romfs_file_meta_fixed_t *)(level3 + entry_abs);
        name_length = pack_le32_from_bytes(fileent->name_length);
        if (!dump3ds_romfs_meta_entry_available(level3_size, file_meta_table_offset, file_meta_table_length, file_rel, (uint32_t)sizeof(romfs_file_meta_fixed_t), name_length, &entry_abs)) {
            *truncated = 1u;
            break;
        }
        fileent = (const romfs_file_meta_fixed_t *)(level3 + entry_abs);
        dump3ds_utf16le_to_ascii_buf(level3 + entry_abs + (uint32_t)sizeof(romfs_file_meta_fixed_t), name_length, name_ascii, (uint32_t)sizeof(name_ascii));
        dump3ds_romfs_join_path(path, (uint32_t)sizeof(path), dir_path, name_ascii);
        sibling_file_offset = pack_le32_from_bytes(fileent->sibling_file_offset);
        data_offset = pack_le64_from_bytes(fileent->data_offset);
        data_length = pack_le64_from_bytes(fileent->data_length);
        fr = dump3ds_write_romfs_list_file_record(fp,
                                                  section,
                                                  *entry_count,
                                                  path,
                                                  file_rel,
                                                  pack_le32_from_bytes(fileent->parent_dir_offset),
                                                  sibling_file_offset,
                                                  data_offset,
                                                  data_length,
                                                  romfs_level3_absolute_offset + (uint64_t)file_data_offset + data_offset);
        if (fr != FR_OK)
            return fr;
        ++(*entry_count);
        ++(*file_count);
        file_rel = sibling_file_offset;
    }
    return fr;
}

static FRESULT dump3ds_write_romfs_dir_tree_listing(FIL *fp,
                                                    const char *section,
                                                    const BYTE *level3,
                                                    uint32_t level3_size,
                                                    uint32_t dir_meta_table_offset,
                                                    uint32_t dir_meta_table_length,
                                                    uint32_t file_meta_table_offset,
                                                    uint32_t file_meta_table_length,
                                                    uint32_t file_data_offset,
                                                    uint64_t romfs_level3_absolute_offset,
                                                    uint32_t dir_rel,
                                                    const char *parent_path,
                                                    uint32_t depth,
                                                    uint32_t *entry_count,
                                                    uint32_t *dir_count,
                                                    uint32_t *file_count,
                                                    uint32_t *truncated)
{
    const romfs_dir_meta_fixed_t *dirent;
    uint32_t entry_abs;
    uint32_t name_length;
    uint32_t first_file_offset;
    uint32_t child_dir_offset;
    uint32_t sibling_dir_offset;
    char name_ascii[128];
    char dir_path[512];
    FRESULT fr;

    if (!entry_count || !dir_count || !file_count || !truncated)
        return FR_INVALID_OBJECT;
    if (depth > DUMP3DS_ROMFS_LIST_MAX_DEPTH || *dir_count >= DUMP3DS_ROMFS_LIST_MAX_DIRS) {
        *truncated = 1u;
        return FR_OK;
    }
    if (dir_rel > dir_meta_table_length || (uint32_t)sizeof(romfs_dir_meta_fixed_t) > dir_meta_table_length - dir_rel) {
        *truncated = 1u;
        return FR_OK;
    }
    entry_abs = dir_meta_table_offset + dir_rel;
    if (!dump3ds_buffer_has_span(level3_size, entry_abs, (uint32_t)sizeof(romfs_dir_meta_fixed_t))) {
        *truncated = 1u;
        return FR_OK;
    }
    dirent = (const romfs_dir_meta_fixed_t *)(level3 + entry_abs);
    name_length = pack_le32_from_bytes(dirent->name_length);
    if (!dump3ds_romfs_meta_entry_available(level3_size, dir_meta_table_offset, dir_meta_table_length, dir_rel, (uint32_t)sizeof(romfs_dir_meta_fixed_t), name_length, &entry_abs)) {
        *truncated = 1u;
        return FR_OK;
    }
    dirent = (const romfs_dir_meta_fixed_t *)(level3 + entry_abs);
    if (name_length == 0u && dir_rel == 0u) {
        dir_path[0] = '/';
        dir_path[1] = '\0';
    } else {
        dump3ds_utf16le_to_ascii_buf(level3 + entry_abs + (uint32_t)sizeof(romfs_dir_meta_fixed_t), name_length, name_ascii, (uint32_t)sizeof(name_ascii));
        dump3ds_romfs_join_path(dir_path, (uint32_t)sizeof(dir_path), parent_path, name_ascii);
    }

    first_file_offset = pack_le32_from_bytes(dirent->first_file_offset);
    child_dir_offset = pack_le32_from_bytes(dirent->child_dir_offset);
    sibling_dir_offset = pack_le32_from_bytes(dirent->sibling_dir_offset);
    fr = dump3ds_write_romfs_list_dir_record(fp,
                                             section,
                                             *entry_count,
                                             dir_path,
                                             dir_rel,
                                             pack_le32_from_bytes(dirent->parent_dir_offset),
                                             first_file_offset,
                                             child_dir_offset);
    if (fr != FR_OK)
        return fr;
    ++(*entry_count);
    ++(*dir_count);

    fr = dump3ds_write_romfs_file_chain_listing(fp,
                                                section,
                                                level3,
                                                level3_size,
                                                file_meta_table_offset,
                                                file_meta_table_length,
                                                file_data_offset,
                                                romfs_level3_absolute_offset,
                                                first_file_offset,
                                                dir_path,
                                                entry_count,
                                                file_count,
                                                truncated);
    if (fr != FR_OK)
        return fr;

    while (child_dir_offset != 0xFFFFFFFFu) {
        uint32_t child_abs;
        uint32_t child_name_length;
        const romfs_dir_meta_fixed_t *child_dirent;
        uint32_t next_child_dir_offset;

        if (*dir_count >= DUMP3DS_ROMFS_LIST_MAX_DIRS) {
            *truncated = 1u;
            break;
        }
        if (child_dir_offset > dir_meta_table_length || (uint32_t)sizeof(romfs_dir_meta_fixed_t) > dir_meta_table_length - child_dir_offset) {
            *truncated = 1u;
            break;
        }
        child_abs = dir_meta_table_offset + child_dir_offset;
        if (!dump3ds_buffer_has_span(level3_size, child_abs, (uint32_t)sizeof(romfs_dir_meta_fixed_t))) {
            *truncated = 1u;
            break;
        }
        child_dirent = (const romfs_dir_meta_fixed_t *)(level3 + child_abs);
        child_name_length = pack_le32_from_bytes(child_dirent->name_length);
        if (!dump3ds_romfs_meta_entry_available(level3_size, dir_meta_table_offset, dir_meta_table_length, child_dir_offset, (uint32_t)sizeof(romfs_dir_meta_fixed_t), child_name_length, &child_abs)) {
            *truncated = 1u;
            break;
        }
        child_dirent = (const romfs_dir_meta_fixed_t *)(level3 + child_abs);
        next_child_dir_offset = pack_le32_from_bytes(child_dirent->sibling_dir_offset);
        fr = dump3ds_write_romfs_dir_tree_listing(fp,
                                                  section,
                                                  level3,
                                                  level3_size,
                                                  dir_meta_table_offset,
                                                  dir_meta_table_length,
                                                  file_meta_table_offset,
                                                  file_meta_table_length,
                                                  file_data_offset,
                                                  romfs_level3_absolute_offset,
                                                  child_dir_offset,
                                                  dir_path,
                                                  depth + 1u,
                                                  entry_count,
                                                  dir_count,
                                                  file_count,
                                                  truncated);
        if (fr != FR_OK)
            return fr;
        child_dir_offset = next_child_dir_offset;
    }

    (void)sibling_dir_offset;
    return FR_OK;
}

/* Walk the decrypted RomFS directory/file metadata tables. This follows the
 * public RomFS Level3 metadata layout and uses recursion guards to avoid bad
 * offsets from corrupt or still-encrypted data.
 */
static FRESULT dump3ds_write_romfs_decrypted_tree_listing(FIL *fp,
                                                          const char *section,
                                                          const BYTE *level3,
                                                          uint32_t level3_size,
                                                          uint32_t dir_meta_table_offset,
                                                          uint32_t dir_meta_table_length,
                                                          uint32_t file_meta_table_offset,
                                                          uint32_t file_meta_table_length,
                                                          uint32_t file_data_offset,
                                                          uint64_t romfs_level3_absolute_offset)
{
    uint32_t entry_count = 0u;
    uint32_t dir_count = 0u;
    uint32_t file_count = 0u;
    uint32_t truncated = 0u;
    FRESULT fr;

    fr = dump3ds_write_dec_u64_line(fp, section, "decrypted_romfs_list_probe_size", (uint64_t)level3_size);
    if (fr != FR_OK)
        return fr;
    fr = dump3ds_write_dec_u64_line(fp, section, "decrypted_romfs_list_metadata_complete_guess", (file_data_offset <= level3_size) ? 1u : 0u);
    if (fr != FR_OK)
        return fr;
    fr = dump3ds_write_romfs_dir_tree_listing(fp,
                                              section,
                                              level3,
                                              level3_size,
                                              dir_meta_table_offset,
                                              dir_meta_table_length,
                                              file_meta_table_offset,
                                              file_meta_table_length,
                                              file_data_offset,
                                              romfs_level3_absolute_offset,
                                              0u,
                                              "/",
                                              0u,
                                              &entry_count,
                                              &dir_count,
                                              &file_count,
                                              &truncated);
    if (fr != FR_OK)
        return fr;
    fr = dump3ds_write_dec_u64_line(fp, section, "decrypted_romfs_list_entry_count", (uint64_t)entry_count);
    if (fr != FR_OK)
        return fr;
    fr = dump3ds_write_dec_u64_line(fp, section, "decrypted_romfs_list_dir_count", (uint64_t)dir_count);
    if (fr != FR_OK)
        return fr;
    fr = dump3ds_write_dec_u64_line(fp, section, "decrypted_romfs_list_file_count", (uint64_t)file_count);
    if (fr != FR_OK)
        return fr;
    return dump3ds_write_dec_u64_line(fp, section, "decrypted_romfs_list_truncated", (uint64_t)truncated);
}

/* Diagnostic-only AES probes. Public docs identify the intended keyslot/CTR
 * fields; these lines record hardware-validation attempts and are emitted under
 * [Diagnostics] rather than as file-format members.
 */
static FRESULT dump3ds_write_aes_ctr_probe_details(FIL *fp,
                                                  const char *section,
                                                  const char *prefix,
                                                  const BYTE keyy[0x10],
                                                  const BYTE initial_ctr[0x10],
                                                  const uint32_t *keyslot_candidates,
                                                  uint32_t keyslot_candidate_count)
{
    static const BYTE probe_plain[0x20] = {
        'C','T','R','-','A','E','S','-','P','R','O','B','E','-','0','0',
        'C','T','R','-','A','E','S','-','P','R','O','B','E','-','0','1'
    };
    BYTE zero_plain[0x20];
    BYTE keystream[0x20];
    BYTE crypt_once[0x20];
    BYTE crypt_twice[0x20];
    FRESULT fr;
    uint32_t candidate_index = 0u;
    uint32_t keyslot_index;
    char name[96];

    if (!fp || !section || !prefix || !keyy || !initial_ctr || (!keyslot_candidates && keyslot_candidate_count != 0u))
        return FR_INVALID_OBJECT;

    memset(zero_plain, 0, sizeof(zero_plain));

    dump3ds_build_subfield_name(prefix, "candidate_count", name, (uint32_t)sizeof(name));
    fr = dump3ds_write_dec_u64_line(fp, section, name, (uint64_t)(keyslot_candidate_count * 8u));
    if (fr != FR_OK)
        return fr;

    for (keyslot_index = 0u; keyslot_index < keyslot_candidate_count; ++keyslot_index) {
        uint32_t io_variant;
        uint32_t keyslot = keyslot_candidates[keyslot_index];
        for (io_variant = 0u; io_variant < 8u; ++io_variant) {
            bool io_big_endian = ((io_variant & 1u) != 0u);
            bool io_normal_order = ((io_variant & 2u) != 0u);
            bool ctr_little_endian = ((io_variant & 4u) != 0u);
            int load_rc;
            int zero_rc;
            int crypt_rc;
            int roundtrip_rc;
            int offset_rc;
            uint32_t roundtrip_match = 0u;

            memset(keystream, 0xFF, sizeof(keystream));
            memset(crypt_once, 0xFF, sizeof(crypt_once));
            memset(crypt_twice, 0xFF, sizeof(crypt_twice));

            load_rc = dump3ds_aes_prepare_keyslot_y(keyslot, keyy, io_big_endian, io_normal_order);
            zero_rc = dump3ds_aes_crypt_ctr_range(keyslot,
                                                      keyy,
                                                      initial_ctr,
                                                      0u,
                                                      zero_plain,
                                                      keystream,
                                                      (uint32_t)sizeof(keystream),
                                                      io_big_endian,
                                                      io_normal_order,
                                                      ctr_little_endian);
            crypt_rc = dump3ds_aes_crypt_ctr_range(keyslot,
                                                       keyy,
                                                       initial_ctr,
                                                       0u,
                                                       probe_plain,
                                                       crypt_once,
                                                       (uint32_t)sizeof(crypt_once),
                                                       io_big_endian,
                                                       io_normal_order,
                                                       ctr_little_endian);
            roundtrip_rc = dump3ds_aes_crypt_ctr_range(keyslot,
                                                           keyy,
                                                           initial_ctr,
                                                           0u,
                                                           crypt_once,
                                                           crypt_twice,
                                                           (uint32_t)sizeof(crypt_twice),
                                                           io_big_endian,
                                                           io_normal_order,
                                                           ctr_little_endian);
            if (crypt_rc == 0 && roundtrip_rc == 0 && memcmp(crypt_twice, probe_plain, sizeof(probe_plain)) == 0)
                roundtrip_match = 1u;
            offset_rc = dump3ds_aes_crypt_ctr_range(keyslot,
                                                        keyy,
                                                        initial_ctr,
                                                        0x10u,
                                                        zero_plain,
                                                        crypt_once,
                                                        0x10u,
                                                        io_big_endian,
                                                        io_normal_order,
                                                        ctr_little_endian);

            dump3ds_build_indexed_subfield_name(prefix, candidate_index, "keyslot", name, (uint32_t)sizeof(name));
            fr = dump3ds_write_hex_u32_line(fp, section, name, keyslot);
            if (fr != FR_OK)
                return fr;
            dump3ds_build_indexed_subfield_name(prefix, candidate_index, "io_big_endian", name, (uint32_t)sizeof(name));
            fr = dump3ds_write_dec_u64_line(fp, section, name, io_big_endian ? 1u : 0u);
            if (fr != FR_OK)
                return fr;
            dump3ds_build_indexed_subfield_name(prefix, candidate_index, "io_normal_order", name, (uint32_t)sizeof(name));
            fr = dump3ds_write_dec_u64_line(fp, section, name, io_normal_order ? 1u : 0u);
            if (fr != FR_OK)
                return fr;
            dump3ds_build_indexed_subfield_name(prefix, candidate_index, "ctr_little_endian", name, (uint32_t)sizeof(name));
            fr = dump3ds_write_dec_u64_line(fp, section, name, ctr_little_endian ? 1u : 0u);
            if (fr != FR_OK)
                return fr;
            dump3ds_build_indexed_subfield_name(prefix, candidate_index, "load_keyy_rc", name, (uint32_t)sizeof(name));
            fr = dump3ds_write_hex_u32_line(fp, section, name, (uint32_t)load_rc);
            if (fr != FR_OK)
                return fr;
            dump3ds_build_indexed_subfield_name(prefix, candidate_index, "zero_stream_rc", name, (uint32_t)sizeof(name));
            fr = dump3ds_write_hex_u32_line(fp, section, name, (uint32_t)zero_rc);
            if (fr != FR_OK)
                return fr;
            dump3ds_build_indexed_subfield_name(prefix, candidate_index, "zero_stream_0x20", name, (uint32_t)sizeof(name));
            fr = dump3ds_write_hex_bytes_chunked(fp, section, name, keystream, (uint32_t)sizeof(keystream), 32u);
            if (fr != FR_OK)
                return fr;
            dump3ds_build_indexed_subfield_name(prefix, candidate_index, "roundtrip_crypt_rc", name, (uint32_t)sizeof(name));
            fr = dump3ds_write_hex_u32_line(fp, section, name, (uint32_t)crypt_rc);
            if (fr != FR_OK)
                return fr;
            dump3ds_build_indexed_subfield_name(prefix, candidate_index, "roundtrip_decrypt_rc", name, (uint32_t)sizeof(name));
            fr = dump3ds_write_hex_u32_line(fp, section, name, (uint32_t)roundtrip_rc);
            if (fr != FR_OK)
                return fr;
            dump3ds_build_indexed_subfield_name(prefix, candidate_index, "roundtrip_match", name, (uint32_t)sizeof(name));
            fr = dump3ds_write_dec_u64_line(fp, section, name, (uint64_t)roundtrip_match);
            if (fr != FR_OK)
                return fr;
            dump3ds_build_indexed_subfield_name(prefix, candidate_index, "offset_0x10_rc", name, (uint32_t)sizeof(name));
            fr = dump3ds_write_hex_u32_line(fp, section, name, (uint32_t)offset_rc);
            if (fr != FR_OK)
                return fr;
            dump3ds_build_indexed_subfield_name(prefix, candidate_index, "offset_0x10_stream_0x10", name, (uint32_t)sizeof(name));
            fr = dump3ds_write_hex_bytes_chunked(fp, section, name, crypt_once, 0x10u, 32u);
            if (fr != FR_OK)
                return fr;

            ++candidate_index;
        }
    }
    return FR_OK;
}

static bool dump3ds_exefs_entry_used(const exefs_file_header_t *entry)
{
    const BYTE *raw = (const BYTE *)entry;
    uint32_t i;

    if (!entry)
        return false;
    for (i = 0u; i < 16u; ++i) {
        if (raw[i] != 0u)
            return true;
    }
    return false;
}

static bool dump3ds_exefs_name_valid(const BYTE name[8])
{
    uint32_t i;
    bool seen_zero = false;
    bool seen_nonzero = false;

    if (!name)
        return false;

    for (i = 0u; i < 8u; ++i) {
        BYTE c = name[i];
        if (c == 0u) {
            seen_zero = true;
            continue;
        }
        if (seen_zero)
            return false;
        if (c < 0x20u || c > 0x7Eu)
            return false;
        seen_nonzero = true;
    }
    return seen_nonzero;
}

static bool dump3ds_exefs_entry_valid(const exefs_file_header_t *entry,
                                      uint64_t exefs_total_size_bytes)
{
    uint32_t offset;
    uint32_t size;

    if (!entry)
        return false;
    if (!dump3ds_exefs_entry_used(entry))
        return true;
    if (!dump3ds_exefs_name_valid(entry->name))
        return false;

    offset = pack_le32_from_bytes(entry->offset);
    size = pack_le32_from_bytes(entry->size);
    if (size == 0u)
        return false;
    if ((uint64_t)offset + (uint64_t)size > exefs_total_size_bytes)
        return false;
    return true;
}

static bool dump3ds_exefs_header_valid(const exefs_header_t *header,
                                       uint64_t exefs_total_size_bytes,
                                       uint32_t *out_used_count,
                                       uint32_t *out_valid_count)
{
    uint32_t i;
    uint32_t used_count = 0u;
    uint32_t valid_count = 0u;
    bool all_valid = true;

    if (!header)
        return false;

    for (i = 0u; i < 10u; ++i) {
        const exefs_file_header_t *entry = &header->file_headers[i];
        if (dump3ds_exefs_entry_used(entry)) {
            ++used_count;
            if (dump3ds_exefs_entry_valid(entry, exefs_total_size_bytes))
                ++valid_count;
            else
                all_valid = false;
        }
    }

    if (out_used_count)
        *out_used_count = used_count;
    if (out_valid_count)
        *out_valid_count = valid_count;
    return (used_count != 0u) && all_valid && (used_count == valid_count);
}

static FRESULT dump3ds_write_exefs_header_details(FIL *fp,
                                                  const char *section,
                                                  const char *prefix,
                                                  const BYTE header_bytes[0x200],
                                                  uint64_t exefs_total_size_bytes)
{
    const exefs_header_t *header = (const exefs_header_t *)header_bytes;
    uint32_t used_count = 0u;
    uint32_t valid_count = 0u;
    bool header_valid;
    uint32_t i;
    FRESULT fr;
    char namebuf[96];

    if (!fp || !section || !prefix || !header_bytes)
        return FR_INVALID_OBJECT;

    header_valid = dump3ds_exefs_header_valid(header, exefs_total_size_bytes, &used_count, &valid_count);
    dump3ds_build_subfield_name(prefix, "header_valid_guess", namebuf, (uint32_t)sizeof(namebuf));
    fr = dump3ds_write_dec_u64_line(fp, section, namebuf, header_valid ? 1u : 0u);
    if (fr != FR_OK)
        return fr;
    dump3ds_build_subfield_name(prefix, "used_entry_count", namebuf, (uint32_t)sizeof(namebuf));
    fr = dump3ds_write_dec_u64_line(fp, section, namebuf, (uint64_t)used_count);
    if (fr != FR_OK)
        return fr;
    dump3ds_build_subfield_name(prefix, "valid_entry_count", namebuf, (uint32_t)sizeof(namebuf));
    fr = dump3ds_write_dec_u64_line(fp, section, namebuf, (uint64_t)valid_count);
    if (fr != FR_OK)
        return fr;

    for (i = 0u; i < 10u; ++i) {
        const exefs_file_header_t *entry = &header->file_headers[i];
        BYTE hash_copy[0x20];
        bool used = dump3ds_exefs_entry_used(entry);
        bool valid = dump3ds_exefs_entry_valid(entry, exefs_total_size_bytes);
        memcpy(hash_copy, header->file_hashes[9u - i], sizeof(hash_copy));

        dump3ds_build_indexed_subfield_name(prefix, i, "used", namebuf, (uint32_t)sizeof(namebuf));
        fr = dump3ds_write_dec_u64_line(fp, section, namebuf, used ? 1u : 0u);
        if (fr != FR_OK)
            return fr;
        dump3ds_build_indexed_subfield_name(prefix, i, "valid_guess", namebuf, (uint32_t)sizeof(namebuf));
        fr = dump3ds_write_dec_u64_line(fp, section, namebuf, valid ? 1u : 0u);
        if (fr != FR_OK)
            return fr;
        dump3ds_build_indexed_subfield_name(prefix, i, "name_ascii", namebuf, (uint32_t)sizeof(namebuf));
        fr = dump3ds_write_ascii_line(fp, section, namebuf, entry->name, 8u);
        if (fr != FR_OK)
            return fr;
        dump3ds_build_indexed_subfield_name(prefix, i, "name_raw", namebuf, (uint32_t)sizeof(namebuf));
        fr = dump3ds_write_hex_bytes_chunked(fp, section, namebuf, entry->name, 8u, 32u);
        if (fr != FR_OK)
            return fr;
        dump3ds_build_indexed_subfield_name(prefix, i, "offset", namebuf, (uint32_t)sizeof(namebuf));
        fr = dump3ds_write_hex_u32_line(fp, section, namebuf, pack_le32_from_bytes(entry->offset));
        if (fr != FR_OK)
            return fr;
        dump3ds_build_indexed_subfield_name(prefix, i, "size", namebuf, (uint32_t)sizeof(namebuf));
        fr = dump3ds_write_dec_u64_line(fp, section, namebuf, (uint64_t)pack_le32_from_bytes(entry->size));
        if (fr != FR_OK)
            return fr;
        dump3ds_build_indexed_subfield_name(prefix, i, "hash", namebuf, (uint32_t)sizeof(namebuf));
        fr = dump3ds_write_hex_bytes_chunked(fp, section, namebuf, hash_copy, (uint32_t)sizeof(hash_copy), 32u);
        if (fr != FR_OK)
            return fr;
    }

    return FR_OK;
}

/* Read and decrypt an ExeFS header using the NCCH section offset. A valid
 * result should expose public ExeFS file-header entries such as .code/banner.
 */
static FRESULT dump3ds_write_partition_exefs_probe(FIL *fp,
                                                   uint32_t partition_index,
                                                   uint32_t partition_offset_media_units,
                                                   const ncch_partition_header_t *partition,
                                                   uint32_t *initial_data_words,
                                                   uint32_t *id1,
                                                   uint32_t *id2)
{
    BYTE exefs_probe[0x200];
    BYTE decrypt_probe[0x200];
    const ncch_header_copy_t *ncch = &partition->header;
    uint32_t exefs_offset_media_units = pack_le32_from_bytes(ncch->exefs_offset_media_units);
    uint32_t exefs_total_size_media_units = pack_le32_from_bytes(ncch->exefs_total_size_media_units);
    uint64_t partition_offset_bytes = ((uint64_t)partition_offset_media_units) * 0x200ull;
    uint64_t exefs_offset_bytes = ((uint64_t)exefs_offset_media_units) * 0x200ull;
    uint64_t exefs_absolute_offset_bytes = partition_offset_bytes + exefs_offset_bytes;
    uint64_t exefs_total_size_bytes = ((uint64_t)exefs_total_size_media_units) * 0x200ull;
    uint32_t exefs_read_words = 0u;
    int exefs_read_rc = -1;
    FRESULT fr;

    if (partition_index < 8u)
        g_dump3ds_txt_exefs_base[partition_index] = exefs_absolute_offset_bytes;
    char banner[56];
    char section[40];
    int pos;

    pos = dump3ds_txt_append_str(banner, 0, (int)sizeof(banner), "[Partition");
    pos = dump3ds_txt_append_dec_u64(banner, pos, (int)sizeof(banner), partition_index);
    pos = dump3ds_txt_append_str(banner, pos, (int)sizeof(banner), "_ExeFS]");
    dump3ds_txt_terminate(banner, pos, (int)sizeof(banner));
    pos = dump3ds_txt_append_str(section, 0, (int)sizeof(section), "PartitionExeFS[");
    pos = dump3ds_txt_append_dec_u64(section, pos, (int)sizeof(section), partition_index);
    pos = dump3ds_txt_append_char(section, pos, (int)sizeof(section), ']');
    dump3ds_txt_terminate(section, pos, (int)sizeof(section));

    fr = dump3ds_write_line(fp, "");
    if (fr != FR_OK)
        return fr;
    fr = dump3ds_write_header_banner(fp, banner);
    if (fr != FR_OK)
        return fr;
    fr = dump3ds_write_dec_u64_line(fp, section, "partition_index", (uint64_t)partition_index);
    if (fr != FR_OK)
        return fr;
    fr = dump3ds_write_dec_u64_line(fp, section, "partition_offset_media_units", (uint64_t)partition_offset_media_units);
    if (fr != FR_OK)
        return fr;
    fr = dump3ds_write_hex_u64_line(fp, section, "partition_offset_bytes", partition_offset_bytes);
    if (fr != FR_OK)
        return fr;
    fr = dump3ds_write_dec_u64_line(fp, section, "exefs_offset_media_units", (uint64_t)exefs_offset_media_units);
    if (fr != FR_OK)
        return fr;
    fr = dump3ds_write_hex_u64_line(fp, section, "exefs_offset_bytes", exefs_offset_bytes);
    if (fr != FR_OK)
        return fr;
    fr = dump3ds_write_hex_u64_line(fp, section, "exefs_absolute_offset_bytes", exefs_absolute_offset_bytes);
    if (fr != FR_OK)
        return fr;
    fr = dump3ds_write_dec_u64_line(fp, section, "exefs_total_size_media_units", (uint64_t)exefs_total_size_media_units);
    if (fr != FR_OK)
        return fr;
    fr = dump3ds_write_dec_u64_line(fp, section, "exefs_total_size_bytes", exefs_total_size_bytes);
    if (fr != FR_OK)
        return fr;

    BYTE ctr_guess[0x10];
    uint32_t ncch_version = (uint32_t)pack_le16_from_bytes(ncch->version);
    uint32_t content_keyslot_guess;
    bool content_keyslot_known = false;
    uint32_t no_crypto_flag_guess = (((uint32_t)ncch->flags_18F & 0x04u) != 0u) ? 1u : 0u;
    uint32_t fixed_key_flag_guess = (((uint32_t)ncch->flags_18F & 0x01u) != 0u) ? 1u : 0u;
    uint32_t seed_crypto_flag_guess = (((uint32_t)ncch->flags_18F & 0x20u) != 0u) ? 1u : 0u;
    dump3ds_build_ncch_ctr_guess(ncch, (uint32_t)exefs_offset_bytes, 2u, ctr_guess);
    content_keyslot_guess = dump3ds_ncch_content_keyslot_guess(ncch, &content_keyslot_known);
    fr = dump3ds_write_dec_u64_line(fp, section, "ncch_version", (uint64_t)ncch_version);
    if (fr == FR_OK)
        fr = dump3ds_write_hex_u32_line(fp, section, "crypto_2nd_keyslot_raw", (uint32_t)ncch->crypto_2nd_keyslot);
    if (fr == FR_OK)
        fr = dump3ds_write_hex_u32_line(fp, section, "flags_18F_raw", (uint32_t)ncch->flags_18F);
    if (fr == FR_OK)
        fr = dump3ds_write_dec_u64_line(fp, section, "no_crypto_flag_guess", (uint64_t)no_crypto_flag_guess);
    if (fr == FR_OK)
        fr = dump3ds_write_dec_u64_line(fp, section, "fixed_key_flag_guess", (uint64_t)fixed_key_flag_guess);
    if (fr == FR_OK)
        fr = dump3ds_write_dec_u64_line(fp, section, "seed_crypto_flag_guess", (uint64_t)seed_crypto_flag_guess);
    if (fr == FR_OK)
        fr = dump3ds_write_dec_u64_line(fp, section, "exefs_needs_decrypt_guess", (uint64_t)(no_crypto_flag_guess ? 0u : 1u));
    if (fr == FR_OK)
        fr = dump3ds_write_dec_u64_line(fp, section, "content_keyslot_guess_known", (uint64_t)(content_keyslot_known ? 1u : 0u));
    if (fr == FR_OK && content_keyslot_known)
        fr = dump3ds_write_hex_u32_line(fp, section, "content_keyslot_guess", content_keyslot_guess);
    if (fr == FR_OK)
        fr = dump3ds_write_hex_u32_line(fp, section, "menu_keyslot_guess", 0x2Cu);
    if (fr == FR_OK)
        fr = dump3ds_write_hex_bytes_chunked(fp, section, "signature_keyy_guess_0x10", partition->signature, 0x10u, 32u);
    if (fr == FR_OK)
        fr = dump3ds_write_hex_bytes_chunked(fp, section, "exefs_ctr_guess_0x10", ctr_guess, 0x10u, 32u);
    if (fr == FR_OK) {
        uint32_t aes_keyslot_candidates[8];
        uint32_t aes_keyslot_candidate_count = dump3ds_collect_ncch_keyslot_candidates(ncch, aes_keyslot_candidates);
        fr = dump3ds_write_aes_ctr_probe_details(fp, section, "aes_diag", partition->signature, ctr_guess, aes_keyslot_candidates, aes_keyslot_candidate_count);
    }
    if (fr != FR_OK)
        return fr;

    if (exefs_total_size_media_units == 0u) {
        fr = dump3ds_write_hex_u32_line(fp, section, "exefs_read_rc", 0xFFFFFFFFu);
        if (fr != FR_OK)
            return fr;
        return dump3ds_write_dec_u64_line(fp, section, "exefs_present", 0u);
    }

    exefs_read_rc = dump3ds_read_bf_window_retry((uint32_t)exefs_absolute_offset_bytes, exefs_probe, (uint32_t)sizeof(exefs_probe), &exefs_read_words, initial_data_words, id1, id2);
    fr = dump3ds_write_hex_u32_line(fp, section, "exefs_read_rc", (uint32_t)exefs_read_rc);
    if (fr != FR_OK)
        return fr;
    fr = dump3ds_write_dec_u64_line(fp, section, "exefs_read_words", (uint64_t)exefs_read_words);
    if (fr != FR_OK)
        return fr;
    if (exefs_read_rc != 0 || exefs_read_words != (uint32_t)(sizeof(exefs_probe) / 4u))
        return FR_OK;

    fr = dump3ds_write_dec_u64_line(fp, section, "exefs_present", 1u);
    if (fr != FR_OK)
        return fr;
    fr = dump3ds_write_hex_bytes_chunked(fp, section, "exefs_first_0x200", exefs_probe, (uint32_t)sizeof(exefs_probe), 32u);
    if (fr != FR_OK)
        return fr;
    fr = dump3ds_write_exefs_header_details(fp, section, "raw", exefs_probe, exefs_total_size_bytes);
    if (fr != FR_OK)
        return fr;

    uint32_t keyslot_candidates[8];
    uint32_t keyslot_candidate_count = dump3ds_collect_ncch_keyslot_candidates(ncch, keyslot_candidates);
    uint32_t ctr_variant_count = 16u;
    uint32_t keyslot_candidate_index;
    uint32_t ctr_variant_index;
    uint32_t candidate_index = 0u;
    uint32_t best_candidate_index = 0xFFFFFFFFu;
    uint32_t best_keyslot = 0u;
    uint32_t best_ctr_variant = 0u;
    bool best_io_big_endian = false;
    bool best_io_normal_order = false;
    bool best_ctr_little_endian = false;
    BYTE best_ctr_guess[0x10];
    uint32_t best_valid_count = 0u;

    fr = dump3ds_write_dec_u64_line(fp, section, "decrypt_keyslot_candidate_count", (uint64_t)keyslot_candidate_count);
    if (fr != FR_OK)
        return fr;
    for (keyslot_candidate_index = 0u; keyslot_candidate_index < keyslot_candidate_count; ++keyslot_candidate_index) {
        char name[64];
        dump3ds_build_indexed_subfield_name("decrypt_keyslot_candidate", keyslot_candidate_index, "value", name, (uint32_t)sizeof(name));
        fr = dump3ds_write_hex_u32_line(fp, section, name, keyslot_candidates[keyslot_candidate_index]);
        if (fr != FR_OK)
            return fr;
    }
    fr = dump3ds_write_dec_u64_line(fp, section, "decrypt_ctr_variant_count", (uint64_t)ctr_variant_count);
    if (fr != FR_OK)
        return fr;
    fr = dump3ds_write_dec_u64_line(fp, section, "decrypt_attempt_count", (uint64_t)(keyslot_candidate_count * ctr_variant_count * 8u));
    if (fr != FR_OK)
        return fr;

    for (keyslot_candidate_index = 0u; keyslot_candidate_index < keyslot_candidate_count; ++keyslot_candidate_index) {
        uint32_t keyslot = keyslot_candidates[keyslot_candidate_index];
        for (ctr_variant_index = 0u; ctr_variant_index < ctr_variant_count; ++ctr_variant_index) {
            BYTE ctr_guess[0x10];
            uint32_t io_variant;
            dump3ds_build_ncch_ctr_variant(ncch, (uint32_t)exefs_offset_bytes, 2u, ctr_variant_index, ctr_guess);
            for (io_variant = 0u; io_variant < 8u; ++io_variant) {
                bool io_big_endian = ((io_variant & 2u) != 0u);
                bool io_normal_order = ((io_variant & 1u) == 0u);
                bool ctr_little_endian = ((io_variant & 4u) != 0u);
                int dec_rc;
                uint32_t used_count = 0u;
                uint32_t valid_count = 0u;
                bool header_valid = false;
                char name[80];

                memset(decrypt_probe, 0, sizeof(decrypt_probe));
                dec_rc = dump3ds_aes_crypt_ctr_range(keyslot,
                                                         partition->signature,
                                                         ctr_guess,
                                                         0u,
                                                         exefs_probe,
                                                         decrypt_probe,
                                                         (uint32_t)sizeof(exefs_probe),
                                                         io_big_endian,
                                                         io_normal_order,
                                                         ctr_little_endian);
                if (dec_rc == 0)
                    header_valid = dump3ds_exefs_header_valid((const exefs_header_t *)decrypt_probe, exefs_total_size_bytes, &used_count, &valid_count);

                dump3ds_build_indexed_subfield_name("decrypt_candidate", candidate_index, "keyslot", name, (uint32_t)sizeof(name));
                fr = dump3ds_write_hex_u32_line(fp, section, name, keyslot);
                if (fr != FR_OK)
                    return fr;
                dump3ds_build_indexed_subfield_name("decrypt_candidate", candidate_index, "ctr_variant_index", name, (uint32_t)sizeof(name));
                fr = dump3ds_write_dec_u64_line(fp, section, name, (uint64_t)ctr_variant_index);
                if (fr != FR_OK)
                    return fr;
                dump3ds_build_indexed_subfield_name("decrypt_candidate", candidate_index, "ctr_variant_name", name, (uint32_t)sizeof(name));
                fr = dump3ds_write_plain_string_line(fp, section, name, dump3ds_get_ncch_ctr_variant_name(ctr_variant_index));
                if (fr != FR_OK)
                    return fr;
                dump3ds_build_indexed_subfield_name("decrypt_candidate", candidate_index, "ctr_0x10", name, (uint32_t)sizeof(name));
                fr = dump3ds_write_hex_bytes_chunked(fp, section, name, ctr_guess, 0x10u, 32u);
                if (fr != FR_OK)
                    return fr;
                dump3ds_build_indexed_subfield_name("decrypt_candidate", candidate_index, "io_big_endian", name, (uint32_t)sizeof(name));
                fr = dump3ds_write_dec_u64_line(fp, section, name, io_big_endian ? 1u : 0u);
                if (fr != FR_OK)
                    return fr;
                dump3ds_build_indexed_subfield_name("decrypt_candidate", candidate_index, "io_normal_order", name, (uint32_t)sizeof(name));
                fr = dump3ds_write_dec_u64_line(fp, section, name, io_normal_order ? 1u : 0u);
                if (fr != FR_OK)
                    return fr;
                dump3ds_build_indexed_subfield_name("decrypt_candidate", candidate_index, "ctr_little_endian", name, (uint32_t)sizeof(name));
                fr = dump3ds_write_dec_u64_line(fp, section, name, ctr_little_endian ? 1u : 0u);
                if (fr != FR_OK)
                    return fr;
                dump3ds_build_indexed_subfield_name("decrypt_candidate", candidate_index, "decrypt_rc", name, (uint32_t)sizeof(name));
                fr = dump3ds_write_hex_u32_line(fp, section, name, (uint32_t)dec_rc);
                if (fr != FR_OK)
                    return fr;
                dump3ds_build_indexed_subfield_name("decrypt_candidate", candidate_index, "first_0x10", name, (uint32_t)sizeof(name));
                fr = dump3ds_write_hex_bytes_chunked(fp, section, name, decrypt_probe, 0x10u, 32u);
                if (fr != FR_OK)
                    return fr;
                dump3ds_build_indexed_subfield_name("decrypt_candidate", candidate_index, "header_valid_guess", name, (uint32_t)sizeof(name));
                fr = dump3ds_write_dec_u64_line(fp, section, name, header_valid ? 1u : 0u);
                if (fr != FR_OK)
                    return fr;
                dump3ds_build_indexed_subfield_name("decrypt_candidate", candidate_index, "used_entry_count", name, (uint32_t)sizeof(name));
                fr = dump3ds_write_dec_u64_line(fp, section, name, (uint64_t)used_count);
                if (fr != FR_OK)
                    return fr;
                dump3ds_build_indexed_subfield_name("decrypt_candidate", candidate_index, "valid_entry_count", name, (uint32_t)sizeof(name));
                fr = dump3ds_write_dec_u64_line(fp, section, name, (uint64_t)valid_count);
                if (fr != FR_OK)
                    return fr;

                if (header_valid && (best_candidate_index == 0xFFFFFFFFu || valid_count > best_valid_count)) {
                    best_candidate_index = candidate_index;
                    best_keyslot = keyslot;
                    best_ctr_variant = ctr_variant_index;
                    best_io_big_endian = io_big_endian;
                    best_io_normal_order = io_normal_order;
                    best_ctr_little_endian = ctr_little_endian;
                    best_valid_count = valid_count;
                    memcpy(best_ctr_guess, ctr_guess, sizeof(best_ctr_guess));
                }

                ++candidate_index;
            }
        }
    }

    fr = dump3ds_write_hex_u32_line(fp, section, "decrypt_best_candidate_index", best_candidate_index);
    if (fr != FR_OK)
        return fr;
    if (best_candidate_index != 0xFFFFFFFFu) {
        fr = dump3ds_write_hex_u32_line(fp, section, "decrypt_best_keyslot", best_keyslot);
        if (fr == FR_OK)
            fr = dump3ds_write_dec_u64_line(fp, section, "decrypt_best_ctr_variant", (uint64_t)best_ctr_variant);
        if (fr == FR_OK)
            fr = dump3ds_write_plain_string_line(fp, section, "decrypt_best_ctr_variant_name", dump3ds_get_ncch_ctr_variant_name(best_ctr_variant));
        if (fr == FR_OK)
            fr = dump3ds_write_dec_u64_line(fp, section, "decrypt_best_io_big_endian", best_io_big_endian ? 1u : 0u);
        if (fr == FR_OK)
            fr = dump3ds_write_dec_u64_line(fp, section, "decrypt_best_io_normal_order", best_io_normal_order ? 1u : 0u);
        if (fr == FR_OK)
            fr = dump3ds_write_dec_u64_line(fp, section, "decrypt_best_ctr_little_endian", best_ctr_little_endian ? 1u : 0u);
        if (fr == FR_OK)
            fr = dump3ds_write_hex_bytes_chunked(fp, section, "decrypt_best_ctr_0x10", best_ctr_guess, 0x10u, 32u);
        if (fr != FR_OK)
            return fr;

        memset(decrypt_probe, 0, sizeof(decrypt_probe));
        if (dump3ds_aes_crypt_ctr_range(best_keyslot,
                                            partition->signature,
                                            best_ctr_guess,
                                            0u,
                                            exefs_probe,
                                            decrypt_probe,
                                            (uint32_t)sizeof(exefs_probe),
                                            best_io_big_endian,
                                            best_io_normal_order,
                                            best_ctr_little_endian) == 0) {
            fr = dump3ds_write_hex_bytes_chunked(fp, section, "decrypted_exefs_first_0x200", decrypt_probe, 0x200u, 32u);
            if (fr != FR_OK)
                return fr;
            fr = dump3ds_write_exefs_header_details(fp, section, "decrypted", decrypt_probe, exefs_total_size_bytes);
            if (fr != FR_OK)
                return fr;
        }
    }

    return FR_OK;
}

/* Read and decrypt the RomFS IVFC header and Level3 metadata. The IVFC magic
 * and Level3 table offsets are used as validation points for AES/CTR setup.
 */
static FRESULT dump3ds_write_partition_romfs_probe(FIL *fp,
                                                   uint32_t partition_index,
                                                   uint32_t partition_offset_media_units,
                                                   const ncch_partition_header_t *partition,
                                                   uint32_t *initial_data_words,
                                                   uint32_t *id1,
                                                   uint32_t *id2)
{
    static const BYTE ivfc_magic[4] = { 'I', 'V', 'F', 'C' };
    BYTE romfs_probe[0x200];
    BYTE *level3_probe = g_dump3ds_romfs_level3_probe;
    BYTE *decrypt_probe = g_dump3ds_romfs_level3_decrypt;
    const ncch_header_copy_t *ncch = &partition->header;
    uint32_t romfs_offset_media_units = pack_le32_from_bytes(ncch->romfs_offset_media_units);
    uint32_t romfs_total_size_media_units = pack_le32_from_bytes(ncch->romfs_total_size_media_units);
    uint64_t partition_offset_bytes = ((uint64_t)partition_offset_media_units) * 0x200ull;
    uint64_t romfs_offset_bytes = ((uint64_t)romfs_offset_media_units) * 0x200ull;
    uint64_t romfs_absolute_offset_bytes = partition_offset_bytes + romfs_offset_bytes;
    uint64_t romfs_total_size_bytes = ((uint64_t)romfs_total_size_media_units) * 0x200ull;
    uint32_t romfs_read_words = 0u;
    uint32_t level3_read_words = 0u;
    int romfs_read_rc = -1;
    int level3_read_rc = -1;
    FRESULT fr;

    if (partition_index < 8u) {
        g_dump3ds_txt_romfs_base[partition_index] = romfs_absolute_offset_bytes;
        g_dump3ds_txt_romfs_level3_base[partition_index] = romfs_absolute_offset_bytes;
    }
    char banner[56];
    char section[40];
    int pos;

    pos = dump3ds_txt_append_str(banner, 0, (int)sizeof(banner), "[Partition");
    pos = dump3ds_txt_append_dec_u64(banner, pos, (int)sizeof(banner), partition_index);
    pos = dump3ds_txt_append_str(banner, pos, (int)sizeof(banner), "_RomFS]");
    dump3ds_txt_terminate(banner, pos, (int)sizeof(banner));
    pos = dump3ds_txt_append_str(section, 0, (int)sizeof(section), "PartitionRomFS[");
    pos = dump3ds_txt_append_dec_u64(section, pos, (int)sizeof(section), partition_index);
    pos = dump3ds_txt_append_char(section, pos, (int)sizeof(section), ']');
    dump3ds_txt_terminate(section, pos, (int)sizeof(section));

    fr = dump3ds_write_line(fp, "");
    if (fr != FR_OK)
        return fr;
    fr = dump3ds_write_header_banner(fp, banner);
    if (fr != FR_OK)
        return fr;
    fr = dump3ds_write_dec_u64_line(fp, section, "partition_index", (uint64_t)partition_index);
    if (fr != FR_OK)
        return fr;
    fr = dump3ds_write_dec_u64_line(fp, section, "partition_offset_media_units", (uint64_t)partition_offset_media_units);
    if (fr != FR_OK)
        return fr;
    fr = dump3ds_write_hex_u64_line(fp, section, "partition_offset_bytes", partition_offset_bytes);
    if (fr != FR_OK)
        return fr;
    fr = dump3ds_write_dec_u64_line(fp, section, "romfs_offset_media_units", (uint64_t)romfs_offset_media_units);
    if (fr != FR_OK)
        return fr;
    fr = dump3ds_write_hex_u64_line(fp, section, "romfs_offset_bytes", romfs_offset_bytes);
    if (fr != FR_OK)
        return fr;
    fr = dump3ds_write_hex_u64_line(fp, section, "romfs_absolute_offset_bytes", romfs_absolute_offset_bytes);
    if (fr != FR_OK)
        return fr;
    fr = dump3ds_write_dec_u64_line(fp, section, "romfs_total_size_media_units", (uint64_t)romfs_total_size_media_units);
    if (fr != FR_OK)
        return fr;
    fr = dump3ds_write_dec_u64_line(fp, section, "romfs_total_size_bytes", romfs_total_size_bytes);
    if (fr != FR_OK)
        return fr;

    BYTE ctr_guess[0x10];
    uint32_t ncch_version = (uint32_t)pack_le16_from_bytes(ncch->version);
    uint32_t content_keyslot_guess;
    bool content_keyslot_known = false;
    uint32_t no_crypto_flag_guess = (((uint32_t)ncch->flags_18F & 0x04u) != 0u) ? 1u : 0u;
    uint32_t fixed_key_flag_guess = (((uint32_t)ncch->flags_18F & 0x01u) != 0u) ? 1u : 0u;
    uint32_t seed_crypto_flag_guess = (((uint32_t)ncch->flags_18F & 0x20u) != 0u) ? 1u : 0u;
    dump3ds_build_ncch_ctr_guess(ncch, (uint32_t)romfs_offset_bytes, 3u, ctr_guess);
    content_keyslot_guess = dump3ds_ncch_content_keyslot_guess(ncch, &content_keyslot_known);
    fr = dump3ds_write_dec_u64_line(fp, section, "ncch_version", (uint64_t)ncch_version);
    if (fr == FR_OK)
        fr = dump3ds_write_hex_u32_line(fp, section, "crypto_2nd_keyslot_raw", (uint32_t)ncch->crypto_2nd_keyslot);
    if (fr == FR_OK)
        fr = dump3ds_write_hex_u32_line(fp, section, "flags_18F_raw", (uint32_t)ncch->flags_18F);
    if (fr == FR_OK)
        fr = dump3ds_write_dec_u64_line(fp, section, "no_crypto_flag_guess", (uint64_t)no_crypto_flag_guess);
    if (fr == FR_OK)
        fr = dump3ds_write_dec_u64_line(fp, section, "fixed_key_flag_guess", (uint64_t)fixed_key_flag_guess);
    if (fr == FR_OK)
        fr = dump3ds_write_dec_u64_line(fp, section, "seed_crypto_flag_guess", (uint64_t)seed_crypto_flag_guess);
    if (fr == FR_OK)
        fr = dump3ds_write_dec_u64_line(fp, section, "romfs_needs_decrypt_guess", (uint64_t)(no_crypto_flag_guess ? 0u : 1u));
    if (fr == FR_OK)
        fr = dump3ds_write_dec_u64_line(fp, section, "content_keyslot_guess_known", (uint64_t)(content_keyslot_known ? 1u : 0u));
    if (fr == FR_OK && content_keyslot_known)
        fr = dump3ds_write_hex_u32_line(fp, section, "content_keyslot_guess", content_keyslot_guess);
    if (fr == FR_OK)
        fr = dump3ds_write_hex_u32_line(fp, section, "menu_keyslot_guess", 0x2Cu);
    if (fr == FR_OK)
        fr = dump3ds_write_hex_bytes_chunked(fp, section, "signature_keyy_guess_0x10", partition->signature, 0x10u, 32u);
    if (fr == FR_OK)
        fr = dump3ds_write_hex_bytes_chunked(fp, section, "romfs_ctr_guess_0x10", ctr_guess, 0x10u, 32u);
    if (fr == FR_OK) {
        uint32_t aes_keyslot_candidates[8];
        uint32_t aes_keyslot_candidate_count = dump3ds_collect_ncch_keyslot_candidates(ncch, aes_keyslot_candidates);
        fr = dump3ds_write_aes_ctr_probe_details(fp, section, "aes_diag", partition->signature, ctr_guess, aes_keyslot_candidates, aes_keyslot_candidate_count);
    }
    if (fr != FR_OK)
        return fr;

    if (romfs_total_size_media_units == 0u) {
        fr = dump3ds_write_hex_u32_line(fp, section, "romfs_read_rc", 0xFFFFFFFFu);
        if (fr != FR_OK)
            return fr;
        return dump3ds_write_dec_u64_line(fp, section, "romfs_present", 0u);
    }

    romfs_read_rc = dump3ds_read_bf_window_retry((uint32_t)romfs_absolute_offset_bytes, romfs_probe, (uint32_t)sizeof(romfs_probe), &romfs_read_words, initial_data_words, id1, id2);
    fr = dump3ds_write_hex_u32_line(fp, section, "romfs_read_rc", (uint32_t)romfs_read_rc);
    if (fr != FR_OK)
        return fr;
    fr = dump3ds_write_dec_u64_line(fp, section, "romfs_read_words", (uint64_t)romfs_read_words);
    if (fr != FR_OK)
        return fr;
    if (romfs_read_rc != 0 || romfs_read_words != (uint32_t)(sizeof(romfs_probe) / 4u))
        return FR_OK;

    fr = dump3ds_write_dec_u64_line(fp, section, "romfs_present", 1u);
    if (fr != FR_OK)
        return fr;
    fr = dump3ds_write_hex_bytes_chunked(fp, section, "romfs_first_0x200", romfs_probe, (uint32_t)sizeof(romfs_probe), 32u);
    if (fr != FR_OK)
        return fr;

    const romfs_ivfc_header_t *ivfc = (const romfs_ivfc_header_t *)romfs_probe;
    bool ivfc_valid = (memcmp(ivfc->magic, ivfc_magic, 4u) == 0) && (pack_le32_from_bytes(ivfc->magic_number) == 0x00010000u);
    fr = dump3ds_write_ascii_line(fp, section, "ivfc_magic_ascii", ivfc->magic, 4u);
    if (fr == FR_OK)
        fr = dump3ds_write_hex_u32_line(fp, section, "ivfc_magic_raw", pack_le32_from_bytes(ivfc->magic));
    if (fr == FR_OK)
        fr = dump3ds_write_hex_u32_line(fp, section, "ivfc_magic_number", pack_le32_from_bytes(ivfc->magic_number));
    if (fr == FR_OK)
        fr = dump3ds_write_dec_u64_line(fp, section, "ivfc_header_valid", ivfc_valid ? 1u : 0u);
    if (fr == FR_OK)
        fr = dump3ds_write_dec_u64_line(fp, section, "master_hash_size", (uint64_t)pack_le32_from_bytes(ivfc->master_hash_size));
    if (fr == FR_OK)
        fr = dump3ds_write_hex_u64_line(fp, section, "level1_logical_offset", pack_le64_from_bytes(ivfc->level1_logical_offset));
    if (fr == FR_OK)
        fr = dump3ds_write_dec_u64_line(fp, section, "level1_hashdata_size", pack_le64_from_bytes(ivfc->level1_hashdata_size));
    if (fr == FR_OK)
        fr = dump3ds_write_hex_u32_line(fp, section, "level1_block_size_log2", pack_le32_from_bytes(ivfc->level1_block_size_log2));
    if (fr == FR_OK)
        fr = dump3ds_write_hex_u64_line(fp, section, "level2_logical_offset", pack_le64_from_bytes(ivfc->level2_logical_offset));
    if (fr == FR_OK)
        fr = dump3ds_write_dec_u64_line(fp, section, "level2_hashdata_size", pack_le64_from_bytes(ivfc->level2_hashdata_size));
    if (fr == FR_OK)
        fr = dump3ds_write_hex_u32_line(fp, section, "level2_block_size_log2", pack_le32_from_bytes(ivfc->level2_block_size_log2));
    if (fr == FR_OK)
        fr = dump3ds_write_hex_u64_line(fp, section, "level3_logical_offset", pack_le64_from_bytes(ivfc->level3_logical_offset));
    if (fr == FR_OK)
        fr = dump3ds_write_dec_u64_line(fp, section, "level3_hashdata_size", pack_le64_from_bytes(ivfc->level3_hashdata_size));
    if (fr == FR_OK)
        fr = dump3ds_write_hex_u32_line(fp, section, "level3_block_size_log2", pack_le32_from_bytes(ivfc->level3_block_size_log2));
    if (fr == FR_OK)
        fr = dump3ds_write_dec_u64_line(fp, section, "optional_info_size", (uint64_t)pack_le32_from_bytes(ivfc->optional_info_size));
    if (fr != FR_OK)
        return fr;

    if (ivfc_valid) {
        uint64_t level3_logical_offset = pack_le64_from_bytes(ivfc->level3_logical_offset);
        uint64_t level3_physical_offset = dump3ds_romfs_level3_physical_offset(ivfc);
        uint64_t level3_absolute_offset_bytes = romfs_absolute_offset_bytes + level3_physical_offset;
        if (partition_index < 8u)
            g_dump3ds_txt_romfs_level3_base[partition_index] = level3_absolute_offset_bytes;
        level3_read_rc = dump3ds_read_bf_window_retry_chunked((uint32_t)level3_absolute_offset_bytes, level3_probe, (uint32_t)sizeof(g_dump3ds_romfs_level3_probe), 0x1000u, &level3_read_words, initial_data_words, id1, id2);
        fr = dump3ds_write_hex_u64_line(fp, section, "level3_logical_offset", level3_logical_offset);
        if (fr == FR_OK)
            fr = dump3ds_write_hex_u64_line(fp, section, "level3_physical_offset", level3_physical_offset);
        if (fr == FR_OK)
            fr = dump3ds_write_hex_u64_line(fp, section, "level3_absolute_offset_bytes", level3_absolute_offset_bytes);
        if (fr == FR_OK)
            fr = dump3ds_write_hex_u32_line(fp, section, "level3_read_rc", (uint32_t)level3_read_rc);
        if (fr == FR_OK)
            fr = dump3ds_write_dec_u64_line(fp, section, "level3_read_words", (uint64_t)level3_read_words);
        if (fr == FR_OK)
            fr = dump3ds_write_dec_u64_line(fp, section, "level3_probe_size", (uint64_t)sizeof(g_dump3ds_romfs_level3_probe));
        if (fr != FR_OK)
            return fr;

        if (level3_read_rc == 0 && level3_read_words == (uint32_t)(sizeof(g_dump3ds_romfs_level3_probe) / 4u)) {
            const romfs_level3_header_t *level3 = (const romfs_level3_header_t *)level3_probe;
            uint32_t dir_meta_table_offset = pack_le32_from_bytes(level3->dir_meta_table_offset);
            uint32_t file_meta_table_offset = pack_le32_from_bytes(level3->file_meta_table_offset);
            uint32_t file_data_offset = pack_le32_from_bytes(level3->file_data_offset);
            uint32_t root_first_child_dir;
            uint32_t root_first_file;
            fr = dump3ds_write_hex_bytes_chunked(fp, section, "level3_first_probe", level3_probe, (uint32_t)sizeof(g_dump3ds_romfs_level3_probe), 32u);
            if (fr == FR_OK)
                fr = dump3ds_write_dec_u64_line(fp, section, "level3_header_length", (uint64_t)pack_le32_from_bytes(level3->header_length));
            if (fr == FR_OK)
                fr = dump3ds_write_hex_u32_line(fp, section, "dir_hash_table_offset", pack_le32_from_bytes(level3->dir_hash_table_offset));
            if (fr == FR_OK)
                fr = dump3ds_write_dec_u64_line(fp, section, "dir_hash_table_length", (uint64_t)pack_le32_from_bytes(level3->dir_hash_table_length));
            if (fr == FR_OK)
                fr = dump3ds_write_hex_u32_line(fp, section, "dir_meta_table_offset", dir_meta_table_offset);
            if (fr == FR_OK)
                fr = dump3ds_write_dec_u64_line(fp, section, "dir_meta_table_length", (uint64_t)pack_le32_from_bytes(level3->dir_meta_table_length));
            if (fr == FR_OK)
                fr = dump3ds_write_hex_u32_line(fp, section, "file_hash_table_offset", pack_le32_from_bytes(level3->file_hash_table_offset));
            if (fr == FR_OK)
                fr = dump3ds_write_dec_u64_line(fp, section, "file_hash_table_length", (uint64_t)pack_le32_from_bytes(level3->file_hash_table_length));
            if (fr == FR_OK)
                fr = dump3ds_write_hex_u32_line(fp, section, "file_meta_table_offset", file_meta_table_offset);
            if (fr == FR_OK)
                fr = dump3ds_write_dec_u64_line(fp, section, "file_meta_table_length", (uint64_t)pack_le32_from_bytes(level3->file_meta_table_length));
            if (fr == FR_OK)
                fr = dump3ds_write_hex_u32_line(fp, section, "file_data_offset", file_data_offset);
            if (fr != FR_OK)
                return fr;

            fr = dump3ds_write_romfs_dir_entry(fp, section, "root_dir", level3_probe, (uint32_t)sizeof(g_dump3ds_romfs_level3_probe), dir_meta_table_offset, file_meta_table_offset, 0u);
            if (fr != FR_OK)
                return fr;

            if (dump3ds_buffer_has_span((uint32_t)sizeof(g_dump3ds_romfs_level3_probe), dir_meta_table_offset, (uint32_t)sizeof(romfs_dir_meta_fixed_t))) {
                const romfs_dir_meta_fixed_t *root_dir = (const romfs_dir_meta_fixed_t *)(level3_probe + dir_meta_table_offset);
                root_first_child_dir = pack_le32_from_bytes(root_dir->child_dir_offset);
                root_first_file = pack_le32_from_bytes(root_dir->first_file_offset);
                if (root_first_child_dir != 0xFFFFFFFFu) {
                    fr = dump3ds_write_romfs_dir_entry(fp, section, "root_first_child_dir", level3_probe, (uint32_t)sizeof(g_dump3ds_romfs_level3_probe), dir_meta_table_offset, file_meta_table_offset, root_first_child_dir);
                    if (fr != FR_OK)
                        return fr;
                }
                if (root_first_file != 0xFFFFFFFFu) {
                    fr = dump3ds_write_romfs_file_entry(fp, section, "root_first_file", level3_probe, (uint32_t)sizeof(g_dump3ds_romfs_level3_probe), file_meta_table_offset, file_data_offset, root_first_file, romfs_absolute_offset_bytes + level3_physical_offset);
                    if (fr != FR_OK)
                        return fr;
                }
            }
        }
    }
    static const char *candidate_name[8] = {
        "little_normal_bectr",
        "little_reversed_bectr",
        "big_normal_bectr",
        "big_reversed_bectr",
        "little_normal_lectr",
        "little_reversed_lectr",
        "big_normal_lectr",
        "big_reversed_lectr"
    };
    BYTE best_ctr_guess[0x10];
    uint32_t keyslot_candidates[8];
    uint32_t keyslot_candidate_count;
    uint32_t ctr_variant_count = 16u;
    uint32_t candidate_index = 0u;
    int best_candidate_rc = -1;
    uint32_t best_candidate_index = 0xFFFFFFFFu;
    bool best_io_big_endian = false;
    bool best_io_normal_order = true;
    bool best_ctr_little_endian = false;
    uint32_t best_keyslot = 0xFFFFFFFFu;
    uint32_t best_ctr_variant = 0xFFFFFFFFu;
    uint32_t index_u32;

    memset(best_ctr_guess, 0, sizeof(best_ctr_guess));
    keyslot_candidate_count = dump3ds_collect_ncch_keyslot_candidates(ncch, keyslot_candidates);
    fr = dump3ds_write_dec_u64_line(fp, section, "decrypt_keyslot_candidate_count", (uint64_t)keyslot_candidate_count);
    if (fr != FR_OK)
        return fr;
    for (index_u32 = 0u; fr == FR_OK && index_u32 < keyslot_candidate_count; ++index_u32) {
        char keyslot_name[64];
        pos = dump3ds_txt_append_str(keyslot_name, 0, (int)sizeof(keyslot_name), "decrypt_keyslot_candidate[");
        pos = dump3ds_txt_append_dec_u64(keyslot_name, pos, (int)sizeof(keyslot_name), index_u32);
        pos = dump3ds_txt_append_char(keyslot_name, pos, (int)sizeof(keyslot_name), ']');
        dump3ds_txt_terminate(keyslot_name, pos, (int)sizeof(keyslot_name));
        fr = dump3ds_write_hex_u32_line(fp, section, keyslot_name, keyslot_candidates[index_u32]);
    }
    if (fr != FR_OK)
        return fr;
    fr = dump3ds_write_dec_u64_line(fp, section, "decrypt_ctr_variant_count", (uint64_t)ctr_variant_count);
    if (fr != FR_OK)
        return fr;
    for (index_u32 = 0u; fr == FR_OK && index_u32 < ctr_variant_count; ++index_u32) {
        char variant_name_key[64];
        const char *variant_name = dump3ds_get_ncch_ctr_variant_name(index_u32);
        pos = dump3ds_txt_append_str(variant_name_key, 0, (int)sizeof(variant_name_key), "decrypt_ctr_variant[");
        pos = dump3ds_txt_append_dec_u64(variant_name_key, pos, (int)sizeof(variant_name_key), index_u32);
        pos = dump3ds_txt_append_char(variant_name_key, pos, (int)sizeof(variant_name_key), ']');
        dump3ds_txt_terminate(variant_name_key, pos, (int)sizeof(variant_name_key));
        fr = dump3ds_write_ascii_line(fp, section, variant_name_key, (const BYTE *)variant_name, (uint32_t)strlen(variant_name));
    }
    if (fr != FR_OK)
        return fr;
    fr = dump3ds_write_dec_u64_line(fp, section, "decrypt_attempt_count", (uint64_t)(keyslot_candidate_count * ctr_variant_count * 8u));
    if (fr != FR_OK)
        return fr;

    for (index_u32 = 0u; index_u32 < keyslot_candidate_count; ++index_u32) {
        uint32_t ctr_variant_index;
        uint32_t keyslot = keyslot_candidates[index_u32];
        for (ctr_variant_index = 0u; ctr_variant_index < ctr_variant_count; ++ctr_variant_index) {
            uint32_t io_index;
            dump3ds_build_ncch_ctr_variant(ncch, (uint32_t)romfs_offset_bytes, 3u, ctr_variant_index, ctr_guess);
            for (io_index = 0u; io_index < 8u; ++io_index, ++candidate_index) {
                char prefix[48];
                char name[96];
                bool io_big_endian = ((io_index & 2u) != 0u);
                bool io_normal_order = ((io_index & 1u) == 0u);
                bool ctr_little_endian = ((io_index & 4u) != 0u);
                int dec_rc;
                bool ivfc_valid;
                const romfs_ivfc_header_t *dec_ivfc;

                pos = dump3ds_txt_append_str(prefix, 0, (int)sizeof(prefix), "decrypt_candidate");
                pos = dump3ds_txt_append_dec_u64(prefix, pos, (int)sizeof(prefix), candidate_index);
                dump3ds_txt_terminate(prefix, pos, (int)sizeof(prefix));

                dump3ds_build_subfield_name(prefix, "name", name, (uint32_t)sizeof(name));
                fr = dump3ds_write_ascii_line(fp, section, name, (const BYTE *)candidate_name[io_index], (uint32_t)strlen(candidate_name[io_index]));
                if (fr != FR_OK)
                    return fr;
                dump3ds_build_subfield_name(prefix, "keyslot", name, (uint32_t)sizeof(name));
                fr = dump3ds_write_hex_u32_line(fp, section, name, keyslot);
                if (fr != FR_OK)
                    return fr;
                dump3ds_build_subfield_name(prefix, "ctr_variant_index", name, (uint32_t)sizeof(name));
                fr = dump3ds_write_dec_u64_line(fp, section, name, (uint64_t)ctr_variant_index);
                if (fr != FR_OK)
                    return fr;
                dump3ds_build_subfield_name(prefix, "ctr_variant_name", name, (uint32_t)sizeof(name));
                fr = dump3ds_write_ascii_line(fp, section, name, (const BYTE *)dump3ds_get_ncch_ctr_variant_name(ctr_variant_index), (uint32_t)strlen(dump3ds_get_ncch_ctr_variant_name(ctr_variant_index)));
                if (fr != FR_OK)
                    return fr;
                dump3ds_build_subfield_name(prefix, "ctr_0x10", name, (uint32_t)sizeof(name));
                fr = dump3ds_write_hex_bytes_chunked(fp, section, name, ctr_guess, 0x10u, 32u);
                if (fr != FR_OK)
                    return fr;
                dump3ds_build_subfield_name(prefix, "io_big_endian", name, (uint32_t)sizeof(name));
                fr = dump3ds_write_dec_u64_line(fp, section, name, io_big_endian ? 1u : 0u);
                if (fr != FR_OK)
                    return fr;
                dump3ds_build_subfield_name(prefix, "io_normal_order", name, (uint32_t)sizeof(name));
                fr = dump3ds_write_dec_u64_line(fp, section, name, io_normal_order ? 1u : 0u);
                if (fr != FR_OK)
                    return fr;

                memset(decrypt_probe, 0, 0x200u);
                if (no_crypto_flag_guess || fixed_key_flag_guess) {
                    memcpy(decrypt_probe, romfs_probe, 0x200u);
                    dec_rc = 1;
                } else {
                    dec_rc = dump3ds_aes_crypt_ctr_range(keyslot,
                                                             partition->signature,
                                                             ctr_guess,
                                                             0u,
                                                             romfs_probe,
                                                             decrypt_probe,
                                                             0x200u,
                                                             io_big_endian,
                                                             io_normal_order,
                                                             ctr_little_endian);
                }

                dump3ds_build_subfield_name(prefix, "ctr_little_endian", name, (uint32_t)sizeof(name));
                fr = dump3ds_write_dec_u64_line(fp, section, name, ctr_little_endian ? 1u : 0u);
                if (fr != FR_OK)
                    return fr;
                dump3ds_build_subfield_name(prefix, "decrypt_rc", name, (uint32_t)sizeof(name));
                fr = dump3ds_write_hex_u32_line(fp, section, name, (uint32_t)dec_rc);
                if (fr != FR_OK)
                    return fr;
                dump3ds_build_subfield_name(prefix, "first_0x10", name, (uint32_t)sizeof(name));
                fr = dump3ds_write_hex_bytes_chunked(fp, section, name, decrypt_probe, 0x10u, 32u);
                if (fr != FR_OK)
                    return fr;

                dec_ivfc = (const romfs_ivfc_header_t *)decrypt_probe;
                ivfc_valid = (memcmp(dec_ivfc->magic, ivfc_magic, 4u) == 0) && (pack_le32_from_bytes(dec_ivfc->magic_number) == 0x00010000u);
                dump3ds_build_subfield_name(prefix, "ivfc_magic_ascii", name, (uint32_t)sizeof(name));
                fr = dump3ds_write_ascii_line(fp, section, name, dec_ivfc->magic, 4u);
                if (fr != FR_OK)
                    return fr;
                dump3ds_build_subfield_name(prefix, "ivfc_magic_raw", name, (uint32_t)sizeof(name));
                fr = dump3ds_write_hex_u32_line(fp, section, name, pack_le32_from_bytes(dec_ivfc->magic));
                if (fr != FR_OK)
                    return fr;
                dump3ds_build_subfield_name(prefix, "ivfc_magic_number", name, (uint32_t)sizeof(name));
                fr = dump3ds_write_hex_u32_line(fp, section, name, pack_le32_from_bytes(dec_ivfc->magic_number));
                if (fr != FR_OK)
                    return fr;
                dump3ds_build_subfield_name(prefix, "ivfc_header_valid", name, (uint32_t)sizeof(name));
                fr = dump3ds_write_dec_u64_line(fp, section, name, ivfc_valid ? 1u : 0u);
                if (fr != FR_OK)
                    return fr;

                if (ivfc_valid && best_candidate_index == 0xFFFFFFFFu) {
                    best_candidate_index = candidate_index;
                    best_candidate_rc = dec_rc;
                    best_io_big_endian = io_big_endian;
                    best_io_normal_order = io_normal_order;
                    best_ctr_little_endian = ctr_little_endian;
                    best_keyslot = keyslot;
                    best_ctr_variant = ctr_variant_index;
                    memcpy(best_ctr_guess, ctr_guess, sizeof(best_ctr_guess));
                    memcpy(romfs_probe, decrypt_probe, 0x200u);
                }
            }
        }
    }

    fr = dump3ds_write_hex_u32_line(fp, section, "decrypt_best_candidate_index", best_candidate_index);
    if (fr != FR_OK)
        return fr;
    fr = dump3ds_write_hex_u32_line(fp, section, "decrypt_best_candidate_rc", (uint32_t)best_candidate_rc);
    if (fr != FR_OK)
        return fr;
    fr = dump3ds_write_hex_u32_line(fp, section, "decrypt_best_keyslot", best_keyslot);
    if (fr != FR_OK)
        return fr;
    fr = dump3ds_write_hex_u32_line(fp, section, "decrypt_best_ctr_variant", best_ctr_variant);
    if (fr != FR_OK)
        return fr;
    if (best_ctr_variant != 0xFFFFFFFFu) {
        fr = dump3ds_write_ascii_line(fp, section, "decrypt_best_ctr_variant_name", (const BYTE *)dump3ds_get_ncch_ctr_variant_name(best_ctr_variant), (uint32_t)strlen(dump3ds_get_ncch_ctr_variant_name(best_ctr_variant)));
        if (fr != FR_OK)
            return fr;
    }
    fr = dump3ds_write_dec_u64_line(fp, section, "decrypt_best_io_big_endian", best_io_big_endian ? 1u : 0u);
    if (fr == FR_OK)
        fr = dump3ds_write_dec_u64_line(fp, section, "decrypt_best_io_normal_order", best_io_normal_order ? 1u : 0u);
    if (fr == FR_OK)
        fr = dump3ds_write_dec_u64_line(fp, section, "decrypt_best_ctr_little_endian", best_ctr_little_endian ? 1u : 0u);
    if (fr == FR_OK)
        fr = dump3ds_write_hex_bytes_chunked(fp, section, "decrypt_best_ctr_0x10", best_ctr_guess, 0x10u, 32u);
    if (fr != FR_OK)
        return fr;

    if (best_candidate_index != 0xFFFFFFFFu) {
        const romfs_ivfc_header_t *ivfc = (const romfs_ivfc_header_t *)romfs_probe;
        uint64_t level3_logical_offset = pack_le64_from_bytes(ivfc->level3_logical_offset);
        uint64_t level3_physical_offset = dump3ds_romfs_level3_physical_offset(ivfc);
        uint64_t level3_absolute_offset_bytes = romfs_absolute_offset_bytes + level3_physical_offset;
        uint32_t level3_size_probe = (uint32_t)sizeof(g_dump3ds_romfs_level3_probe);

        fr = dump3ds_write_hex_bytes_chunked(fp, section, "decrypted_romfs_first_0x200", romfs_probe, 0x200u, 32u);
        if (fr == FR_OK)
            fr = dump3ds_write_ascii_line(fp, section, "decrypted_ivfc_magic_ascii", ivfc->magic, 4u);
        if (fr == FR_OK)
            fr = dump3ds_write_hex_u32_line(fp, section, "decrypted_ivfc_magic_raw", pack_le32_from_bytes(ivfc->magic));
        if (fr == FR_OK)
            fr = dump3ds_write_hex_u32_line(fp, section, "decrypted_ivfc_magic_number", pack_le32_from_bytes(ivfc->magic_number));
        if (fr == FR_OK)
            fr = dump3ds_write_dec_u64_line(fp, section, "decrypted_ivfc_header_valid", 1u);
        if (fr == FR_OK)
            fr = dump3ds_write_dec_u64_line(fp, section, "decrypted_master_hash_size", (uint64_t)pack_le32_from_bytes(ivfc->master_hash_size));
        if (fr == FR_OK)
            fr = dump3ds_write_hex_u64_line(fp, section, "decrypted_level1_logical_offset", pack_le64_from_bytes(ivfc->level1_logical_offset));
        if (fr == FR_OK)
            fr = dump3ds_write_dec_u64_line(fp, section, "decrypted_level1_hashdata_size", pack_le64_from_bytes(ivfc->level1_hashdata_size));
        if (fr == FR_OK)
            fr = dump3ds_write_hex_u32_line(fp, section, "decrypted_level1_block_size_log2", pack_le32_from_bytes(ivfc->level1_block_size_log2));
        if (fr == FR_OK)
            fr = dump3ds_write_hex_u64_line(fp, section, "decrypted_level2_logical_offset", pack_le64_from_bytes(ivfc->level2_logical_offset));
        if (fr == FR_OK)
            fr = dump3ds_write_dec_u64_line(fp, section, "decrypted_level2_hashdata_size", pack_le64_from_bytes(ivfc->level2_hashdata_size));
        if (fr == FR_OK)
            fr = dump3ds_write_hex_u32_line(fp, section, "decrypted_level2_block_size_log2", pack_le32_from_bytes(ivfc->level2_block_size_log2));
        if (fr == FR_OK)
            fr = dump3ds_write_hex_u64_line(fp, section, "decrypted_level3_logical_offset", level3_logical_offset);
        if (fr == FR_OK)
            fr = dump3ds_write_hex_u64_line(fp, section, "decrypted_level3_physical_offset", level3_physical_offset);
        if (fr == FR_OK)
            fr = dump3ds_write_dec_u64_line(fp, section, "decrypted_level3_hashdata_size", pack_le64_from_bytes(ivfc->level3_hashdata_size));
        if (fr == FR_OK)
            fr = dump3ds_write_hex_u32_line(fp, section, "decrypted_level3_block_size_log2", pack_le32_from_bytes(ivfc->level3_block_size_log2));
        if (fr == FR_OK)
            fr = dump3ds_write_hex_u64_line(fp, section, "decrypted_level3_absolute_offset_bytes", level3_absolute_offset_bytes);
        if (fr != FR_OK)
            return fr;

        if (level3_size_probe > romfs_total_size_bytes)
            level3_size_probe = (uint32_t)romfs_total_size_bytes;
        if (level3_size_probe > 0u) {
            int dec_level3_rc = -1;
            uint32_t dir_meta_table_offset;
            uint32_t dir_meta_table_length;
            uint32_t file_meta_table_offset;
            uint32_t file_meta_table_length;
            uint32_t file_data_offset;
            uint32_t root_first_child_dir = 0xFFFFFFFFu;
            uint32_t root_first_file = 0xFFFFFFFFu;
            const romfs_level3_header_t *level3;

            memset(level3_probe, 0, sizeof(g_dump3ds_romfs_level3_probe));
            level3_read_rc = dump3ds_read_bf_window_retry_chunked((uint32_t)level3_absolute_offset_bytes,
                                                                   level3_probe,
                                                                   level3_size_probe,
                                                                   0x1000u,
                                                                   &level3_read_words,
                                                                   initial_data_words,
                                                                   id1,
                                                                   id2);
            fr = dump3ds_write_hex_u32_line(fp, section, "decrypted_level3_read_rc", (uint32_t)level3_read_rc);
            if (fr != FR_OK)
                return fr;
            fr = dump3ds_write_dec_u64_line(fp, section, "decrypted_level3_read_words", (uint64_t)level3_read_words);
            if (fr == FR_OK)
                fr = dump3ds_write_dec_u64_line(fp, section, "decrypted_level3_probe_size", (uint64_t)level3_size_probe);
            if (fr != FR_OK)
                return fr;

            if (level3_read_rc == 0) {
                memset(decrypt_probe, 0, level3_size_probe);
                dec_level3_rc = dump3ds_aes_crypt_ctr_range(best_keyslot,
                                                                partition->signature,
                                                                best_ctr_guess,
                                                                level3_physical_offset,
                                                                level3_probe,
                                                                decrypt_probe,
                                                                level3_size_probe,
                                                                best_io_big_endian,
                                                                best_io_normal_order,
                                                                best_ctr_little_endian);
                fr = dump3ds_write_hex_u32_line(fp, section, "decrypted_level3_decrypt_rc", (uint32_t)dec_level3_rc);
                if (fr != FR_OK)
                    return fr;
                if (dec_level3_rc == 0) {
                    level3 = (const romfs_level3_header_t *)decrypt_probe;
                    dir_meta_table_offset = pack_le32_from_bytes(level3->dir_meta_table_offset);
                    dir_meta_table_length = pack_le32_from_bytes(level3->dir_meta_table_length);
                    file_meta_table_offset = pack_le32_from_bytes(level3->file_meta_table_offset);
                    file_meta_table_length = pack_le32_from_bytes(level3->file_meta_table_length);
                    file_data_offset = pack_le32_from_bytes(level3->file_data_offset);
                    fr = dump3ds_write_hex_bytes_chunked(fp, section, "decrypted_level3_first_probe", decrypt_probe, level3_size_probe, 32u);
                    if (fr == FR_OK)
                        fr = dump3ds_write_dec_u64_line(fp, section, "decrypted_level3_header_length", (uint64_t)pack_le32_from_bytes(level3->header_length));
                    if (fr == FR_OK)
                        fr = dump3ds_write_hex_u32_line(fp, section, "decrypted_dir_hash_table_offset", pack_le32_from_bytes(level3->dir_hash_table_offset));
                    if (fr == FR_OK)
                        fr = dump3ds_write_dec_u64_line(fp, section, "decrypted_dir_hash_table_length", (uint64_t)pack_le32_from_bytes(level3->dir_hash_table_length));
                    if (fr == FR_OK)
                        fr = dump3ds_write_hex_u32_line(fp, section, "decrypted_dir_meta_table_offset", dir_meta_table_offset);
                    if (fr == FR_OK)
                        fr = dump3ds_write_dec_u64_line(fp, section, "decrypted_dir_meta_table_length", (uint64_t)dir_meta_table_length);
                    if (fr == FR_OK)
                        fr = dump3ds_write_hex_u32_line(fp, section, "decrypted_file_hash_table_offset", pack_le32_from_bytes(level3->file_hash_table_offset));
                    if (fr == FR_OK)
                        fr = dump3ds_write_dec_u64_line(fp, section, "decrypted_file_hash_table_length", (uint64_t)pack_le32_from_bytes(level3->file_hash_table_length));
                    if (fr == FR_OK)
                        fr = dump3ds_write_hex_u32_line(fp, section, "decrypted_file_meta_table_offset", file_meta_table_offset);
                    if (fr == FR_OK)
                        fr = dump3ds_write_dec_u64_line(fp, section, "decrypted_file_meta_table_length", (uint64_t)file_meta_table_length);
                    if (fr == FR_OK)
                        fr = dump3ds_write_hex_u32_line(fp, section, "decrypted_file_data_offset", file_data_offset);
                    if (fr != FR_OK)
                        return fr;

                    if (partition_index < 8u)
                        g_dump3ds_txt_romfs_root_dir_base[partition_index] = level3_absolute_offset_bytes + (uint64_t)dir_meta_table_offset;
                    fr = dump3ds_write_romfs_dir_entry(fp, section, "decrypted_root_dir", decrypt_probe, level3_size_probe, dir_meta_table_offset, file_meta_table_offset, 0u);
                    if (fr != FR_OK)
                        return fr;

                    if (dump3ds_buffer_has_span(level3_size_probe, dir_meta_table_offset, (uint32_t)sizeof(romfs_dir_meta_fixed_t))) {
                        const romfs_dir_meta_fixed_t *root_dir = (const romfs_dir_meta_fixed_t *)(decrypt_probe + dir_meta_table_offset);
                        root_first_child_dir = pack_le32_from_bytes(root_dir->child_dir_offset);
                        root_first_file = pack_le32_from_bytes(root_dir->first_file_offset);
                        if (root_first_child_dir != 0xFFFFFFFFu) {
                            if (partition_index < 8u)
                                g_dump3ds_txt_romfs_root_first_child_dir_base[partition_index] = level3_absolute_offset_bytes + (uint64_t)dir_meta_table_offset + (uint64_t)root_first_child_dir;
                            fr = dump3ds_write_romfs_dir_entry(fp, section, "decrypted_root_first_child_dir", decrypt_probe, level3_size_probe, dir_meta_table_offset, file_meta_table_offset, root_first_child_dir);
                            if (fr != FR_OK)
                                return fr;
                        }
                        if (root_first_file != 0xFFFFFFFFu) {
                            if (partition_index < 8u)
                                g_dump3ds_txt_romfs_root_first_file_base[partition_index] = level3_absolute_offset_bytes + (uint64_t)file_meta_table_offset + (uint64_t)root_first_file;
                            fr = dump3ds_write_romfs_file_entry(fp, section, "decrypted_root_first_file", decrypt_probe, level3_size_probe, file_meta_table_offset, file_data_offset, root_first_file, romfs_absolute_offset_bytes + level3_physical_offset);
                            if (fr != FR_OK)
                                return fr;
                        }
                    }

                    fr = dump3ds_write_romfs_decrypted_tree_listing(fp,
                                                                    section,
                                                                    decrypt_probe,
                                                                    level3_size_probe,
                                                                    dir_meta_table_offset,
                                                                    dir_meta_table_length,
                                                                    file_meta_table_offset,
                                                                    file_meta_table_length,
                                                                    file_data_offset,
                                                                    romfs_absolute_offset_bytes + level3_physical_offset);
                    if (fr != FR_OK)
                        return fr;
                }
            }
        }
    }
    return FR_OK;
}

static void dump3ds_build_header_info_path(const char *base_path, char *out, uint32_t cap)
{
    uint32_t i = 0u;
    uint32_t pos = 0u;
    uint32_t dot = 0xFFFFFFFFu;
    if (!out || cap == 0u)
        return;
    while (pos + 1u < cap && base_path && base_path[i] != '\0') {
        out[pos] = base_path[i];
        if (base_path[i] == '.')
            dot = pos;
        ++pos;
        ++i;
    }
    if (dot != 0xFFFFFFFFu)
        pos = dot;
    if (pos + 4u < cap) {
        out[pos++] = '.';
        out[pos++] = 'T';
        out[pos++] = 'X';
        out[pos++] = 'T';
    }
    out[pos] = '\0';
}

static void dump3ds_build_header_diag_path(const char *base_path, char *out, uint32_t cap)
{
    uint32_t i = 0u;
    uint32_t pos = 0u;
    uint32_t dot = 0xFFFFFFFFu;
    if (!out || cap == 0u)
        return;
    while (pos + 1u < cap && base_path && base_path[i] != '\0') {
        out[pos] = base_path[i];
        if (base_path[i] == '.')
            dot = pos;
        ++pos;
        ++i;
    }
    if (dot != 0xFFFFFFFFu)
        pos = dot;
    if (pos + 4u < cap) {
        out[pos++] = '.';
        out[pos++] = 'D';
        out[pos++] = 'I';
        out[pos++] = 'A';
    }
    out[pos] = '\0';
}

static FRESULT dump3ds_append_file_to_open_file(FIL *dst, const char *src_path)
{
    FIL src;
    BYTE copy_buf[512];
    FRESULT fr;

    fr = f_open(&src, src_path, FA_READ | FA_OPEN_EXISTING);
    if (fr != FR_OK)
        return fr;

    for (;;) {
        UINT br = 0u;
        UINT bw = 0u;
        fr = f_read(&src, copy_buf, (UINT)sizeof(copy_buf), &br);
        if (fr != FR_OK)
            break;
        if (br == 0u)
            break;
        fr = f_write(dst, copy_buf, br, &bw);
        if (fr != FR_OK)
            break;
        if (bw != br) {
            fr = FR_DISK_ERR;
            break;
        }
    }

    FRESULT close_fr = f_close(&src);
    if (fr == FR_OK)
        fr = close_fr;

    return fr;
}

/* Public entry point used after the CCI header is available. It emits one TXT
 * file containing raw structure members first and diagnostic probes at the end.
 */
FRESULT dump3ds_export_header_info_file(const char *base_path,
                                            const BYTE *chunk,
                                            uint32_t *initial_data_words,
                                            uint32_t *id1,
                                            uint32_t *id2)
{
    const ncsd_cart_header_t *ncsd;
    const card_info_header_t *card_info;
    const ctr_initial_data_t *initial_data;
    const ncch_header_copy_t *ncch;
    char txt_path[64];
    char diag_path[64];
    FIL fp;
    FIL diag_fp;
    uint32_t diag_opened = 0u;
    FRESULT fr;
    uint32_t i;

    if (!base_path || !chunk)
        return FR_INVALID_OBJECT;

    ncsd = (const ncsd_cart_header_t *)(chunk + 0x000u);
    card_info = (const card_info_header_t *)(chunk + 0x200u);
    initial_data = (const ctr_initial_data_t *)(chunk + 0x1000u);
    ncch = (const ncch_header_copy_t *)(chunk + 0x1100u);

    dump3ds_build_header_info_path(base_path, txt_path, (uint32_t)sizeof(txt_path));
    if (dump3ds_diagnostic_report_enabled())
        dump3ds_build_header_diag_path(base_path, diag_path, (uint32_t)sizeof(diag_path));

    fr = f_open(&fp, txt_path, FA_WRITE | FA_CREATE_ALWAYS);
    if (fr != FR_OK)
        return fr;

    if (dump3ds_diagnostic_report_enabled()) {
        (void)f_unlink(diag_path);
        fr = f_open(&diag_fp, diag_path, FA_WRITE | FA_CREATE_ALWAYS);
        if (fr != FR_OK) {
            (void)f_close(&fp);
            return fr;
        }
        diag_opened = 1u;
        g_dump3ds_txt_diag_fp = &diag_fp;
        g_dump3ds_txt_route_diagnostic = 1u;
    }

    fr = dump3ds_write_line(&fp, "3DS HEADER INFO");
    if (fr == FR_OK)
        fr = dump3ds_write_line(&fp, "");

    if (fr == FR_OK)
        fr = dump3ds_write_header_banner(&fp, "[NCSD]");
    if (fr == FR_OK)
        fr = dump3ds_write_hex_bytes_chunked(&fp, "NCSD", "signature", ncsd->signature, (uint32_t)sizeof(ncsd->signature), 32u);
    if (fr == FR_OK)
        fr = dump3ds_write_ascii_line(&fp, "NCSD", "magic_ascii", ncsd->magic, 4u);
    if (fr == FR_OK)
        fr = dump3ds_write_hex_u32_line(&fp, "NCSD", "magic_raw", pack_le32_from_bytes(ncsd->magic));
    if (fr == FR_OK)
        fr = dump3ds_write_dec_u64_line(&fp, "NCSD", "image_size_media_units", (uint64_t)pack_le32_from_bytes(ncsd->image_size_media_units));
    if (fr == FR_OK)
        fr = dump3ds_write_dec_u64_line(&fp, "NCSD", "image_size_bytes", ((uint64_t)pack_le32_from_bytes(ncsd->image_size_media_units)) * 0x200ull);
    if (fr == FR_OK)
        fr = dump3ds_write_hex_u64_line(&fp, "NCSD", "media_id", pack_le64_from_bytes(ncsd->media_id));
    if (fr == FR_OK)
        fr = dump3ds_write_hex_bytes_chunked(&fp, "NCSD", "partition_fs_type", ncsd->partition_fs_type, (uint32_t)sizeof(ncsd->partition_fs_type), 8u);
    if (fr == FR_OK)
        fr = dump3ds_write_hex_bytes_chunked(&fp, "NCSD", "partition_crypt_type", ncsd->partition_crypt_type, (uint32_t)sizeof(ncsd->partition_crypt_type), 8u);
    for (i = 0u; fr == FR_OK && i < 8u; ++i) {
        char name[48];
        int pos = 0;
        pos = dump3ds_txt_append_str(name, pos, (int)sizeof(name), "partition_table[");
        pos = dump3ds_txt_append_dec_u64(name, pos, (int)sizeof(name), i);
        pos = dump3ds_txt_append_str(name, pos, (int)sizeof(name), "].offset_media_units");
        dump3ds_txt_terminate(name, pos, (int)sizeof(name));
        fr = dump3ds_write_dec_u64_line(&fp, "NCSD", name, (uint64_t)pack_le32_from_bytes(ncsd->partition_table[i].offset_media_units));
        if (fr != FR_OK)
            break;
        pos = 0;
        pos = dump3ds_txt_append_str(name, pos, (int)sizeof(name), "partition_table[");
        pos = dump3ds_txt_append_dec_u64(name, pos, (int)sizeof(name), i);
        pos = dump3ds_txt_append_str(name, pos, (int)sizeof(name), "].size_media_units");
        dump3ds_txt_terminate(name, pos, (int)sizeof(name));
        fr = dump3ds_write_dec_u64_line(&fp, "NCSD", name, (uint64_t)pack_le32_from_bytes(ncsd->partition_table[i].size_media_units));
    }
    if (fr == FR_OK)
        fr = dump3ds_write_hex_bytes_chunked(&fp, "NCSD", "exheader_sha256", ncsd->exheader_sha256, (uint32_t)sizeof(ncsd->exheader_sha256), 32u);
    if (fr == FR_OK)
        fr = dump3ds_write_dec_u64_line(&fp, "NCSD", "additional_header_size", (uint64_t)pack_le32_from_bytes(ncsd->additional_header_size));
    if (fr == FR_OK)
        fr = dump3ds_write_dec_u64_line(&fp, "NCSD", "sector_zero_offset", (uint64_t)pack_le32_from_bytes(ncsd->sector_zero_offset));
    if (fr == FR_OK)
        fr = dump3ds_write_dec_u64_line(&fp, "NCSD", "backup_write_wait_time", (uint64_t)ncsd->backup_write_wait_time);
    if (fr == FR_OK)
        fr = dump3ds_write_hex_u32_line(&fp, "NCSD", "save_crypto_method", (uint32_t)ncsd->save_crypto_method);
    if (fr == FR_OK)
        fr = dump3ds_write_hex_u32_line(&fp, "NCSD", "partition_flag_18a", (uint32_t)ncsd->partition_flag_18a);
    if (fr == FR_OK)
        fr = dump3ds_write_hex_u32_line(&fp, "NCSD", "media_card_device_sdk3", (uint32_t)ncsd->media_card_device_sdk3);
    if (fr == FR_OK)
        fr = dump3ds_write_hex_u32_line(&fp, "NCSD", "media_platform_index", (uint32_t)ncsd->media_platform_index);
    if (fr == FR_OK)
        fr = dump3ds_write_hex_u32_line(&fp, "NCSD", "media_type_index", (uint32_t)ncsd->media_type_index);
    if (fr == FR_OK)
        fr = dump3ds_write_hex_u32_line(&fp, "NCSD", "media_unit_size_shift", (uint32_t)ncsd->media_unit_size_shift);
    if (fr == FR_OK)
        fr = dump3ds_write_hex_u32_line(&fp, "NCSD", "media_card_device_sdk2", (uint32_t)ncsd->media_card_device_sdk2);
    for (i = 0u; fr == FR_OK && i < 8u; ++i) {
        char name[40];
        int pos = 0;
        pos = dump3ds_txt_append_str(name, pos, (int)sizeof(name), "partition_id_table[");
        pos = dump3ds_txt_append_dec_u64(name, pos, (int)sizeof(name), i);
        pos = dump3ds_txt_append_char(name, pos, (int)sizeof(name), ']');
        dump3ds_txt_terminate(name, pos, (int)sizeof(name));
        fr = dump3ds_write_hex_u64_line(&fp, "NCSD", name, pack_le64_from_bytes(ncsd->partition_id_table[i]));
    }
    if (fr == FR_OK)
        fr = dump3ds_write_hex_bytes_chunked(&fp, "NCSD", "reserved_1d0", ncsd->reserved_1d0, (uint32_t)sizeof(ncsd->reserved_1d0), 32u);
    if (fr == FR_OK)
        fr = dump3ds_write_hex_bytes_chunked(&fp, "NCSD", "reserved_1f0", ncsd->reserved_1f0, (uint32_t)sizeof(ncsd->reserved_1f0), 16u);
    if (fr == FR_OK)
        fr = dump3ds_write_hex_u32_line(&fp, "NCSD", "card_device_flag_1fe", (uint32_t)ncsd->card_device_flag_1fe);
    if (fr == FR_OK)
        fr = dump3ds_write_hex_u32_line(&fp, "NCSD", "card_device_flag_1ff", (uint32_t)ncsd->card_device_flag_1ff);

    if (fr == FR_OK)
        fr = dump3ds_write_line(&fp, "");
    if (fr == FR_OK)
        fr = dump3ds_write_header_banner(&fp, "[CardInfo]");
    if (fr == FR_OK)
        fr = dump3ds_write_hex_u32_line(&fp, "CardInfo", "writable_address_media_units", pack_le32_from_bytes(card_info->writable_address_media_units));
    if (fr == FR_OK)
        fr = dump3ds_write_hex_u32_line(&fp, "CardInfo", "card_info_bitmask", pack_le32_from_bytes(card_info->card_info_bitmask));
    if (fr == FR_OK)
        fr = dump3ds_write_hex_bytes_chunked(&fp, "CardInfo", "reserved_208", card_info->reserved_208, (uint32_t)sizeof(card_info->reserved_208), 32u);
    if (fr == FR_OK)
        fr = dump3ds_write_hex_u32_line(&fp, "CardInfo", "filled_size", pack_le32_from_bytes(card_info->filled_size));
    if (fr == FR_OK)
        fr = dump3ds_write_hex_bytes_chunked(&fp, "CardInfo", "reserved_304", card_info->reserved_304, (uint32_t)sizeof(card_info->reserved_304), 12u);
    if (fr == FR_OK)
        fr = dump3ds_write_hex_u16_line(&fp, "CardInfo", "title_version", pack_le16_from_bytes(card_info->title_version));
    if (fr == FR_OK)
        fr = dump3ds_write_hex_u16_line(&fp, "CardInfo", "card_revision", pack_le16_from_bytes(card_info->card_revision));
    if (fr == FR_OK)
        fr = dump3ds_write_hex_bytes_chunked(&fp, "CardInfo", "reserved_314", card_info->reserved_314, (uint32_t)sizeof(card_info->reserved_314), 12u);
    if (fr == FR_OK)
        fr = dump3ds_write_hex_u64_line(&fp, "CardInfo", "cver_title_id", pack_le64_from_bytes(card_info->cver_title_id));
    if (fr == FR_OK)
        fr = dump3ds_write_hex_u16_line(&fp, "CardInfo", "cver_title_version", pack_le16_from_bytes(card_info->cver_title_version));
    if (fr == FR_OK)
        fr = dump3ds_write_hex_bytes_chunked(&fp, "CardInfo", "reserved_32A", card_info->reserved_32A, (uint32_t)sizeof(card_info->reserved_32A), 32u);

    if (fr == FR_OK)
        fr = dump3ds_write_line(&fp, "");
    if (fr == FR_OK)
        fr = dump3ds_write_header_banner(&fp, "[InitialData]");
    if (fr == FR_OK)
        fr = dump3ds_write_hex_bytes_chunked(&fp, "InitialData", "seed", initial_data->seed, (uint32_t)sizeof(initial_data->seed), 16u);
    if (fr == FR_OK)
        fr = dump3ds_write_hex_u64_line(&fp, "InitialData", "seed_title_id_le", pack_le64_from_bytes(initial_data->seed));
    if (fr == FR_OK)
        fr = dump3ds_write_hex_bytes_chunked(&fp, "InitialData", "seed_reserved_08", initial_data->seed + 8u, 8u, 8u);
    if (fr == FR_OK)
        fr = dump3ds_write_hex_bytes_chunked(&fp, "InitialData", "title_key_encrypted", initial_data->title_key_encrypted, (uint32_t)sizeof(initial_data->title_key_encrypted), 16u);
    if (fr == FR_OK)
        fr = dump3ds_write_hex_bytes_chunked(&fp, "InitialData", "aes_ccm_mac", initial_data->aes_ccm_mac, (uint32_t)sizeof(initial_data->aes_ccm_mac), 16u);
    if (fr == FR_OK)
        fr = dump3ds_write_hex_bytes_chunked(&fp, "InitialData", "aes_ccm_nonce", initial_data->aes_ccm_nonce, (uint32_t)sizeof(initial_data->aes_ccm_nonce), 12u);
    if (fr == FR_OK)
        fr = dump3ds_write_hex_bytes_chunked(&fp, "InitialData", "reserved_03C", initial_data->reserved_03C, (uint32_t)sizeof(initial_data->reserved_03C), 32u);
    if (fr == FR_OK)
        fr = dump3ds_write_hex_bytes_chunked(&fp, "InitialData", "ncch_header_copy", initial_data->ncch_header_copy, (uint32_t)sizeof(initial_data->ncch_header_copy), 32u);

    if (fr == FR_OK)
        fr = dump3ds_write_line(&fp, "");
    if (fr == FR_OK)
        fr = dump3ds_write_header_banner(&fp, "[NCCH]");
    if (fr == FR_OK)
        fr = dump3ds_write_ascii_line(&fp, "NCCH", "magic_ascii", ncch->magic, 4u);
    if (fr == FR_OK)
        fr = dump3ds_write_hex_u32_line(&fp, "NCCH", "magic_raw", pack_le32_from_bytes(ncch->magic));
    if (fr == FR_OK)
        fr = dump3ds_write_dec_u64_line(&fp, "NCCH", "content_size_media_units", (uint64_t)pack_le32_from_bytes(ncch->content_size_media_units));
    if (fr == FR_OK)
        fr = dump3ds_write_dec_u64_line(&fp, "NCCH", "content_size_bytes", ((uint64_t)pack_le32_from_bytes(ncch->content_size_media_units)) * 0x200ull);
    if (fr == FR_OK)
        fr = dump3ds_write_hex_u64_line(&fp, "NCCH", "partition_id", pack_le64_from_bytes(ncch->partition_id));
    if (fr == FR_OK)
        fr = dump3ds_write_ascii_line(&fp, "NCCH", "maker_code_ascii", ncch->maker_code, 2u);
    if (fr == FR_OK)
        fr = dump3ds_write_hex_u16_line(&fp, "NCCH", "maker_code_raw", pack_le16_from_bytes(ncch->maker_code));
    if (fr == FR_OK)
        fr = dump3ds_write_hex_u16_line(&fp, "NCCH", "version", pack_le16_from_bytes(ncch->version));
    if (fr == FR_OK)
        fr = dump3ds_write_hex_u32_line(&fp, "NCCH", "seeddb_checksum", pack_le32_from_bytes(ncch->seeddb_checksum));
    if (fr == FR_OK)
        fr = dump3ds_write_hex_u64_line(&fp, "NCCH", "program_id", pack_le64_from_bytes(ncch->program_id));
    if (fr == FR_OK)
        fr = dump3ds_write_hex_bytes_chunked(&fp, "NCCH", "reserved_120", ncch->reserved_120, (uint32_t)sizeof(ncch->reserved_120), 16u);
    if (fr == FR_OK)
        fr = dump3ds_write_hex_bytes_chunked(&fp, "NCCH", "logo_region_hash", ncch->logo_region_hash, (uint32_t)sizeof(ncch->logo_region_hash), 32u);
    if (fr == FR_OK)
        fr = dump3ds_write_ascii_line(&fp, "NCCH", "product_code_ascii", ncch->product_code, (uint32_t)sizeof(ncch->product_code));
    if (fr == FR_OK)
        fr = dump3ds_write_hex_bytes_chunked(&fp, "NCCH", "product_code_raw", ncch->product_code, (uint32_t)sizeof(ncch->product_code), 16u);
    if (fr == FR_OK)
        fr = dump3ds_write_hex_bytes_chunked(&fp, "NCCH", "extended_header_hash", ncch->extended_header_hash, (uint32_t)sizeof(ncch->extended_header_hash), 32u);
    if (fr == FR_OK)
        fr = dump3ds_write_hex_u32_line(&fp, "NCCH", "extended_header_size_minus_400", pack_le32_from_bytes(ncch->extended_header_size_minus_400));
    if (fr == FR_OK)
        fr = dump3ds_write_hex_u32_line(&fp, "NCCH", "reserved_184", pack_le32_from_bytes(ncch->reserved_184));
    if (fr == FR_OK)
        fr = dump3ds_write_hex_bytes_chunked(&fp, "NCCH", "reserved_188_18A", ncch->reserved_188_18A, (uint32_t)sizeof(ncch->reserved_188_18A), 3u);
    if (fr == FR_OK)
        fr = dump3ds_write_hex_u32_line(&fp, "NCCH", "crypto_2nd_keyslot", (uint32_t)ncch->crypto_2nd_keyslot);
    if (fr == FR_OK)
        fr = dump3ds_write_hex_u32_line(&fp, "NCCH", "content_platform", (uint32_t)ncch->content_platform);
    if (fr == FR_OK)
        fr = dump3ds_write_hex_u32_line(&fp, "NCCH", "content_type", (uint32_t)ncch->content_type);
    if (fr == FR_OK)
        fr = dump3ds_write_hex_u32_line(&fp, "NCCH", "content_unit_size_shift", (uint32_t)ncch->content_unit_size_shift);
    if (fr == FR_OK)
        fr = dump3ds_write_hex_u32_line(&fp, "NCCH", "flags_18F", (uint32_t)ncch->flags_18F);
    if (fr == FR_OK)
        fr = dump3ds_write_dec_u64_line(&fp, "NCCH", "plain_region_offset_media_units", (uint64_t)pack_le32_from_bytes(ncch->plain_region_offset_media_units));
    if (fr == FR_OK)
        fr = dump3ds_write_dec_u64_line(&fp, "NCCH", "plain_region_size_media_units", (uint64_t)pack_le32_from_bytes(ncch->plain_region_size_media_units));
    if (fr == FR_OK)
        fr = dump3ds_write_dec_u64_line(&fp, "NCCH", "logo_region_offset_media_units", (uint64_t)pack_le32_from_bytes(ncch->logo_region_offset_media_units));
    if (fr == FR_OK)
        fr = dump3ds_write_dec_u64_line(&fp, "NCCH", "logo_region_size_media_units", (uint64_t)pack_le32_from_bytes(ncch->logo_region_size_media_units));
    if (fr == FR_OK)
        fr = dump3ds_write_dec_u64_line(&fp, "NCCH", "exefs_offset_media_units", (uint64_t)pack_le32_from_bytes(ncch->exefs_offset_media_units));
    if (fr == FR_OK)
        fr = dump3ds_write_dec_u64_line(&fp, "NCCH", "exefs_total_size_media_units", (uint64_t)pack_le32_from_bytes(ncch->exefs_total_size_media_units));
    if (fr == FR_OK)
        fr = dump3ds_write_dec_u64_line(&fp, "NCCH", "exefs_header_size_media_units", (uint64_t)pack_le32_from_bytes(ncch->exefs_header_size_media_units));
    if (fr == FR_OK)
        fr = dump3ds_write_hex_u32_line(&fp, "NCCH", "reserved_1AC", pack_le32_from_bytes(ncch->reserved_1AC));
    if (fr == FR_OK)
        fr = dump3ds_write_dec_u64_line(&fp, "NCCH", "romfs_offset_media_units", (uint64_t)pack_le32_from_bytes(ncch->romfs_offset_media_units));
    if (fr == FR_OK)
        fr = dump3ds_write_dec_u64_line(&fp, "NCCH", "romfs_total_size_media_units", (uint64_t)pack_le32_from_bytes(ncch->romfs_total_size_media_units));
    if (fr == FR_OK)
        fr = dump3ds_write_dec_u64_line(&fp, "NCCH", "romfs_header_size_media_units", (uint64_t)pack_le32_from_bytes(ncch->romfs_header_size_media_units));
    if (fr == FR_OK)
        fr = dump3ds_write_hex_u32_line(&fp, "NCCH", "reserved_1BC", pack_le32_from_bytes(ncch->reserved_1BC));
    if (fr == FR_OK)
        fr = dump3ds_write_hex_bytes_chunked(&fp, "NCCH", "exefs_superblock_hash", ncch->exefs_superblock_hash, (uint32_t)sizeof(ncch->exefs_superblock_hash), 32u);
    if (fr == FR_OK)
        fr = dump3ds_write_hex_bytes_chunked(&fp, "NCCH", "romfs_superblock_hash", ncch->romfs_superblock_hash, (uint32_t)sizeof(ncch->romfs_superblock_hash), 32u);

    if (fr == FR_OK) {
        static const uint32_t k_partition_indices[8] = { 0u, 1u, 2u, 3u, 4u, 5u, 6u, 7u };
        BYTE partition_header[0x200] __attribute__((aligned(DUMP3DS_BUF_ALIGN)));
        for (i = 0u; fr == FR_OK && i < 8u; ++i) {
            uint32_t partition_index = k_partition_indices[i];
            uint32_t offset_media_units = pack_le32_from_bytes(ncsd->partition_table[partition_index].offset_media_units);
            uint32_t size_media_units = pack_le32_from_bytes(ncsd->partition_table[partition_index].size_media_units);
            uint64_t offset_bytes64 = ((uint64_t)offset_media_units) * 0x200ull;
            uint64_t size_bytes64 = ((uint64_t)size_media_units) * 0x200ull;
            const BYTE *header_ptr = 0;
            char banner[48];
            char section[40];
            int pos;
            int read_rc = 0;
            uint32_t read_words = 0u;
            uint32_t idle_rd = 0u;
            uint32_t start_rd = 0u;
            uint32_t final_rd = 0u;

            if (partition_index < 8u)
                g_dump3ds_txt_partition_base[partition_index] = offset_bytes64;

            pos = dump3ds_txt_append_str(banner, 0, (int)sizeof(banner), "[Partition");
            pos = dump3ds_txt_append_dec_u64(banner, pos, (int)sizeof(banner), partition_index);
            pos = dump3ds_txt_append_str(banner, pos, (int)sizeof(banner), "_NCCH]");
            dump3ds_txt_terminate(banner, pos, (int)sizeof(banner));

            pos = dump3ds_txt_append_str(section, 0, (int)sizeof(section), "PartitionNCCH[");
            pos = dump3ds_txt_append_dec_u64(section, pos, (int)sizeof(section), partition_index);
            pos = dump3ds_txt_append_char(section, pos, (int)sizeof(section), ']');
            dump3ds_txt_terminate(section, pos, (int)sizeof(section));

            fr = dump3ds_write_line(&fp, "");
            if (fr != FR_OK)
                break;
            fr = dump3ds_write_header_banner(&fp, banner);
            if (fr != FR_OK)
                break;
            fr = dump3ds_write_dec_u64_line(&fp, section, "partition_index", (uint64_t)partition_index);
            if (fr != FR_OK)
                break;
            fr = dump3ds_write_dec_u64_line(&fp, section, "offset_media_units", (uint64_t)offset_media_units);
            if (fr != FR_OK)
                break;
            fr = dump3ds_write_dec_u64_line(&fp, section, "offset_bytes", offset_bytes64);
            if (fr != FR_OK)
                break;
            fr = dump3ds_write_dec_u64_line(&fp, section, "size_media_units", (uint64_t)size_media_units);
            if (fr != FR_OK)
                break;
            fr = dump3ds_write_dec_u64_line(&fp, section, "size_bytes", size_bytes64);
            if (fr != FR_OK)
                break;

            if (size_media_units == 0u) {
                fr = dump3ds_write_hex_u32_line(&fp, section, "read_rc", 0xFFFFFFFFu);
                continue;
            }

            if (offset_bytes64 + 0x200ull <= (uint64_t)DUMP3DS_CHUNK_SIZE) {
                header_ptr = chunk + (uint32_t)offset_bytes64;
            } else if (offset_bytes64 <= 0xFFFFFFFFull) {
                dump3ds_fill_bytes_ff(partition_header, (uint32_t)sizeof(partition_header));
                read_rc = dump3ds_read_bf_window((uint32_t)offset_bytes64,
                                                 partition_header,
                                                 0x200u,
                                                 &read_words,
                                                 &idle_rd,
                                                 &start_rd,
                                                 &final_rd);
                if ((read_rc != 0 || read_words != (0x200u / 4u)) && initial_data_words && id1 && id2) {
                    int retry_rc;
                    ctrcard0_bus_recover();
                    retry_rc = dump3ds_reenter_secure(initial_data_words, id1, id2);
                    if (retry_rc == 0) {
                        read_words = 0u;
                        idle_rd = 0u;
                        start_rd = 0u;
                        final_rd = 0u;
                        read_rc = dump3ds_read_bf_window((uint32_t)offset_bytes64,
                                                         partition_header,
                                                         0x200u,
                                                         &read_words,
                                                         &idle_rd,
                                                         &start_rd,
                                                         &final_rd);
                    } else {
                        read_rc = retry_rc;
                    }
                }
                if (read_rc == 0 && read_words == (0x200u / 4u))
                    header_ptr = partition_header;
            } else {
                read_rc = -217;
            }

            fr = dump3ds_write_hex_u32_line(&fp, section, "read_rc", (uint32_t)read_rc);
            if (fr != FR_OK)
                break;
            fr = dump3ds_write_dec_u64_line(&fp, section, "read_words", (uint64_t)read_words);
            if (fr != FR_OK)
                break;

            if (!header_ptr)
                continue;

            fr = dump3ds_write_hex_bytes_chunked(&fp,
                                                 section,
                                                 "signature",
                                                 ((const ncch_partition_header_t *)header_ptr)->signature,
                                                 0x100u,
                                                 32u);
            if (fr != FR_OK)
                break;

            const ncch_header_copy_t *partition_ncch = &((const ncch_partition_header_t *)header_ptr)->header;
            fr = dump3ds_write_ascii_line(&fp, section, "magic_ascii", partition_ncch->magic, 4u);
            if (fr == FR_OK)
                fr = dump3ds_write_hex_u32_line(&fp, section, "magic_raw", pack_le32_from_bytes(partition_ncch->magic));
            if (fr == FR_OK)
                fr = dump3ds_write_dec_u64_line(&fp, section, "content_size_media_units", (uint64_t)pack_le32_from_bytes(partition_ncch->content_size_media_units));
            if (fr == FR_OK)
                fr = dump3ds_write_dec_u64_line(&fp, section, "content_size_bytes", ((uint64_t)pack_le32_from_bytes(partition_ncch->content_size_media_units)) * 0x200ull);
            if (fr == FR_OK)
                fr = dump3ds_write_hex_u64_line(&fp, section, "partition_id", pack_le64_from_bytes(partition_ncch->partition_id));
            if (fr == FR_OK)
                fr = dump3ds_write_ascii_line(&fp, section, "maker_code_ascii", partition_ncch->maker_code, 2u);
            if (fr == FR_OK)
                fr = dump3ds_write_hex_u16_line(&fp, section, "maker_code_raw", pack_le16_from_bytes(partition_ncch->maker_code));
            if (fr == FR_OK)
                fr = dump3ds_write_hex_u16_line(&fp, section, "version", pack_le16_from_bytes(partition_ncch->version));
            if (fr == FR_OK)
                fr = dump3ds_write_hex_u32_line(&fp, section, "seeddb_checksum", pack_le32_from_bytes(partition_ncch->seeddb_checksum));
            if (fr == FR_OK)
                fr = dump3ds_write_hex_u64_line(&fp, section, "program_id", pack_le64_from_bytes(partition_ncch->program_id));
            if (fr == FR_OK)
                fr = dump3ds_write_hex_bytes_chunked(&fp, section, "reserved_120", partition_ncch->reserved_120, (uint32_t)sizeof(partition_ncch->reserved_120), 16u);
            if (fr == FR_OK)
                fr = dump3ds_write_hex_bytes_chunked(&fp, section, "logo_region_hash", partition_ncch->logo_region_hash, (uint32_t)sizeof(partition_ncch->logo_region_hash), 32u);
            if (fr == FR_OK)
                fr = dump3ds_write_ascii_line(&fp, section, "product_code_ascii", partition_ncch->product_code, (uint32_t)sizeof(partition_ncch->product_code));
            if (fr == FR_OK)
                fr = dump3ds_write_hex_bytes_chunked(&fp, section, "product_code_raw", partition_ncch->product_code, (uint32_t)sizeof(partition_ncch->product_code), 16u);
            if (fr == FR_OK)
                fr = dump3ds_write_hex_bytes_chunked(&fp, section, "extended_header_hash", partition_ncch->extended_header_hash, (uint32_t)sizeof(partition_ncch->extended_header_hash), 32u);
            if (fr == FR_OK)
                fr = dump3ds_write_hex_u32_line(&fp, section, "extended_header_size_minus_400", pack_le32_from_bytes(partition_ncch->extended_header_size_minus_400));
            if (fr == FR_OK)
                fr = dump3ds_write_hex_u32_line(&fp, section, "reserved_184", pack_le32_from_bytes(partition_ncch->reserved_184));
            if (fr == FR_OK)
                fr = dump3ds_write_hex_bytes_chunked(&fp, section, "reserved_188_18A", partition_ncch->reserved_188_18A, (uint32_t)sizeof(partition_ncch->reserved_188_18A), 3u);
            if (fr == FR_OK)
                fr = dump3ds_write_hex_u32_line(&fp, section, "crypto_2nd_keyslot", (uint32_t)partition_ncch->crypto_2nd_keyslot);
            if (fr == FR_OK)
                fr = dump3ds_write_hex_u32_line(&fp, section, "content_platform", (uint32_t)partition_ncch->content_platform);
            if (fr == FR_OK)
                fr = dump3ds_write_hex_u32_line(&fp, section, "content_type", (uint32_t)partition_ncch->content_type);
            if (fr == FR_OK)
                fr = dump3ds_write_hex_u32_line(&fp, section, "content_unit_size_shift", (uint32_t)partition_ncch->content_unit_size_shift);
            if (fr == FR_OK)
                fr = dump3ds_write_hex_u32_line(&fp, section, "flags_18F", (uint32_t)partition_ncch->flags_18F);
            if (fr == FR_OK)
                fr = dump3ds_write_dec_u64_line(&fp, section, "plain_region_offset_media_units", (uint64_t)pack_le32_from_bytes(partition_ncch->plain_region_offset_media_units));
            if (fr == FR_OK)
                fr = dump3ds_write_dec_u64_line(&fp, section, "plain_region_size_media_units", (uint64_t)pack_le32_from_bytes(partition_ncch->plain_region_size_media_units));
            if (fr == FR_OK)
                fr = dump3ds_write_dec_u64_line(&fp, section, "logo_region_offset_media_units", (uint64_t)pack_le32_from_bytes(partition_ncch->logo_region_offset_media_units));
            if (fr == FR_OK)
                fr = dump3ds_write_dec_u64_line(&fp, section, "logo_region_size_media_units", (uint64_t)pack_le32_from_bytes(partition_ncch->logo_region_size_media_units));
            if (fr == FR_OK)
                fr = dump3ds_write_dec_u64_line(&fp, section, "exefs_offset_media_units", (uint64_t)pack_le32_from_bytes(partition_ncch->exefs_offset_media_units));
            if (fr == FR_OK)
                fr = dump3ds_write_dec_u64_line(&fp, section, "exefs_total_size_media_units", (uint64_t)pack_le32_from_bytes(partition_ncch->exefs_total_size_media_units));
            if (fr == FR_OK)
                fr = dump3ds_write_dec_u64_line(&fp, section, "exefs_header_size_media_units", (uint64_t)pack_le32_from_bytes(partition_ncch->exefs_header_size_media_units));
            if (fr == FR_OK)
                fr = dump3ds_write_hex_u32_line(&fp, section, "reserved_1AC", pack_le32_from_bytes(partition_ncch->reserved_1AC));
            if (fr == FR_OK)
                fr = dump3ds_write_dec_u64_line(&fp, section, "romfs_offset_media_units", (uint64_t)pack_le32_from_bytes(partition_ncch->romfs_offset_media_units));
            if (fr == FR_OK)
                fr = dump3ds_write_dec_u64_line(&fp, section, "romfs_total_size_media_units", (uint64_t)pack_le32_from_bytes(partition_ncch->romfs_total_size_media_units));
            if (fr == FR_OK)
                fr = dump3ds_write_dec_u64_line(&fp, section, "romfs_header_size_media_units", (uint64_t)pack_le32_from_bytes(partition_ncch->romfs_header_size_media_units));
            if (fr == FR_OK)
                fr = dump3ds_write_hex_u32_line(&fp, section, "reserved_1BC", pack_le32_from_bytes(partition_ncch->reserved_1BC));
            if (fr == FR_OK)
                fr = dump3ds_write_hex_bytes_chunked(&fp, section, "exefs_superblock_hash", partition_ncch->exefs_superblock_hash, (uint32_t)sizeof(partition_ncch->exefs_superblock_hash), 32u);
            if (fr == FR_OK)
                fr = dump3ds_write_hex_bytes_chunked(&fp, section, "romfs_superblock_hash", partition_ncch->romfs_superblock_hash, (uint32_t)sizeof(partition_ncch->romfs_superblock_hash), 32u);
            if (fr == FR_OK)
                fr = dump3ds_write_partition_exefs_probe(&fp, partition_index, offset_media_units, (const ncch_partition_header_t *)header_ptr, initial_data_words, id1, id2);
            if (fr == FR_OK)
                fr = dump3ds_write_partition_romfs_probe(&fp, partition_index, offset_media_units, (const ncch_partition_header_t *)header_ptr, initial_data_words, id1, id2);
        }
    }

    g_dump3ds_txt_route_diagnostic = 0u;
    g_dump3ds_txt_diag_fp = (FIL *)0;

    if (diag_opened) {
        FRESULT diag_fr = f_sync(&diag_fp);
        if (fr == FR_OK)
            fr = diag_fr;
        diag_fr = f_close(&diag_fp);
        if (fr == FR_OK)
            fr = diag_fr;
        diag_opened = 0u;
    }

    if (dump3ds_diagnostic_report_enabled()) {
        if (fr == FR_OK)
            fr = dump3ds_write_line_direct(&fp, "");
        if (fr == FR_OK)
            fr = dump3ds_write_header_banner(&fp, "[Diagnostics]");
        if (fr == FR_OK)
            fr = dump3ds_append_file_to_open_file(&fp, diag_path);

        (void)f_unlink(diag_path);
    }

    if (fr == FR_OK)
        fr = f_sync(&fp);
    {
        FRESULT close_fr = f_close(&fp);
        if (fr == FR_OK)
            fr = close_fr;
    }
    return fr;
}
