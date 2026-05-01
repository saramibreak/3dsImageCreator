// SPDX-License-Identifier: Apache-2.0
/* 3DS gamecard secure-seed setup.
 * Public basis: 3dbrew Gamecards/NCSD and GBATEK Cartridge Registers describe
 * command 82h Initial Data, keyslot 0x3B AES-CCM seed decryption for retail
 * cards, the development-card zero-key path, and CTRCARD_SECSEED/SECCNT.
 * AES control bit ordering in this file is the minimum hardware-observed
 * sequence that produced the documented secure-read state on retail hardware.
 */
#include "dump3ds_secure_init.h"

/* AES and CTRCARD register addresses follow public 3DS register maps. */
#define REG_AESCNT           (*(volatile uint32_t *)0x10009000u)
#define REG_AESBLKCNT        (*(volatile uint32_t *)0x10009004u)
#define REG_AESWRFIFO        (*(volatile uint32_t *)0x10009008u)
#define REG_AESRDFIFO        (*(volatile uint32_t *)0x1000900Cu)
#define REG_AESKEYSEL        (*(volatile uint8_t  *)0x10009010u)
#define REG_AESKEYCNT        (*(volatile uint8_t  *)0x10009011u)
#define REG_AESCTR           ( (volatile uint32_t *)0x10009020u)
#define REG_AESMAC           ( (volatile uint32_t *)0x10009030u)
#define REG_AESKEYFIFO       (*(volatile uint32_t *)0x10009100u)
#define REG_AESKEYYFIFO      (*(volatile uint32_t *)0x10009108u)
#define REG_CTRCARD0_SECCNT  (*(volatile uint32_t *)0x10004008u)
#define REG_CTRCARD0_LOCK    (*(volatile uint32_t *)0x1000400Cu)
#define REG_CTRCARD0_SECSEED (*(volatile uint32_t *)0x10004010u)
#define REG_IO_POWER_AES     (*(volatile uint8_t  *)0x10000008u)

static void dump3ds_secure_delay(volatile uint32_t count)
{
    while (count-- != 0u)
        __asm__ volatile("" ::: "memory");
}

uint32_t dump3ds_secure_bswap32(uint32_t value)
{
    return ((value & 0x000000FFu) << 24) |
           ((value & 0x0000FF00u) << 8) |
           ((value & 0x00FF0000u) >> 8) |
           ((value & 0xFF000000u) >> 24);
}

static void dump3ds_secure_select_fifo_target(uint32_t slot)
{
    REG_AESKEYCNT = (uint8_t)((REG_AESKEYCNT & 0xC0u) | (slot & 0x3Fu) | 0x80u);
}

/* Build the 16-byte card seed from the NCSD Initial Data returned by command
 * 82h. Public docs describe: InitialData[0x00..0x0F] as KeyY seed data,
 * [0x10..0x1F] as AES-CCM ciphertext, [0x20..0x2F] as MAC, and
 * [0x30..0x3B] as nonce. Retail cards use keyslot 0x3B; the development path
 * uses the documented zero normal-key case selected by the low A0/ID bits.
 */
static uint32_t dump3ds_secure_make_card_seed(uint32_t out_words[4],
                                              const uint32_t initial_words[16],
                                              uint32_t card_id2)
{
    uint32_t work[16];
    uint32_t i;
    uint32_t control;
    uint32_t start_control;
    uint32_t use_dev_key_path;

    if (!out_words || !initial_words)
        return 0u;

    for (i = 0u; i < 16u; ++i)
        work[i] = initial_words[i];

    /* Enable the AES block and configure CCM for the documented 16-byte seed
     * decrypt. The exact control-bit packing is verified on retail hardware.
     */
    REG_AESCNT = 0x0010C00u;
    REG_IO_POWER_AES |= 0x0Cu;
    REG_AESCNT |= 0x02800000u;

    use_dev_key_path = ((card_id2 & 3u) == 3u) ? 1u : 0u;

    if (use_dev_key_path) {
        dump3ds_secure_select_fifo_target(0x11u);
        REG_AESKEYFIFO = 0u;
        REG_AESKEYFIFO = 0u;
        REG_AESKEYFIFO = 0u;
        REG_AESKEYFIFO = 0u;
        REG_AESKEYSEL = 0x11u;
    } else {
        dump3ds_secure_select_fifo_target(0x3Bu);
        REG_AESKEYYFIFO = work[0];
        REG_AESKEYYFIFO = work[1];
        REG_AESKEYYFIFO = work[2];
        REG_AESKEYYFIFO = work[3];
        REG_AESKEYSEL = 0x3Bu;
    }

    REG_AESCNT = 0x04000000u;
    REG_AESCNT &= 0xFFF7FFFFu;
    REG_AESCNT |= 0x02970000u;

    REG_AESMAC[0] = work[11];
    REG_AESMAC[1] = work[10];
    REG_AESMAC[2] = work[9];
    REG_AESMAC[3] = work[8];

    REG_AESCNT |= 0x02800000u;

    REG_AESCTR[0] = work[14];
    REG_AESCTR[1] = work[13];
    REG_AESCTR[2] = work[12];

    REG_AESBLKCNT = 0x00010000u;

    control = REG_AESCNT;
    start_control = ((control | 0x80000000u) & 0xC7FFFFFFu);
    start_control &= 0xBFFFFFFFu;
    REG_AESCNT = ((((start_control | 0x00003000u) & 0xFD7F3FFFu) | (5u << 23)) & 0xFEBFFFFFu) | (5u << 22);

    REG_AESWRFIFO = work[4];
    REG_AESWRFIFO = work[5];
    REG_AESWRFIFO = work[6];
    REG_AESWRFIFO = work[7];

    while (((REG_AESCNT >> 5) & 0x1Fu) <= 3u)
        __asm__ volatile("" ::: "memory");

    out_words[0] = REG_AESRDFIFO;
    out_words[1] = REG_AESRDFIFO;
    out_words[2] = REG_AESRDFIFO;
    out_words[3] = REG_AESRDFIFO;

    return (REG_AESCNT >> 21) & 1u;
}

/* Select the card-side command-crypto key class. GBATEK documents the
 * CTRCARD secure-control register bits; the wait loop observes the ready bit.
 */
static int dump3ds_secure_select_card_key(uint32_t card_id2)
{
    uint32_t guard = 0x00200000u;

    REG_CTRCARD0_SECCNT |= ((card_id2 & 3u) << 8) | 4u;

    while (guard-- != 0u) {
        if ((REG_CTRCARD0_SECCNT & 0x4000u) != 0u)
            return 0;
    }
    return -41;
}

/* Write the decrypted seed to CTRCARD_SECSEED and optionally enable encrypted
 * command traffic. Word byte-swapping is hardware-observed for this register
 * path and is validated by subsequent command 83h/C5h read success.
 */
int dump3ds_secure_load_seed(const uint32_t seed_words[4], bool enable_command_crypto)
{
    uint32_t guard = 0x00200000u;

    if (!seed_words)
        return -40;

    REG_CTRCARD0_SECSEED = dump3ds_secure_bswap32(seed_words[3]);
    REG_CTRCARD0_SECSEED = dump3ds_secure_bswap32(seed_words[2]);
    REG_CTRCARD0_SECSEED = dump3ds_secure_bswap32(seed_words[1]);
    REG_CTRCARD0_SECSEED = dump3ds_secure_bswap32(seed_words[0]);
    REG_CTRCARD0_SECCNT |= 0x8000u;

    while (guard-- != 0u) {
        if ((REG_CTRCARD0_SECCNT & 0x4000u) != 0u)
            break;
    }
    if ((REG_CTRCARD0_SECCNT & 0x4000u) == 0u)
        return -42;

    if (enable_command_crypto)
        REG_CTRCARD0_LOCK = 0x00000001u;

    return 0;
}

/* Public command 82h returns the 0x200-byte Initial Data block; the first
 * 0x40 bytes are enough to derive the seed loaded by dump3ds_secure_load_seed.
 */
int dump3ds_secure_prepare_seed_from_initial(const uint32_t initial_words[16],
                                             uint32_t card_id2,
                                             uint32_t out_seed_words[4],
                                             uint32_t *out_mac_valid)
{
    uint32_t mac_valid;
    int rc;

    if (!initial_words || !out_seed_words)
        return -40;

    mac_valid = dump3ds_secure_make_card_seed(out_seed_words, initial_words, card_id2);

    if (out_mac_valid)
        *out_mac_valid = mac_valid;

    dump3ds_secure_delay(0x000F0000u);

    rc = dump3ds_secure_select_card_key(card_id2);
    if (rc != 0)
        return rc;

    rc = dump3ds_secure_load_seed(out_seed_words, true);
    if (rc != 0)
        return rc;

    return 0;
}
