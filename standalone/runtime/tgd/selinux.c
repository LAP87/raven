/*
 * `tgd boot`'s switch to SELinux permissive, after every boot gate (docs/safety.md,
 * I8; why: docs/architecture.md). DJI's `setenforce 0` is reachable only through
 * its ADB-enable handler, so this clears the enforce byte through /dev/mem, which
 * dji_services may map, as the host does (selinux.ts). RAM only.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "tgd.h"

int selinux_boot_permissive(void) {
    static const uint32_t addrs[] = TG_SELINUX_STATE, sigs[] = TG_SELINUX_SIGNATURE;
    char p[TGC_PATH_MAX];
    P(p, TG_PATH_DEV_MEM);
    int fd = open(p, O_RDWR | O_SYNC | O_CLOEXEC);
    if (fd < 0) {
        tgc_log('W', "tgd", "boot: cannot open %s: %s", TG_PATH_DEV_MEM, strerror(errno));
        return -1;
    }
    long page = sysconf(_SC_PAGESIZE);
    int rc = -1;
    for (int i = 0; i < TG_SELINUX_STATE_COUNT && rc < 0; i++) {
        uint32_t a = addrs[i], base = a & ~(uint32_t)(page - 1);
        size_t len = (a - base) + 4 + TG_SELINUX_ENFORCE_OFFSET;
        uint8_t *m = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)base);
        if (m == MAP_FAILED) {
            tgc_log('W', "tgd", "boot: cannot map 0x%x: %s", (unsigned)base, strerror(errno));
            continue;
        }
        uint32_t word = *(volatile uint32_t *)(m + (a - base));
        for (int s = 0; s < TG_SELINUX_SIGNATURE_COUNT; s++) {
            if (word != sigs[s]) continue;
            *(volatile uint8_t *)(m + (a - base) + TG_SELINUX_ENFORCE_OFFSET) = 0;
            tgc_log('I', "tgd", "boot: SELinux permissive (selinux_state at 0x%x)", (unsigned)a);
            rc = 0;
            break;
        }
        munmap(m, len);
    }
    close(fd);
    if (rc < 0) tgc_log('W', "tgd", "boot: no known selinux_state address matched");
    return rc;
}
