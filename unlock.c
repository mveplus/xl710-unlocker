#include "unlock.h"

#include <stdlib.h>
#include <string.h>

static int rd(const struct nvm_io *io, uint32_t w, uint16_t *v)
{
    return io->read_word(io->ctx, w, v);
}

int device_supported(uint16_t vendor, uint16_t device)
{
    /* X710 SFP+, XL710 QSFP+ (A and B). Only 0x1572 is tested on hardware. */
    static const uint16_t ids[] = { 0x1572, 0x1583, 0x1584 };

    if (vendor != 0x8086)
        return 0;
    for (size_t i = 0; i < sizeof(ids) / sizeof(ids[0]); i++)
        if (ids[i] == device)
            return 1;
    return 0;
}

static int bad_ptr(uint16_t v)
{
    /* 0 and 0xffff = unset; bit 15 = pointer in 4 KiB sectors, not words */
    return v == 0 || v == 0xffff || (v & 0x8000);
}

int phy_locate(const struct nvm_io *io, struct phy_layout *l,
               char *err, size_t errlen)
{
    uint16_t v;

    memset(l, 0, sizeof(*l));

    if (rd(io, EMP_PTR_WORD, &v)) {
        snprintf(err, errlen, "cannot read EMP pointer (word 0x%04x)",
                 EMP_PTR_WORD);
        return -1;
    }
    if (bad_ptr(v)) {
        snprintf(err, errlen, "EMP pointer 0x%04x is not a word offset", v);
        return -1;
    }
    l->emp = v;

    uint32_t ptr_word = (uint32_t)l->emp + PHY_PTR_REL;
    if (ptr_word >= SR_WORDS || rd(io, ptr_word, &v)) {
        snprintf(err, errlen, "cannot read PHY pointer (word 0x%04x)",
                 ptr_word);
        return -1;
    }
    if (bad_ptr(v)) {
        snprintf(err, errlen, "PHY pointer 0x%04x is not a word offset", v);
        return -1;
    }
    l->phy = ptr_word + v;

    uint32_t last = l->phy + MISC_REL + (PHY_STRUCT_SIZE + 1) * (NSTRUCTS - 1);
    if (last >= SR_WORDS) {
        snprintf(err, errlen, "PHY structs at 0x%04x run past Shadow RAM",
                 l->phy);
        return -1;
    }

    if (rd(io, l->phy, &v)) {
        snprintf(err, errlen, "cannot read PHY struct size (word 0x%04x)",
                 l->phy);
        return -1;
    }
    if (v != PHY_STRUCT_SIZE) {
        snprintf(err, errlen,
                 "PHY struct size 0x%04x, expected 0x%04x: unknown NVM layout",
                 v, PHY_STRUCT_SIZE);
        return -1;
    }
    l->size = v;

    for (int i = 0; i < NSTRUCTS; i++) {
        l->misc_word[i] = l->phy + MISC_REL + (uint32_t)(l->size + 1) * i;
        if (rd(io, l->misc_word[i], &l->misc_val[i])) {
            snprintf(err, errlen, "cannot read MISC word 0x%04x",
                     l->misc_word[i]);
            return -1;
        }
    }

    /* All four ports share one MISC value apart from the lock bit. If not,
     * the offsets are probably wrong: refuse rather than write blind. */
    for (int i = 1; i < NSTRUCTS; i++) {
        if ((l->misc_val[i] ^ l->misc_val[0]) & ~LOCK_BIT) {
            snprintf(err, errlen,
                     "MISC words differ beyond the lock bit (0x%04x vs 0x%04x):"
                     " unknown NVM layout", l->misc_val[0], l->misc_val[i]);
            return -1;
        }
    }
    return 0;
}

int count_locked(const struct phy_layout *l)
{
    int n = 0;
    for (int i = 0; i < NSTRUCTS; i++)
        if (l->misc_val[i] & LOCK_BIT)
            n++;
    return n;
}

/* Write new[i] where change[i]; read back; commit. Roll back on failure. */
static int write_set(const struct nvm_io *io, struct phy_layout *l,
                     const uint16_t *newv, const int *change, FILE *log)
{
    int written[NSTRUCTS] = { 0 };
    int n = 0;
    uint16_t back = 0;

    for (int i = 0; i < NSTRUCTS; i++) {
        if (!change[i])
            continue;
        if (io->write_word(io->ctx, l->misc_word[i], newv[i])) {
            fprintf(log, "Struct %d: write to word 0x%04x failed\n",
                    i, l->misc_word[i]);
            goto rollback;
        }
        written[i] = 1;
        if (rd(io, l->misc_word[i], &back) || back != newv[i]) {
            fprintf(log, "Struct %d: read-back 0x%04x, expected 0x%04x\n",
                    i, back, newv[i]);
            goto rollback;
        }
        fprintf(log, "Struct %d: word 0x%04x 0x%04x -> 0x%04x [verified]\n",
                i, l->misc_word[i], l->misc_val[i], newv[i]);
        n++;
    }
    if (n == 0)
        return 0;

    if (io->commit(io->ctx)) {
        fprintf(log, "Checksum update / flash commit failed\n");
        goto rollback;
    }
    fprintf(log, "Checksum updated and committed to flash\n");

    for (int i = 0; i < NSTRUCTS; i++) {
        if (rd(io, l->misc_word[i], &back) || back != newv[i]) {
            fprintf(log, "Struct %d: 0x%04x after commit, expected 0x%04x\n",
                    i, back, newv[i]);
            return -1;
        }
        l->misc_val[i] = back;
    }
    return n;

rollback:
    for (int i = 0; i < NSTRUCTS; i++) {
        if (!written[i])
            continue;
        int bad = io->write_word(io->ctx, l->misc_word[i], l->misc_val[i]) ||
                  rd(io, l->misc_word[i], &back) || back != l->misc_val[i];
        fprintf(log, "Struct %d: rollback to 0x%04x %s\n",
                i, l->misc_val[i], bad ? "FAILED" : "ok");
    }
    fprintf(log, "Nothing committed. Reboot before retrying.\n");
    return -1;
}

int unlock_apply(const struct nvm_io *io, struct phy_layout *l,
                 int dry_run, FILE *log)
{
    uint16_t newv[NSTRUCTS];
    int change[NSTRUCTS] = { 0 };
    int n = 0;

    for (int i = 0; i < NSTRUCTS; i++) {
        newv[i] = l->misc_val[i] & (uint16_t)~LOCK_BIT;
        if (newv[i] == l->misc_val[i]) {
            fprintf(log, "Struct %d: 0x%04x already unlocked\n",
                    i, l->misc_val[i]);
            continue;
        }
        change[i] = 1;
        n++;
        if (dry_run)
            fprintf(log, "Struct %d: would write 0x%04x -> 0x%04x\n",
                    i, l->misc_val[i], newv[i]);
    }
    if (dry_run || n == 0)
        return n;
    return write_set(io, l, newv, change, log);
}

int write_backup(FILE *f, const char *ifname, const struct phy_layout *l)
{
    if (fprintf(f, "# xl710_unlock backup of %s MISC words\n"
                   "# word value\n", ifname) < 0)
        return -1;
    for (int i = 0; i < NSTRUCTS; i++)
        if (fprintf(f, "0x%04x 0x%04x\n", l->misc_word[i], l->misc_val[i]) < 0)
            return -1;
    return fflush(f) == 0 ? 0 : -1;
}

int parse_backup(FILE *f, uint32_t *words, uint16_t *vals, int max)
{
    char line[256];
    int n = 0;

    while (fgets(line, sizeof(line), f)) {
        char *p = line, *end;
        while (*p == ' ' || *p == '\t')
            p++;
        if (*p == '#' || *p == '\n' || *p == '\0')
            continue;
        unsigned long w = strtoul(p, &end, 0);
        if (end == p)
            return -1;
        p = end;
        unsigned long v = strtoul(p, &end, 0);
        if (end == p || w >= SR_WORDS || v > 0xffff || n >= max)
            return -1;
        while (*end == ' ' || *end == '\t' || *end == '\r' || *end == '\n')
            end++;
        if (*end != '\0')
            return -1;
        words[n] = (uint32_t)w;
        vals[n] = (uint16_t)v;
        n++;
    }
    return n;
}

int restore_apply(const struct nvm_io *io, struct phy_layout *l,
                  const uint32_t *words, const uint16_t *vals, int n,
                  FILE *log)
{
    uint16_t newv[NSTRUCTS];
    int change[NSTRUCTS] = { 0 };
    int seen[NSTRUCTS] = { 0 };
    int k = 0;

    for (int i = 0; i < NSTRUCTS; i++)
        newv[i] = l->misc_val[i];

    for (int j = 0; j < n; j++) {
        int i;
        for (i = 0; i < NSTRUCTS; i++)
            if (l->misc_word[i] == words[j])
                break;
        if (i == NSTRUCTS) {
            fprintf(log, "Backup word 0x%04x is not a MISC word of this card\n",
                    words[j]);
            return -1;
        }
        if (seen[i]++) {
            fprintf(log, "Backup lists word 0x%04x twice\n", words[j]);
            return -1;
        }
        if ((vals[j] ^ l->misc_val[i]) & ~LOCK_BIT) {
            fprintf(log, "Backup value 0x%04x for word 0x%04x differs from "
                         "0x%04x beyond the lock bit\n",
                    vals[j], words[j], l->misc_val[i]);
            return -1;
        }
        if (vals[j] != l->misc_val[i]) {
            newv[i] = vals[j];
            change[i] = 1;
            k++;
        }
    }
    if (k == 0) {
        fprintf(log, "Card already matches the backup\n");
        return 0;
    }
    return write_set(io, l, newv, change, log);
}
