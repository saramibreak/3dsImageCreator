// SPDX-License-Identifier: Apache-2.0
/* NCCH AES-CTR helper implementation.
 * Public basis: 3dbrew/GBATEK describe 3DS AES keyslots, AES_IV as CTR, and
 * NCCH section encryption using keyY from the NCCH signature area. The hardware
 * register ordering used by dump3ds_aes_write_ctr_registers() and keyslot
 * selection is validated on retail hardware by checking decrypted ExeFS/RomFS
 * headers. Where public documentation is not exact enough, comments call this
 * out as hardware-observed behavior rather than copying another implementation.
 */
#include "dump3ds_aes_ctr.h"
#include "dump3ds_formats.h"
#include <string.h>

/* AES register base addresses follow public ARM9 AES register maps. */
#define REG_AESCNT          (*(volatile uint32_t *)0x10009000u)
#define REG_AESBLKCNT       (*(volatile uint32_t *)0x10009004u)
#define REG_AESWRFIFO       (*(volatile uint32_t *)0x10009008u)
#define REG_AESRDFIFO       (*(volatile uint32_t *)0x1000900Cu)
#define REG_AESKEYSEL       (*(volatile uint8_t  *)0x10009010u)
#define REG_AESKEYCNT       (*(volatile uint8_t  *)0x10009011u)
#define REG_AESCTR          ( (volatile uint32_t *)0x10009020u)
#define REG_AESKEYYFIFO     (*(volatile uint32_t *)0x10009108u)

/* Select the key FIFO target before writing KeyY. Public AES keyslot notes
 * describe keyslot FIFOs; the select-and-latch sequence is hardware-verified.
 */
static void dump3ds_aes_select_key_fifo(uint32_t value)
{
    REG_AESKEYCNT = (uint8_t)((REG_AESKEYCNT & 0xC0u) | (value & 0x3Fu) | 0x80u);
}

static void dump3ds_store_le32_bytes(BYTE *dst, uint32_t value)
{
    if (!dst)
        return;
    dst[0] = (BYTE)(value & 0xFFu);
    dst[1] = (BYTE)((value >> 8) & 0xFFu);
    dst[2] = (BYTE)((value >> 16) & 0xFFu);
    dst[3] = (BYTE)((value >> 24) & 0xFFu);
}

static uint32_t dump3ds_load_le32_bytes(const BYTE *src)
{
    if (!src)
        return 0u;
    return ((uint32_t)src[0]) |
           ((uint32_t)src[1] << 8) |
           ((uint32_t)src[2] << 16) |
           ((uint32_t)src[3] << 24);
}

/* AES_IV acts as the CTR register in CTR mode. Public docs describe the
 * 16-byte counter; the 32-bit MMIO word order below is validated by ExeFS and
 * RomFS decrypt probes producing expected public-format magic/entries.
 */
static void dump3ds_aes_write_ctr_registers(const BYTE ctr[0x10])
{
    if (!ctr)
        return;
    REG_AESCTR[0] = dump3ds_load_le32_bytes(ctr + 12u);
    REG_AESCTR[1] = dump3ds_load_le32_bytes(ctr + 8u);
    REG_AESCTR[2] = dump3ds_load_le32_bytes(ctr + 4u);
    REG_AESCTR[3] = dump3ds_load_le32_bytes(ctr + 0u);
}

static void dump3ds_inc_ctr_be_bytes(BYTE ctr[0x10], uint32_t add_blocks)
{
    int i;
    uint32_t carry = add_blocks;

    if (!ctr)
        return;

    for (i = 15; i >= 0 && carry != 0u; --i) {
        uint32_t sum = (uint32_t)ctr[i] + (carry & 0xFFu);
        ctr[i] = (BYTE)(sum & 0xFFu);
        carry = (carry >> 8) + (sum >> 8);
    }
}

static void dump3ds_inc_ctr_le_bytes(BYTE ctr[0x10], uint32_t add_blocks)
{
    uint32_t i;
    uint32_t carry = add_blocks;

    if (!ctr)
        return;

    for (i = 0u; i < 0x10u && carry != 0u; ++i) {
        uint32_t sum = (uint32_t)ctr[i] + (carry & 0xFFu);
        ctr[i] = (BYTE)(sum & 0xFFu);
        carry = (carry >> 8) + (sum >> 8);
    }
}

static int dump3ds_aes_wait_idle_guard(uint32_t guard)
{
    while ((REG_AESCNT & 0x80000000u) != 0u) {
        if (guard-- == 0u)
            return -1;
        __asm__ volatile("" ::: "memory");
    }
    return 0;
}

/* Load an NCCH KeyY candidate into a hardware keyslot. NCCH content keyslot
 * selection comes from public NCCH crypto-flag descriptions; this routine only
 * performs the register load and selection.
 */
int dump3ds_aes_prepare_keyslot_y(uint32_t keyslot,
                                      const BYTE keyy[0x10],
                                      bool input_big_endian,
                                      bool input_normal_order)
{
    uint32_t cfg = 0u;

    if (!keyy)
        return -10;

    if (input_big_endian)
        cfg |= (1u << 23);
    if (input_normal_order)
        cfg |= (1u << 25);

    if (dump3ds_aes_wait_idle_guard(0x100000u) != 0)
        return -11;

    REG_AESCNT = cfg;
    dump3ds_aes_select_key_fifo(keyslot);
    REG_AESKEYYFIFO = pack_le32_from_bytes(keyy + 0u);
    REG_AESKEYYFIFO = pack_le32_from_bytes(keyy + 1u * 4u);
    REG_AESKEYYFIFO = pack_le32_from_bytes(keyy + 2u * 4u);
    REG_AESKEYYFIFO = pack_le32_from_bytes(keyy + 3u * 4u);
    REG_AESKEYSEL = (uint8_t)keyslot;
    REG_AESCNT |= 0x04000000u;

    if (dump3ds_aes_wait_idle_guard(0x100000u) != 0) {
        REG_AESCNT = 0u;
        return -12;
    }

    REG_AESCNT = 0u;
    return 0;
}

/* Encrypt/decrypt one AES-CTR block. AES-CTR is symmetric, so the same path
 * is used for NCCH ExeFS/RomFS probes. The FIFO level checks are guard rails
 * around the hardware status bits.
 */
static int dump3ds_aes_crypt_ctr_block(uint32_t keyslot,
                                                  const BYTE ctr[0x10],
                                                  const BYTE src[0x10],
                                                  BYTE dst[0x10],
                                                  bool io_big_endian,
                                                  bool io_normal_order)
{
    uint32_t cfg = 0u;
    uint32_t guard;
    uint32_t w0;
    uint32_t w1;
    uint32_t w2;
    uint32_t w3;

    if (!ctr || !src || !dst)
        return -20;

    if (io_big_endian)
        cfg |= (1u << 23) | (1u << 22);
    if (io_normal_order)
        cfg |= (1u << 25) | (1u << 24);

    if (dump3ds_aes_wait_idle_guard(0x100000u) != 0)
        return -21;

    REG_AESCNT = cfg | (1u << 10) | (1u << 11);
    dump3ds_aes_write_ctr_registers(ctr);
    REG_AESBLKCNT = 0x00010000u;
    REG_AESKEYSEL = (uint8_t)keyslot;
    REG_AESCNT |= 0x04000000u;
    REG_AESCNT = (REG_AESCNT & 0x07FFFFFFu) | (2u << 27) | 0x80000000u;

    REG_AESWRFIFO = pack_le32_from_bytes(src + 0u);
    REG_AESWRFIFO = pack_le32_from_bytes(src + 4u);
    REG_AESWRFIFO = pack_le32_from_bytes(src + 8u);
    REG_AESWRFIFO = pack_le32_from_bytes(src + 12u);

    guard = 0x100000u;
    while ((((REG_AESCNT >> 5) & 0x1Fu) < 4u) && (guard-- != 0u)) {
        __asm__ volatile("" ::: "memory");
    }
    if (((REG_AESCNT >> 5) & 0x1Fu) < 4u) {
        REG_AESCNT = 0u;
        return -22;
    }

    w0 = REG_AESRDFIFO;
    w1 = REG_AESRDFIFO;
    w2 = REG_AESRDFIFO;
    w3 = REG_AESRDFIFO;
    dump3ds_store_le32_bytes(dst + 0u, w0);
    dump3ds_store_le32_bytes(dst + 4u, w1);
    dump3ds_store_le32_bytes(dst + 8u, w2);
    dump3ds_store_le32_bytes(dst + 12u, w3);

    if (dump3ds_aes_wait_idle_guard(0x100000u) != 0) {
        REG_AESCNT = 0u;
        return -23;
    }

    REG_AESCNT = 0u;
    return 0;
}

/* Decrypt a byte range from an NCCH section. stream_offset_bytes is relative
 * to the section stream so partial reads can start at non-zero offsets inside
 * RomFS Level3 or ExeFS data.
 */
int dump3ds_aes_crypt_ctr_range(uint32_t keyslot,
                                           const BYTE keyy[0x10],
                                           const BYTE initial_ctr[0x10],
                                           uint64_t stream_offset_bytes,
                                           const BYTE *src,
                                           BYTE *dst,
                                           uint32_t size,
                                           bool io_big_endian,
                                           bool io_normal_order,
                                           bool ctr_little_endian)
{
    BYTE ctr[0x10];
    BYTE in_block[0x10];
    BYTE out_block[0x10];
    uint64_t block_index;
    uint32_t block_skip;
    uint32_t done = 0u;
    int rc;

    if (!keyy || !initial_ctr || !src || !dst)
        return -30;

    memcpy(ctr, initial_ctr, sizeof(ctr));
    block_index = stream_offset_bytes >> 4;
    block_skip = (uint32_t)(stream_offset_bytes & 0x0Fu);
    while (block_index >= 0x100u) {
        if (ctr_little_endian)
            dump3ds_inc_ctr_le_bytes(ctr, 0xFFu);
        else
            dump3ds_inc_ctr_be_bytes(ctr, 0xFFu);
        block_index -= 0xFFu;
    }
    if (ctr_little_endian)
        dump3ds_inc_ctr_le_bytes(ctr, (uint32_t)block_index);
    else
        dump3ds_inc_ctr_be_bytes(ctr, (uint32_t)block_index);

    rc = dump3ds_aes_prepare_keyslot_y(keyslot, keyy, io_big_endian, io_normal_order);
    if (rc != 0)
        return rc;

    while (done < size) {
        uint32_t take = 16u - block_skip;
        if (take > size - done)
            take = size - done;
        memset(in_block, 0, sizeof(in_block));
        memcpy(in_block + block_skip, src + done, take);
        rc = dump3ds_aes_crypt_ctr_block(keyslot, ctr, in_block, out_block, io_big_endian, io_normal_order);
        if (rc != 0)
            return rc;
        memcpy(dst + done, out_block + block_skip, take);
        done += take;
        block_skip = 0u;
        if (ctr_little_endian)
            dump3ds_inc_ctr_le_bytes(ctr, 1u);
        else
            dump3ds_inc_ctr_be_bytes(ctr, 1u);
    }

    return 0;
}
