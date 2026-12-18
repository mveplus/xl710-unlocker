/*
 * Tests for unlock.c against a fake Shadow RAM. No hardware, no root.
 * Run: make test
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../unlock.h"

/* Layout of a real X710-DA2 (numbers from the README example). */
#define EMP   0x686e
#define PHYP  0x0150 /* EMP + 0x19 + 0x150 = 0x69d7 */
#define PHY   (EMP + PHY_PTR_REL + PHYP)
#define MISC(i) (PHY + MISC_REL + (PHY_STRUCT_SIZE + 1) * (i))

struct fake {
    uint16_t sr[SR_WORDS];
    uint16_t flash[SR_WORDS];
    int writes, commits;
    uint32_t fail_write_word;   /* write to this word fails (0 = never) */
    uint32_t corrupt_word;      /* next write here stores val ^ 1, once */
    int fail_commit;
    int fail_read_all;
};

static int f_read(void *ctx, uint32_t w, uint16_t *v)
{
    struct fake *f = ctx;
    if (f->fail_read_all || w >= SR_WORDS)
        return -1;
    *v = f->sr[w];
    return 0;
}

static int f_write(void *ctx, uint32_t w, uint16_t v)
{
    struct fake *f = ctx;
    if (w >= SR_WORDS || (f->fail_write_word && w == f->fail_write_word))
        return -1;
    f->writes++;
    if (f->corrupt_word && w == f->corrupt_word) {
        v ^= 1;
        f->corrupt_word = 0;
    }
    f->sr[w] = v;
    return 0;
}

static int f_commit(void *ctx)
{
    struct fake *f = ctx;
    if (f->fail_commit)
        return -1;
    f->commits++;
    memcpy(f->flash, f->sr, sizeof(f->sr));
    return 0;
}

static struct fake *card(uint16_t m0, uint16_t m1, uint16_t m2, uint16_t m3)
{
    struct fake *f = calloc(1, sizeof(*f));
    f->sr[EMP_PTR_WORD] = EMP;
    f->sr[EMP + PHY_PTR_REL] = PHYP;
    f->sr[PHY] = PHY_STRUCT_SIZE;
    for (int i = 0; i < NSTRUCTS; i++)
        f->sr[PHY + (PHY_STRUCT_SIZE + 1) * i] = PHY_STRUCT_SIZE;
    f->sr[MISC(0)] = m0;
    f->sr[MISC(1)] = m1;
    f->sr[MISC(2)] = m2;
    f->sr[MISC(3)] = m3;
    memcpy(f->flash, f->sr, sizeof(f->sr));
    return f;
}

static char membuf[4096];
static FILE *memfile(void)
{
    memset(membuf, 0, sizeof(membuf));
    return fmemopen(membuf, sizeof(membuf), "w+");
}

static int failures, checks;
static FILE *nul;

#define CHECK(cond) do { checks++; if (!(cond)) { failures++; \
    fprintf(stderr, "  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

#define IO(f) { (f), f_read, f_write, f_commit }

/* Every word outside the four MISC words must be untouched. */
static int only_misc_changed(const struct fake *f, const struct fake *orig)
{
    for (uint32_t w = 0; w < SR_WORDS; w++) {
        int misc = 0;
        for (int i = 0; i < NSTRUCTS; i++)
            misc |= (w == (uint32_t)MISC(i));
        if (!misc && f->sr[w] != orig->sr[w])
            return 0;
    }
    return 1;
}

static void test_locate(void)
{
    struct fake *f = card(0x6b0c, 0x6b0c, 0x6b0c, 0x6b0c);
    struct nvm_io io = IO(f);
    struct phy_layout l;
    char err[160] = "";

    CHECK(phy_locate(&io, &l, err, sizeof(err)) == 0);
    CHECK(l.emp == EMP && l.phy == PHY && l.size == PHY_STRUCT_SIZE);
    CHECK(l.misc_word[0] == MISC(0) && l.misc_word[3] == MISC(3));
    CHECK(count_locked(&l) == 4);
    CHECK(f->writes == 0);
    free(f);
}

static void test_unlock_clears_only_lock_bit(void)
{
    /* other bits set on purpose: must survive (old tool wrote 0x630c) */
    struct fake *f = card(0x6b1d, 0x6b1d, 0x6b1d, 0x6b1d);
    struct fake *orig = card(0x6b1d, 0x6b1d, 0x6b1d, 0x6b1d);
    struct nvm_io io = IO(f);
    struct phy_layout l;
    char err[160];

    CHECK(phy_locate(&io, &l, err, sizeof(err)) == 0);
    CHECK(unlock_apply(&io, &l, 0, nul) == 4);
    for (int i = 0; i < NSTRUCTS; i++) {
        CHECK(f->sr[MISC(i)] == 0x631d);
        CHECK(f->flash[MISC(i)] == 0x631d);
    }
    CHECK(f->commits == 1);
    CHECK(only_misc_changed(f, orig));
    free(f);
    free(orig);
}

static void test_already_unlocked_is_noop(void)
{
    struct fake *f = card(0x630c, 0x630c, 0x630c, 0x630c);
    struct nvm_io io = IO(f);
    struct phy_layout l;
    char err[160];

    CHECK(phy_locate(&io, &l, err, sizeof(err)) == 0);
    CHECK(unlock_apply(&io, &l, 0, nul) == 0);
    CHECK(f->writes == 0 && f->commits == 0);
    free(f);
}

static void test_mixed_is_per_struct(void)
{
    /* regression: the April 2025 tool applied struct 3's value to all */
    struct fake *f = card(0x6b0c, 0x630c, 0x6b0c, 0x630c);
    struct nvm_io io = IO(f);
    struct phy_layout l;
    char err[160];

    CHECK(phy_locate(&io, &l, err, sizeof(err)) == 0);
    CHECK(unlock_apply(&io, &l, 0, nul) == 2);
    CHECK(f->writes == 2 && f->commits == 1);
    for (int i = 0; i < NSTRUCTS; i++)
        CHECK(f->flash[MISC(i)] == 0x630c);
    free(f);
}

static void test_dry_run_writes_nothing(void)
{
    struct fake *f = card(0x6b0c, 0x6b0c, 0x6b0c, 0x6b0c);
    struct nvm_io io = IO(f);
    struct phy_layout l;
    char err[160];

    CHECK(phy_locate(&io, &l, err, sizeof(err)) == 0);
    CHECK(unlock_apply(&io, &l, 1, nul) == 4);
    CHECK(f->writes == 0 && f->commits == 0);
    CHECK(f->sr[MISC(0)] == 0x6b0c);
    free(f);
}

static void test_refuses_bad_layouts(void)
{
    struct phy_layout l;
    char err[160];
    struct fake *f;

    f = card(0x6b0c, 0x6b0c, 0x6b0c, 0x6b0c);
    f->sr[EMP_PTR_WORD] = 0xffff;                       /* blank NVM */
    { struct nvm_io io = IO(f); CHECK(phy_locate(&io, &l, err, sizeof(err)) < 0); }
    free(f);

    f = card(0x6b0c, 0x6b0c, 0x6b0c, 0x6b0c);
    f->sr[EMP_PTR_WORD] = 0x8003;                       /* sector pointer */
    { struct nvm_io io = IO(f); CHECK(phy_locate(&io, &l, err, sizeof(err)) < 0); }
    free(f);

    f = card(0x6b0c, 0x6b0c, 0x6b0c, 0x6b0c);
    f->sr[EMP + PHY_PTR_REL] = 0;                       /* no PHY pointer */
    { struct nvm_io io = IO(f); CHECK(phy_locate(&io, &l, err, sizeof(err)) < 0); }
    free(f);

    f = card(0x6b0c, 0x6b0c, 0x6b0c, 0x6b0c);
    f->sr[EMP + PHY_PTR_REL] = 0x7fff;                  /* past Shadow RAM */
    { struct nvm_io io = IO(f); CHECK(phy_locate(&io, &l, err, sizeof(err)) < 0); }
    free(f);

    f = card(0x6b0c, 0x6b0c, 0x6b0c, 0x6b0c);
    f->sr[PHY] = 0x000e;                                /* unknown size */
    { struct nvm_io io = IO(f); CHECK(phy_locate(&io, &l, err, sizeof(err)) < 0);
      CHECK(strstr(err, "size") != NULL); }
    free(f);

    f = card(0x6b0c, 0x6b0c, 0x1234, 0x6b0c);           /* wrong offsets */
    { struct nvm_io io = IO(f); CHECK(phy_locate(&io, &l, err, sizeof(err)) < 0); }
    CHECK(f->writes == 0);
    free(f);

    f = card(0x6b0c, 0x6b0c, 0x6b0c, 0x6b0c);
    f->fail_read_all = 1;                               /* ioctl refused */
    { struct nvm_io io = IO(f); CHECK(phy_locate(&io, &l, err, sizeof(err)) < 0); }
    free(f);
}

static void test_write_failure_rolls_back(void)
{
    struct fake *f = card(0x6b0c, 0x6b0c, 0x6b0c, 0x6b0c);
    struct nvm_io io = IO(f);
    struct phy_layout l;
    char err[160];

    CHECK(phy_locate(&io, &l, err, sizeof(err)) == 0);
    f->fail_write_word = MISC(2);
    CHECK(unlock_apply(&io, &l, 0, nul) < 0);
    CHECK(f->commits == 0);
    for (int i = 0; i < NSTRUCTS; i++)
        CHECK(f->sr[MISC(i)] == 0x6b0c && f->flash[MISC(i)] == 0x6b0c);
    free(f);
}

static void test_readback_mismatch_rolls_back(void)
{
    struct fake *f = card(0x6b0c, 0x6b0c, 0x6b0c, 0x6b0c);
    struct nvm_io io = IO(f);
    struct phy_layout l;
    char err[160];

    CHECK(phy_locate(&io, &l, err, sizeof(err)) == 0);
    f->corrupt_word = MISC(1);
    CHECK(unlock_apply(&io, &l, 0, nul) < 0);
    CHECK(f->commits == 0);
    for (int i = 0; i < NSTRUCTS; i++)
        CHECK(f->sr[MISC(i)] == 0x6b0c);
    free(f);
}

static void test_commit_failure_rolls_back(void)
{
    struct fake *f = card(0x6b0c, 0x6b0c, 0x6b0c, 0x6b0c);
    struct nvm_io io = IO(f);
    struct phy_layout l;
    char err[160];

    CHECK(phy_locate(&io, &l, err, sizeof(err)) == 0);
    f->fail_commit = 1;
    CHECK(unlock_apply(&io, &l, 0, nul) < 0);
    for (int i = 0; i < NSTRUCTS; i++)
        CHECK(f->sr[MISC(i)] == 0x6b0c);
    free(f);
}

static void test_backup_roundtrip_and_restore(void)
{
    struct fake *f = card(0x6b0c, 0x6b0c, 0x6b0c, 0x6b0c);
    struct nvm_io io = IO(f);
    struct phy_layout l;
    char err[160];
    uint32_t w[NSTRUCTS];
    uint16_t v[NSTRUCTS];

    CHECK(phy_locate(&io, &l, err, sizeof(err)) == 0);
    FILE *tmp = memfile();
    CHECK(write_backup(tmp, "enp94s0f0", &l) == 0);
    CHECK(unlock_apply(&io, &l, 0, nul) == 4);
    CHECK(f->flash[MISC(0)] == 0x630c);

    rewind(tmp);
    CHECK(parse_backup(tmp, w, v, NSTRUCTS) == 4);
    fclose(tmp);
    CHECK(w[0] == MISC(0) && v[0] == 0x6b0c);

    CHECK(restore_apply(&io, &l, w, v, 4, nul) == 4);
    for (int i = 0; i < NSTRUCTS; i++)
        CHECK(f->flash[MISC(i)] == 0x6b0c);
    CHECK(f->commits == 2);
    free(f);
}

static void test_restore_rejects_foreign_words(void)
{
    struct fake *f = card(0x630c, 0x630c, 0x630c, 0x630c);
    struct nvm_io io = IO(f);
    struct phy_layout l;
    char err[160];

    CHECK(phy_locate(&io, &l, err, sizeof(err)) == 0);

    uint32_t w1[] = { 0x0048 };              /* not a MISC word */
    uint16_t v1[] = { 0x6b0c };
    CHECK(restore_apply(&io, &l, w1, v1, 1, nul) < 0);

    uint32_t w2[] = { MISC(0) };             /* differs beyond lock bit */
    uint16_t v2[] = { 0xffff };
    CHECK(restore_apply(&io, &l, w2, v2, 1, nul) < 0);

    uint32_t w3[] = { MISC(0), MISC(0) };    /* duplicate */
    uint16_t v3[] = { 0x6b0c, 0x6b0c };
    CHECK(restore_apply(&io, &l, w3, v3, 2, nul) < 0);

    CHECK(f->writes == 0 && f->commits == 0);
    free(f);
}

static void test_parse_backup_rejects_junk(void)
{
    uint32_t w[NSTRUCTS];
    uint16_t v[NSTRUCTS];
    const char *bad[] = {
        "0x69c6\n",                       /* missing value */
        "0x69c6 0x10000\n",               /* value > 16 bits */
        "0x9000 0x630c\n",                /* past Shadow RAM */
        "0x69c6 0x630c trailing\n",       /* junk */
        "1 1\n2 2\n3 3\n4 4\n5 5\n",      /* too many lines */
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        FILE *t = memfile();
        fputs(bad[i], t);
        rewind(t);
        CHECK(parse_backup(t, w, v, NSTRUCTS) < 0);
        fclose(t);
    }
    FILE *t = memfile();
    fputs("# comment\n\n  0x69c6 0x630c\r\n", t);
    rewind(t);
    CHECK(parse_backup(t, w, v, NSTRUCTS) == 1);
    fclose(t);
}

static void test_device_ids(void)
{
    CHECK(device_supported(0x8086, 0x1572));  /* X710 SFP+ */
    CHECK(device_supported(0x8086, 0x1583));  /* XL710 QSFP+ */
    CHECK(!device_supported(0x8086, 0x10fb)); /* 82599: ixgbe */
    CHECK(!device_supported(0x8086, 0x1593)); /* E810: ice */
    CHECK(!device_supported(0x15b3, 0x1572)); /* wrong vendor */
}

int main(void)
{
    nul = fopen("/dev/null", "w");
    struct { const char *name; void (*fn)(void); } t[] = {
        { "locate", test_locate },
        { "unlock clears only the lock bit", test_unlock_clears_only_lock_bit },
        { "already unlocked is a no-op", test_already_unlocked_is_noop },
        { "mixed structs handled per struct", test_mixed_is_per_struct },
        { "dry run writes nothing", test_dry_run_writes_nothing },
        { "refuses bad layouts", test_refuses_bad_layouts },
        { "write failure rolls back", test_write_failure_rolls_back },
        { "read-back mismatch rolls back", test_readback_mismatch_rolls_back },
        { "commit failure rolls back", test_commit_failure_rolls_back },
        { "backup round trip and restore", test_backup_roundtrip_and_restore },
        { "restore rejects foreign words", test_restore_rejects_foreign_words },
        { "parse_backup rejects junk", test_parse_backup_rejects_junk },
        { "device ids", test_device_ids },
    };
    for (size_t i = 0; i < sizeof(t) / sizeof(t[0]); i++) {
        int before = failures;
        t[i].fn();
        printf("%s %s\n", failures == before ? "ok  " : "FAIL", t[i].name);
    }
    printf("%d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
