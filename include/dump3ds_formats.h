// SPDX-License-Identifier: Apache-2.0
/* 3DS container and file-system structure definitions.
 * Public basis: the NCSD/NCCH/ExeFS/RomFS layouts follow the public 3dbrew
 * and GBATEK descriptions. Fields are stored as raw little-endian byte arrays
 * so the on-disk offsets remain visible and the report code can print exact
 * member offsets. Values derived from media units or probe results are kept out
 * of these packed structs.
 */
#ifndef DUMP3DS_FORMATS_H
#define DUMP3DS_FORMATS_H

#include "ff.h"
#include <stdbool.h>
#include <stdint.h>

typedef struct __attribute__((packed))
{
    BYTE offset_media_units[4];
    BYTE size_media_units[4];
} ncsd_partition_record_t;

/* NCSD CCI header, file offset 0x000..0x1FF. */
typedef struct __attribute__((packed))
{
    BYTE signature[0x100];
    BYTE magic[4];
    BYTE image_size_media_units[4];
    BYTE media_id[8];
    BYTE partition_fs_type[8];
    BYTE partition_crypt_type[8];
    ncsd_partition_record_t partition_table[8];
    BYTE exheader_sha256[0x20];
    BYTE additional_header_size[4];
    BYTE sector_zero_offset[4];
    BYTE backup_write_wait_time;
    BYTE save_crypto_method;
    BYTE partition_flag_18a;
    BYTE media_card_device_sdk3;
    BYTE media_platform_index;
    BYTE media_type_index;
    BYTE media_unit_size_shift;
    BYTE media_card_device_sdk2;
    BYTE partition_id_table[8][8];
    BYTE reserved_1d0[0x20];
    BYTE reserved_1f0[0x0E];
    BYTE card_device_flag_1fe;
    BYTE card_device_flag_1ff;
} ncsd_cart_header_t;

/* Card Info Header, file offset 0x200..0x3FF in a CCI image. */
typedef struct __attribute__((packed))
{
    BYTE writable_address_media_units[4];
    BYTE card_info_bitmask[4];
    BYTE reserved_208[0xF8];
    BYTE filled_size[4];
    BYTE reserved_304[0x0C];
    BYTE title_version[2];
    BYTE card_revision[2];
    BYTE reserved_314[0x0C];
    BYTE cver_title_id[8];
    BYTE cver_title_version[2];
    BYTE reserved_32A[0xD6];
} card_info_header_t;

/* NCSD Initial Data, file offset 0x1000..0x11FF on 3DS gamecards. */
typedef struct __attribute__((packed))
{
    BYTE seed[0x10];
    BYTE title_key_encrypted[0x10];
    BYTE aes_ccm_mac[0x10];
    BYTE aes_ccm_nonce[0x0C];
    BYTE reserved_03C[0xC4];
    BYTE ncch_header_copy[0x100];
} ctr_initial_data_t;

/* NCCH header bytes after the RSA signature. The first NCCH copy appears at
 * NCSD+0x1100, and full partition headers have a 0x100 signature before this.
 */
typedef struct __attribute__((packed))
{
    BYTE magic[4];
    BYTE content_size_media_units[4];
    BYTE partition_id[8];
    BYTE maker_code[2];
    BYTE version[2];
    BYTE seeddb_checksum[4];
    BYTE program_id[8];
    BYTE reserved_120[0x10];
    BYTE logo_region_hash[0x20];
    BYTE product_code[0x10];
    BYTE extended_header_hash[0x20];
    BYTE extended_header_size_minus_400[4];
    BYTE reserved_184[4];
    BYTE reserved_188_18A[3];
    BYTE crypto_2nd_keyslot;
    BYTE content_platform;
    BYTE content_type;
    BYTE content_unit_size_shift;
    BYTE flags_18F;
    BYTE plain_region_offset_media_units[4];
    BYTE plain_region_size_media_units[4];
    BYTE logo_region_offset_media_units[4];
    BYTE logo_region_size_media_units[4];
    BYTE exefs_offset_media_units[4];
    BYTE exefs_total_size_media_units[4];
    BYTE exefs_header_size_media_units[4];
    BYTE reserved_1AC[4];
    BYTE romfs_offset_media_units[4];
    BYTE romfs_total_size_media_units[4];
    BYTE romfs_header_size_media_units[4];
    BYTE reserved_1BC[4];
    BYTE exefs_superblock_hash[0x20];
    BYTE romfs_superblock_hash[0x20];
} ncch_header_copy_t;

typedef struct __attribute__((packed))
{
    BYTE signature[0x100];
    ncch_header_copy_t header;
} ncch_partition_header_t;

/* RomFS IVFC header at the start of the encrypted RomFS section after NCCH
 * AES-CTR decryption.
 */
typedef struct __attribute__((packed))
{
    BYTE magic[4];
    BYTE magic_number[4];
    BYTE master_hash_size[4];
    BYTE level1_logical_offset[8];
    BYTE level1_hashdata_size[8];
    BYTE level1_block_size_log2[4];
    BYTE reserved_20[4];
    BYTE level2_logical_offset[8];
    BYTE level2_hashdata_size[8];
    BYTE level2_block_size_log2[4];
    BYTE reserved_38[4];
    BYTE level3_logical_offset[8];
    BYTE level3_hashdata_size[8];
    BYTE level3_block_size_log2[4];
    BYTE reserved_50[4];
    BYTE reserved_54[4];
    BYTE optional_info_size[4];
} romfs_ivfc_header_t;

/* RomFS Level3 header. The following tables contain directory hashes,
 * directory metadata, file hashes, file metadata, then file data.
 */
typedef struct __attribute__((packed))
{
    BYTE header_length[4];
    BYTE dir_hash_table_offset[4];
    BYTE dir_hash_table_length[4];
    BYTE dir_meta_table_offset[4];
    BYTE dir_meta_table_length[4];
    BYTE file_hash_table_offset[4];
    BYTE file_hash_table_length[4];
    BYTE file_meta_table_offset[4];
    BYTE file_meta_table_length[4];
    BYTE file_data_offset[4];
} romfs_level3_header_t;

typedef struct __attribute__((packed))
{
    BYTE parent_dir_offset[4];
    BYTE sibling_dir_offset[4];
    BYTE child_dir_offset[4];
    BYTE first_file_offset[4];
    BYTE hash_sibling_offset[4];
    BYTE name_length[4];
} romfs_dir_meta_fixed_t;

typedef struct __attribute__((packed))
{
    BYTE parent_dir_offset[4];
    BYTE sibling_file_offset[4];
    BYTE data_offset[8];
    BYTE data_length[8];
    BYTE hash_sibling_offset[4];
    BYTE name_length[4];
} romfs_file_meta_fixed_t;

/* ExeFS header entry: 8-byte name, section-relative offset and size. */
typedef struct __attribute__((packed))
{
    BYTE name[8];
    BYTE offset[4];
    BYTE size[4];
} exefs_file_header_t;

typedef struct __attribute__((packed))
{
    exefs_file_header_t file_headers[10];
    BYTE reserved[0x20];
    BYTE file_hashes[10][0x20];
} exefs_header_t;

uint32_t pack_le32_from_bytes(const BYTE *p);
uint16_t pack_le16_from_bytes(const BYTE *p);
uint64_t pack_le64_from_bytes(const BYTE *p);

uint32_t dump3ds_ncch_content_keyslot_guess(const ncch_header_copy_t *ncch, bool *out_known);
void dump3ds_build_ncch_ctr_guess(const ncch_header_copy_t *ncch,
                                  uint32_t region_offset_bytes,
                                  BYTE region_magic,
                                  BYTE out_ctr[0x10]);
uint32_t dump3ds_collect_ncch_keyslot_candidates(const ncch_header_copy_t *ncch,
                                                 uint32_t out_slots[8]);
const char *dump3ds_get_ncch_ctr_variant_name(uint32_t variant);
void dump3ds_build_ncch_ctr_variant(const ncch_header_copy_t *ncch,
                                    uint32_t region_offset_bytes,
                                    BYTE region_magic,
                                    uint32_t variant,
                                    BYTE out_ctr[0x10]);
uint64_t dump3ds_romfs_level3_physical_offset(const romfs_ivfc_header_t *ivfc);

#endif
