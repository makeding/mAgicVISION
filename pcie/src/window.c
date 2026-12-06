/* SPDX-License-Identifier: MIT */
#include "mb86H/pcie/window.h"
#ifdef __KERNEL__
#include <linux/errno.h>
#else
#include <errno.h>
#endif

int mb86H_pcie_offset(enum mb86H_pcie_path path, uint32_t address,
                         uint32_t bytes, uint32_t *offset, uint32_t *selector)
{
    uint32_t mapped;
    if (!offset || !selector || (address & 1u) ||
        address > MB86H_PCIE_INTERNAL_MAX || bytes < 4)
        return -EINVAL;
    if (path == MB86H_PCIE_DIRECT) mapped = address * 2u;
    else if (path == MB86H_PCIE_WINDOWED) {
        if (bytes - 4 < MB86H_PCIE_SELECTOR) return -ERANGE;
        mapped = MB86H_PCIE_WINDOW_BASE + ((address >> 1) & 0x7ffe0000u)
                 + 2u * (address & 0xffffu);
    } else return -EINVAL;
    if (mapped > bytes - 4) return -ERANGE;
    *offset = mapped;
    *selector = (address >> 16) & 3u;
    return 0;
}

static int access_word(struct mb86H_pcie_window *w, enum mb86H_pcie_path path,
                       uint32_t address, uint32_t *value, int writing,
                       struct mb86H_pcie_access_result *result)
{
    struct mb86H_pcie_access_result r = {0, 0};
    unsigned long flags;
    uint32_t offset, selector, saved = 0, observed;
    int rc, saved_valid = 0;
    if (!result) return -EINVAL;
    *result = r;
    if (!w || !value || !w->io || !w->io->read32 || !w->io->write32 ||
        !w->io->lock || !w->io->unlock) {
        result->access_error = -EINVAL;
        return -EINVAL;
    }
    rc = mb86H_pcie_offset(path, address, w->bar_bytes, &offset, &selector);
    if (rc) { result->access_error = rc; return rc; }
    w->io->lock(w->opaque, &flags);
    if (w->restore_error) {
        r.restore_error = w->restore_error;
        goto unlock;
    }
    if (path == MB86H_PCIE_WINDOWED) {
        r.access_error = w->io->read32(w->opaque, MB86H_PCIE_SELECTOR, &saved);
        if (r.access_error) goto unlock;
        saved_valid = 1;
        r.access_error = w->io->write32(w->opaque, MB86H_PCIE_SELECTOR, selector);
        if (r.access_error) goto restore;
        r.access_error = w->io->read32(w->opaque, MB86H_PCIE_SELECTOR, &observed);
        if (!r.access_error && observed != selector) r.access_error = -EIO;
        if (r.access_error) goto restore;
    }
    r.access_error = writing ? w->io->write32(w->opaque, offset, *value) :
                              w->io->read32(w->opaque, offset, value);
restore:
    if (saved_valid) {
        r.restore_error = w->io->write32(w->opaque, MB86H_PCIE_SELECTOR, saved);
        rc = w->io->read32(w->opaque, MB86H_PCIE_SELECTOR, &observed);
        if (!r.restore_error) r.restore_error = rc ? rc : observed != saved ? -EIO : 0;
        if (r.restore_error) w->restore_error = r.restore_error;
    }
unlock:
    w->io->unlock(w->opaque, flags);
    *result = r;
    return r.access_error ? r.access_error : r.restore_error;
}
int mb86H_pcie_read(struct mb86H_pcie_window *w, enum mb86H_pcie_path path,
                       uint32_t address, uint32_t *value,
                       struct mb86H_pcie_access_result *result)
{
    return access_word(w, path, address, value, 0, result);
}
int mb86H_pcie_write(struct mb86H_pcie_window *w, enum mb86H_pcie_path path,
                        uint32_t address, uint32_t value,
                        struct mb86H_pcie_access_result *result)
{
    return access_word(w, path, address, &value, 1, result);
}
