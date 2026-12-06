// SPDX-License-Identifier: GPL-2.0
#include <linux/device.h>
#include <linux/errno.h>
#include <linux/fs.h>
#include <linux/kernel.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/sysfs.h>
#include <linux/vmalloc.h>
#include "mb86H/pcie/receive.h"
#include "capture.h"
#include "capture_buffer.h"
#include "transport.h"


struct mb86H_pcie_capture {
    struct pcie_chip *chip;
    struct mutex lock;
    void *handle;
    u8 *block;
    struct mb86H_capture_buffer buffer;
    size_t block_bytes;
    u64 blocks;
    u64 generation;
    u64 armed;
    int first_error, start_status, stop_status;
    bool active, completed, stopping, stop_attempted, stop_confirmed, node;
    struct bin_attribute attr;
};

static ssize_t raw_capture_read(struct file *file, struct kobject *kobj,
                                const struct bin_attribute *attr, char *buffer,
                                loff_t offset, size_t count)
{
    struct mb86H_pcie_capture *capture =
        container_of(attr, struct mb86H_pcie_capture, attr);
    int rc;

    (void)file;
    (void)kobj;
    if (offset < 0)
        return -EINVAL;
    mutex_lock(&capture->lock);
    rc=mb86H_capture_buffer_read(&capture->buffer,(u64)offset,buffer,&count);
    if(!rc && !count && !capture->stop_confirmed)rc=-EAGAIN;
    mutex_unlock(&capture->lock);
    return rc?rc:(ssize_t)count;
}

static int capture_callback(void *opaque, int rc, const u8 *data, size_t bytes)
{
    struct mb86H_pcie_capture *capture = opaque;

    mutex_lock(&capture->lock);
    if (rc) {
        if (!capture->first_error)
            capture->first_error = rc;
        capture->active = false;
        capture->completed = true;
        mutex_unlock(&capture->lock);
        return 1;
    }
    if (!capture->active) {
        mutex_unlock(&capture->lock);
        return 1;
    }
    if (!data || bytes != capture->block_bytes) {
        if (!capture->first_error)
            capture->first_error = -EMSGSIZE;
        capture->active = false;
        capture->completed = true;
        mutex_unlock(&capture->lock);
        return 1;
    }
    rc=mb86H_capture_buffer_put(&capture->buffer,data,bytes);
    if (rc) {
        if (!capture->first_error)
            capture->first_error = rc;
        capture->active = false;
        capture->completed = true;
        mutex_unlock(&capture->lock);
        return 1;
    }
    ++capture->blocks;
    if (capture->stopping) {
        capture->active = false;
        capture->completed = true;
        mutex_unlock(&capture->lock);
        return 1;
    }
    mutex_unlock(&capture->lock);
    return 0;
}

static void capture_destroy(struct mb86H_pcie_capture *capture)
{
    if (!capture)
        return;
    if (capture->node)
        device_remove_bin_file(capture->chip->device, &capture->attr);
    vfree(capture->buffer.data);
    kfree(capture->block);
    kfree(capture);
}

static int capture_start_common(struct pcie_chip *chip, size_t block_bytes,
                              size_t capacity_bytes,u64 generation,bool stop_snapshot,
                              struct mb86H_pcie_capture **out)
{
    struct mb86H_pcie_capture *capture;
    int rc;

    if (out)
        *out = NULL;
    if (!chip || !out || !generation || block_bytes < 4 ||
        block_bytes > MB86H_PCIE_RECEIVE_MAX_BYTES ||
        (block_bytes & 3) || capacity_bytes < block_bytes ||
        capacity_bytes > MB86H_PCIE_CAPTURE_MAX_BYTES ||
        (capacity_bytes % block_bytes))
        return -EINVAL;
    capture = kzalloc(sizeof(*capture), GFP_KERNEL);
    if (!capture)
        return -ENOMEM;
    capture->block = kmalloc(block_bytes, GFP_KERNEL);
    capture->buffer.data = vzalloc(capacity_bytes);
    if (!capture->block || !capture->buffer.data) {
        capture_destroy(capture);
        return -ENOMEM;
    }
    capture->chip = chip;
    capture->generation = generation;
    capture->block_bytes = block_bytes;
    capture->buffer.capacity = capacity_bytes;
    capture->active = true;
    mutex_init(&capture->lock);
    sysfs_bin_attr_init(&capture->attr);
    capture->attr.attr.name = chip->index ? "raw_capture1" : "raw_capture";
    capture->attr.attr.mode = 0400;
    capture->attr.read = raw_capture_read;
    /* A zero sysfs bin size permits absolute stream offsets across wrap.
     * raw_capture_read enforces the retained interval under the same lock. */
    capture->attr.size = 0;
    rc = device_create_bin_file(chip->device, &capture->attr);
    if (rc) {
        capture_destroy(capture);
        return rc;
    }
    capture->node = true;
    rc = stop_snapshot ? mb86H_pcie_receive_snapshot_start(chip,capture->block,
                                                  block_bytes,capture_callback,capture,
                                                  &capture->handle) :
        mb86H_pcie_transport_ops.receive_start(chip, capture->block,
                                                  block_bytes,
                                                  capture_callback, capture,
                                                  &capture->handle);
    capture->start_status = rc;
    if (!rc)
        capture->armed=mb86H_pcie_receive_armed(chip,capture->handle);
    if (rc && !capture->handle) {
        capture_destroy(capture);
        return rc;
    }
    if (rc) {
        capture->active = false;
        capture->completed = true;
        capture->first_error = rc;
    }
    *out = capture;
    return rc;
}

int mb86H_pcie_capture_start(struct pcie_chip *chip,size_t block_bytes,
                              size_t capacity_bytes,u64 generation,
                              struct mb86H_pcie_capture **out)
{return capture_start_common(chip,block_bytes,capacity_bytes,generation,false,out);}

int mb86H_pcie_capture_start_diagnostic(struct pcie_chip *chip,size_t block_bytes,
                              size_t capacity_bytes,u64 generation,
                              struct mb86H_pcie_capture **out)
{
    return capture_start_common(chip,block_bytes,capacity_bytes,generation,
        block_bytes<=MB86H_PCIE_RECEIVE_SNAPSHOT_MAX_BYTES,out);
}

int mb86H_pcie_capture_stop(struct mb86H_pcie_capture *capture)
{
    void *handle;
    int rc;

    if (!capture)
        return -EINVAL;
    mutex_lock(&capture->lock);
    if (capture->stop_confirmed) {
        mutex_unlock(&capture->lock);
        return 0;
    }
    if (capture->stop_attempted) {
        rc = capture->stop_status;
        mutex_unlock(&capture->lock);
        return rc;
    }
    capture->stop_attempted = true;
    capture->stopping = true;
    handle = capture->handle;
    capture->armed=mb86H_pcie_receive_armed(capture->chip,handle);
    mutex_unlock(&capture->lock);
    rc = handle ? mb86H_pcie_transport_ops.receive_stop(capture->chip, handle) :
        (capture->start_status ? capture->start_status : -EINVAL);
    mutex_lock(&capture->lock);
    capture->stop_status = rc;
    capture->active = false;
    capture->completed = true;
    if (!rc) {
        capture->handle = NULL;
        capture->stop_confirmed = true;
        capture->completed = true;
    } else if (!capture->first_error) {
        capture->first_error = rc;
    }
    mutex_unlock(&capture->lock);
    return rc;
}

int mb86H_pcie_capture_consume(struct mb86H_pcie_capture *capture,u64 generation,u64 end)
{
    int rc;
    if(!capture)return -EINVAL;
    mutex_lock(&capture->lock);
    rc=generation==capture->generation?
        mb86H_capture_buffer_consume(&capture->buffer,end,capture->block_bytes):-ESTALE;
    mutex_unlock(&capture->lock);
    return rc;
}

void mb86H_pcie_capture_receiver_stopped(struct mb86H_pcie_capture *capture)
{
    if (!capture)
        return;
    mutex_lock(&capture->lock);
    capture->handle = NULL;
    capture->active = false;
    capture->completed = true;
    capture->stop_status = 0;
    capture->stop_confirmed = true;
    mutex_unlock(&capture->lock);
}

void mb86H_pcie_capture_status(struct mb86H_pcie_capture *capture,
                                struct mb86H_pcie_capture_status *status)
{
    if (!status)
        return;
    *status = (struct mb86H_pcie_capture_status){};
    if (!capture)
        return;
    mutex_lock(&capture->lock);
    status->block_bytes = capture->block_bytes;
    status->generation = capture->generation;
    status->capacity_bytes = capture->buffer.capacity;
    status->bytes = capture->buffer.produced;
    status->consumed = capture->buffer.consumed;
    status->retained = (size_t)(capture->buffer.produced-capture->buffer.consumed);
    status->free_bytes = capture->buffer.capacity-status->retained;
    status->blocks = capture->blocks;
    if (capture->handle)
        capture->armed=mb86H_pcie_receive_armed(capture->chip,capture->handle);
    status->armed = capture->armed;
    status->first_error = capture->first_error;
    status->start_status = capture->start_status;
    status->stop_status = capture->stop_status;
    status->active = capture->active;
    status->completed = capture->completed;
    status->stop_confirmed = capture->stop_confirmed;
    mutex_unlock(&capture->lock);
}

void mb86H_pcie_capture_cleanup(struct mb86H_pcie_capture *capture)
{
    if (!capture)
        return;
    mutex_lock(&capture->lock);
    if (!capture->stop_confirmed) {
        mutex_unlock(&capture->lock);
        return;
    }
    mutex_unlock(&capture->lock);
    capture_destroy(capture);
}
