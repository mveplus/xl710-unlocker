/*
 * xl710_unlock: report, clear or restore the "Intel-qualified modules only"
 * bit in the NVM of an Intel X710/XL710 NIC, through the i40e driver.
 *
 * Default is read-only. Writing needs -u (unlock) or -r FILE (restore).
 */
#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <linux/if.h>
#include <linux/sockios.h>
#include <stdint.h>

#include "syscalls.h"
#include "unlock.h"

struct eth_ctx {
    int fd;
    char ifname[IFNAMSIZ];
    uint16_t devid;
    struct ethtool_eeprom *ee;
};

static uint32_t magic(uint16_t devid, uint32_t trans)
{
    return ((uint32_t)devid << 16) | (trans << I40E_NVM_TRANS_SHIFT);
}

static int eth_call(struct eth_ctx *c, uint32_t cmd, uint32_t mg,
                    uint32_t byte_off)
{
    struct ifreq ifr;

    memset(&ifr, 0, sizeof(ifr));
    snprintf(ifr.ifr_name, IFNAMSIZ, "%s", c->ifname);
    c->ee->cmd = cmd;
    c->ee->magic = mg;
    c->ee->len = 2;
    c->ee->offset = byte_off;
    ifr.ifr_data = (void *)c->ee;
    return ioctl(c->fd, SIOCETHTOOL, &ifr) < 0 ? -1 : 0;
}

static int eth_read(void *ctx, uint32_t word, uint16_t *val)
{
    struct eth_ctx *c = ctx;
    if (eth_call(c, ETHTOOL_GEEPROM, magic(c->devid, I40E_NVM_SA), word << 1))
        return -1;
    memcpy(val, c->ee->data, 2);
    return 0;
}

static int eth_write(void *ctx, uint32_t word, uint16_t val)
{
    struct eth_ctx *c = ctx;
    memcpy(c->ee->data, &val, 2);
    int r = eth_call(c, ETHTOOL_SEEPROM, magic(c->devid, I40E_NVM_SA),
                     word << 1);
    usleep(100 * 1000); /* the admin queue needs a moment between writes */
    return r;
}

static int eth_commit(void *ctx)
{
    struct eth_ctx *c = ctx;
    memset(c->ee->data, 0, 2);
    int r = eth_call(c, ETHTOOL_SEEPROM,
                     magic(c->devid, I40E_NVM_CSUM | I40E_NVM_SA), 0);
    sleep(1);
    return r;
}

static int read_hex(const char *path, unsigned long *out)
{
    char buf[32];
    FILE *f = fopen(path, "r");
    if (!f)
        return -1;
    char *ok = fgets(buf, sizeof(buf), f);
    fclose(f);
    if (!ok)
        return -1;
    char *end;
    *out = strtoul(buf, &end, 16);
    return end == buf ? -1 : 0;
}

/* Check the interface is an i40e-driven 700-series port. Fills devid. */
static int check_device(const char *ifname, uint16_t *devid)
{
    char path[256], link[256];
    unsigned long vendor, device;

    snprintf(path, sizeof(path), "/sys/class/net/%s/device/vendor", ifname);
    if (read_hex(path, &vendor)) {
        fprintf(stderr, "%s: no PCI device behind this interface\n", ifname);
        return -1;
    }
    snprintf(path, sizeof(path), "/sys/class/net/%s/device/device", ifname);
    if (read_hex(path, &device))
        return -1;

    snprintf(path, sizeof(path), "/sys/class/net/%s/device/driver", ifname);
    ssize_t n = readlink(path, link, sizeof(link) - 1);
    if (n < 0) {
        fprintf(stderr, "%s: no driver bound\n", ifname);
        return -1;
    }
    link[n] = '\0';
    const char *drv = basename(link);

    printf("Device: %04lx:%04lx, driver %s\n", vendor, device, drv);
    if (strcmp(drv, "i40e") != 0) {
        fprintf(stderr, "%s: driver is %s, need i40e\n", ifname, drv);
        return -1;
    }
    if (!device_supported((uint16_t)vendor, (uint16_t)device)) {
        fprintf(stderr, "%s: %04lx:%04lx is not a supported X710/XL710\n",
                ifname, vendor, device);
        return -1;
    }
    *devid = (uint16_t)device;
    return 0;
}

static int confirm(const char *what)
{
    char line[16];

    if (!isatty(STDIN_FILENO)) {
        fprintf(stderr, "Not a terminal: pass -y to %s without a prompt\n",
                what);
        return 0;
    }
    printf("Type 'yes' to %s: ", what);
    fflush(stdout);
    if (!fgets(line, sizeof(line), stdin))
        return 0;
    return strcmp(line, "yes\n") == 0;
}

static void usage(const char *prog)
{
    fprintf(stderr,
        "Usage: %s [-u [-b FILE] | -r FILE] [-y] [-n] <interface>\n"
        "  (no option)  report lock state only, write nothing\n"
        "  -u           clear the lock bit (backup written first)\n"
        "  -b FILE      backup file for -u (default xl710-backup-<if>.txt)\n"
        "  -r FILE      restore MISC words from a backup file\n"
        "  -y           do not prompt\n"
        "  -n IF        interface, same as the positional argument\n"
        "Exit: 0 ok, 1 error, 2 usage, 3 report only and card is locked\n",
        prog);
}

int main(int argc, char **argv)
{
    int do_unlock = 0, yes = 0, opt;
    const char *ifname = NULL, *backup = NULL, *restore = NULL;
    char defbackup[64], err[160];

    while ((opt = getopt(argc, argv, "ub:r:yn:h")) != -1) {
        switch (opt) {
        case 'u': do_unlock = 1; break;
        case 'b': backup = optarg; break;
        case 'r': restore = optarg; break;
        case 'y': yes = 1; break;
        case 'n': ifname = optarg; break;
        default: usage(argv[0]); return opt == 'h' ? 0 : 2;
        }
    }
    if (!ifname && optind < argc)
        ifname = argv[optind++];
    if (!ifname || optind != argc || (do_unlock && restore) ||
        (backup && !do_unlock) || strlen(ifname) >= IFNAMSIZ) {
        usage(argv[0]);
        return 2;
    }

    struct eth_ctx c = { .fd = -1 };
    snprintf(c.ifname, IFNAMSIZ, "%s", ifname);
    if (check_device(ifname, &c.devid))
        return 1;

    c.fd = socket(AF_INET, SOCK_DGRAM, 0);
    c.ee = calloc(1, sizeof(*c.ee) + 2);
    if (c.fd < 0 || !c.ee) {
        perror("setup");
        return 1;
    }
    struct nvm_io io = { &c, eth_read, eth_write, eth_commit };
    struct phy_layout l;
    int rc = 1;

    if (phy_locate(&io, &l, err, sizeof(err))) {
        fprintf(stderr, "Refusing: %s (%s)\n", err, strerror(errno));
        goto out;
    }
    printf("EMP pointer: 0x%04x\nPHY offset: 0x%04x\nPHY struct size: 0x%04x\n",
           l.emp, l.phy, l.size);
    for (int i = 0; i < NSTRUCTS; i++)
        printf("Struct %d MISC (word 0x%04x): 0x%04x %s\n", i, l.misc_word[i],
               l.misc_val[i], l.misc_val[i] & LOCK_BIT ? "locked" : "unlocked");
    printf("The lock is per card: every port of this card shares it.\n");

    if (restore) {
        uint32_t w[NSTRUCTS];
        uint16_t v[NSTRUCTS];
        FILE *f = fopen(restore, "r");
        int n = f ? parse_backup(f, w, v, NSTRUCTS) : -1;
        if (f)
            fclose(f);
        if (n <= 0) {
            fprintf(stderr, "%s: unreadable or empty backup\n", restore);
            goto out;
        }
        if (!yes && !confirm("restore these words to the NVM"))
            goto out;
        rc = restore_apply(&io, &l, w, v, n, stdout) < 0 ? 1 : 0;
        goto out;
    }

    int locked = count_locked(&l);
    if (!do_unlock) {
        rc = locked ? 3 : 0;
        if (locked)
            printf("Locked. Run again with -u to unlock.\n");
        goto out;
    }
    if (!locked) {
        printf("Nothing to do.\n");
        rc = 0;
        goto out;
    }

    if (!backup) {
        snprintf(defbackup, sizeof(defbackup), "xl710-backup-%s.txt", ifname);
        backup = defbackup;
    }
    int bfd = open(backup, O_WRONLY | O_CREAT | O_EXCL, 0600);
    FILE *bf = bfd < 0 ? NULL : fdopen(bfd, "w");
    if (!bf || write_backup(bf, ifname, &l)) {
        fprintf(stderr, "%s: cannot write backup (%s); will not unlock\n",
                backup, strerror(errno));
        if (bf)
            fclose(bf);
        goto out;
    }
    fclose(bf);
    printf("Backup written to %s\n", backup);

    unlock_apply(&io, &l, 1, stdout);
    if (!yes && !confirm("write these changes to the NIC NVM"))
        goto out;
    rc = unlock_apply(&io, &l, 0, stdout) < 0 ? 1 : 0;
    if (rc == 0)
        printf("Done. Reboot (or reload i40e) for the link to come up. "
               "Any NVM update will lock the card again.\n");
out:
    free(c.ee);
    if (c.fd >= 0)
        close(c.fd);
    return rc;
}
