/*
 * NVM logic for clearing the "qualified module only" bit on Intel
 * 700-series (i40e) NICs. No I/O here: the caller passes an nvm_io, so
 * the same code runs against the real card (ethtool) and against a fake
 * NVM in tests/.
 */
#ifndef UNLOCK_H
#define UNLOCK_H

#include <stdint.h>
#include <stdio.h>

#define SR_WORDS        0x8000u /* Shadow RAM: 64 KiB = 32 Ki words */
#define EMP_PTR_WORD    0x48u   /* word holding the EMP settings pointer */
#define PHY_PTR_REL     0x19u   /* PHY caps pointer, relative to EMP */
#define PHY_STRUCT_SIZE 0x000du /* only layout seen on real cards */
#define MISC_REL        0x8u    /* MISC word inside each PHY struct */
#define NSTRUCTS        4
#define LOCK_BIT        0x0800u /* set = only Intel-qualified modules */

struct nvm_io {
    void *ctx;
    int (*read_word)(void *ctx, uint32_t word, uint16_t *val);
    int (*write_word)(void *ctx, uint32_t word, uint16_t val);
    int (*commit)(void *ctx); /* update checksum, write Shadow RAM to flash */
};

struct phy_layout {
    uint16_t emp;
    uint32_t phy;
    uint16_t size;
    uint32_t misc_word[NSTRUCTS];
    uint16_t misc_val[NSTRUCTS];
};

/* 1 if vendor:device is a 700-series part this tool knows, else 0. */
int device_supported(uint16_t vendor, uint16_t device);

/* Read and sanity-check the layout. 0 on success, -1 with err filled. */
int phy_locate(const struct nvm_io *io, struct phy_layout *l,
               char *err, size_t errlen);

/* Number of MISC words with the lock bit set. */
int count_locked(const struct phy_layout *l);

/*
 * Clear the lock bit in every locked MISC word, keeping all other bits.
 * Each write is read back; on any failure the words already written are
 * put back and nothing is committed. With dry_run nothing is written.
 * Returns the number of words changed (or that would change), -1 on error.
 */
int unlock_apply(const struct nvm_io *io, struct phy_layout *l,
                 int dry_run, FILE *log);

/* Backup file: "# comment" lines, then "0xWORD 0xVALUE" per MISC word. */
int write_backup(FILE *f, const char *ifname, const struct phy_layout *l);
int parse_backup(FILE *f, uint32_t *words, uint16_t *vals, int max);

/*
 * Put backed-up MISC values back. Only words of the current layout are
 * accepted, and only values that differ from the current one in the lock
 * bit, so a wrong or edited file cannot write anywhere else.
 * Returns the number of words changed, -1 on error.
 */
int restore_apply(const struct nvm_io *io, struct phy_layout *l,
                  const uint32_t *words, const uint16_t *vals, int n,
                  FILE *log);

#endif
