// SPDX-License-Identifier: GPL-2.0
#include <linux/io.h>
#include <linux/firmware.h>
#include <linux/string.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pci.h>
#include <linux/pm.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include "mb86H/pcie/window.h"
#include "capture.h"
#include "transport.h"
#include "dvb.h"
#include "diagnostics.h"
#include "mb86H/resident_image.h"
#include "../../device/gv_mvp_xsw/profile.h"
#include "../../device/gv_mvp_xs/profile.h"

/* One board owner for normal DVB or explicitly selected diagnostics. All RF
 * policy remains in the shared session and firmware device backend. */
static bool adopt_resident;
module_param(adopt_resident,bool,0400);
MODULE_PARM_DESC(adopt_resident,"Adopt a clean matching resident on both chips without native upload");

struct pcie_board {
    struct pci_dev *pdev;
    void __iomem *bar[3];
    spinlock_t window_lock;
    struct mutex control_lock,update_lock;
    struct mb86H_pcie_window window;
    struct pcie_chip chip[MB86H_PCIE_MAX_CHIPS];
    const struct mb86H_pcie_device *profile;
    unsigned int chip_count;
    struct mb86H_pcie_diagnostics diagnostics;
    bool removing,pm_suspended,update_file_created,status_file_created;
};

/* This is the existing board/transport owner. No second BAR or USB owner. */
static ssize_t resident_update_store(struct device *dev,struct device_attribute *attr,
                                     const char *buffer,size_t count)
{
    struct pci_dev *pdev=to_pci_dev(dev);
    struct pcie_board *b=pci_get_drvdata(pdev);
    const struct firmware *fw=NULL;
    char *allocation,*name;
    const char *stage="file";
    unsigned completed=0;
    bool frozen=false;
    int rc=0,other,drain;
    (void)attr;
    if(!b || !count || count>PAGE_SIZE)return -EINVAL;
    if(!try_module_get(THIS_MODULE))return -ENODEV;
    allocation=kmemdup_nul(buffer,count,GFP_KERNEL);
    if(!allocation){module_put(THIS_MODULE);return -ENOMEM;}
    name=strim(allocation);
    mutex_lock(&b->update_lock);
    if(b->removing || !b->chip[0].dvb || !b->chip[1].child_dvb) {rc=-ENODEV;goto out;}
    if(!*name){rc=-EINVAL;goto out;}
    rc=request_firmware_direct(&fw,name,dev);if(rc)goto out;
    if(fw->size!=MB86H_RESIDENT_BYTES){rc=-EINVAL;goto out;}
    rc=mb86H_resident_image_validate(fw->data);if(rc)goto out;
    stage="freeze";frozen=true;
    rc=mb86H_pcie_child_update_freeze(&b->chip[1]);
    other=mb86H_pcie_dvb_update_freeze(&b->chip[0]);if(!rc)rc=other;
    if(!rc) {
        mutex_lock(&b->control_lock);
        stage="prepare-child";rc=mb86H_pcie_prepare_update(&b->chip[1]);
        if(!rc){stage="prepare-parent";rc=mb86H_pcie_prepare_update(&b->chip[0]);}
        mutex_unlock(&b->control_lock);
    }
    /* Keep the last armed RX descriptors available until FW retires output.
     * Then cancel/drain every host context, even if FW preparation failed. */
    drain=mb86H_pcie_child_update_drain(&b->chip[1]);
    other=mb86H_pcie_dvb_update_drain(&b->chip[0]);if(!drain)drain=other;
    if(!rc && drain){stage="host-rx-drain";rc=drain;}
    if(rc)goto out;
    mutex_lock(&b->control_lock);
    stage="program-child";
    rc=mb86H_pcie_hot_update_image(&b->chip[1],fw->data,fw->size,&b->chip[1].session.sequence);
    if(!rc) {
        completed|=2;stage="program-parent";
        rc=mb86H_pcie_hot_update_image(&b->chip[0],fw->data,fw->size,&b->chip[0].session.sequence);
    }
    if(!rc){completed|=1;stage="initialize-parent";rc=mb86H_pcie_dvb_update_reinitialize(&b->chip[0]);}
    if(!rc){stage="initialize-child";rc=mb86H_pcie_child_update_reinitialize(&b->chip[1]);}
    mutex_unlock(&b->control_lock);
    if(!rc) {
        mb86H_pcie_dvb_update_finish(&b->chip[0]);
        mb86H_pcie_child_update_finish(&b->chip[1]);stage="complete";
    }
out:
    dev_info(dev,"PCIe dual resident update stage=%s result=%d completed_mask=%#x; %s\n",
        stage,rc,completed,rc?(frozen?"DVB remains fenced; no replay":"update not started; no FW request"):
            "both DVB owners resumed");
    if(fw)release_firmware(fw);
    mutex_unlock(&b->update_lock);kfree(allocation);module_put(THIS_MODULE);
    return rc?(ssize_t)rc:(ssize_t)count;
}
static DEVICE_ATTR_WO(resident_update);

static ssize_t stream_status_show(struct device *dev,struct device_attribute *attr,char *buffer)
{
    struct pcie_board *b=pci_get_drvdata(to_pci_dev(dev));
    static const struct {unsigned page,offset;} pages[]={
        {2,0},{3,0},{MB86H_XSW_STATUS_PAGE_SOURCE_DIGEST,0},{6,0},
        {MB86H_XSW_STATUS_PAGE_INPUT_ERROR,0},{MB86H_XSW_STATUS_PAGE_INPUT_ERROR,32},
        {11,0},{MB86H_XSW_STATUS_PAGE_INPUT_ROUTING,0},{0,0}};
    u8 response[64];
    ssize_t bytes=0;
    int rc;
    (void)attr;
    if(!b)return -ENODEV;
    mutex_lock(&b->update_lock);
    if(b->removing || b->pm_suspended){bytes=-EBUSY;goto out;}
    for(unsigned chip=0;chip<b->chip_count;++chip)
        for(unsigned i=0;i<ARRAY_SIZE(pages);++i) {
            unsigned page=pages[i].page;
            if(b->chip_count==1 && page==MB86H_XSW_STATUS_PAGE_INPUT_ROUTING)continue;
            if(chip && (page==2 || page==3))continue;
            mutex_lock(&b->control_lock);
            rc=chip?mb86H_pcie_child_observe_stream(&b->chip[chip],page,pages[i].offset,response):
                    mb86H_pcie_dvb_observe_stream(&b->chip[chip],page,pages[i].offset,response);
            mutex_unlock(&b->control_lock);
            bytes+=sysfs_emit_at(buffer,bytes,"chip=%u page=%u result=%d response=%*phN command=%#x offset=%u\n",
                chip,page?page:MB86H_DEVICE_QUERY_STATE,rc,rc?0:64,response,
                page?MB86H_RESIDENT_COMMAND_STATUS:MB86H_RESIDENT_COMMAND_DEVICE_QUERY,pages[i].offset);
            if(rc)goto out;
        }
out:
    mutex_unlock(&b->update_lock);return bytes;
}
static DEVICE_ATTR_RO(stream_status);

int mb86H_pcie_chip_read(struct pcie_chip *chip, uint32_t address,
                           uint32_t *value, struct mb86H_pcie_access_result *result)
{
    if (!chip || !chip->board) return -EINVAL;
    return mb86H_pcie_read(&chip->board->window,chip->path,address,value,result);
}
int mb86H_pcie_chip_write(struct pcie_chip *chip, uint32_t address,
                            uint32_t value, struct mb86H_pcie_access_result *result)
{
    if (!chip || !chip->board) return -EINVAL;
    return mb86H_pcie_write(&chip->board->window,chip->path,address,value,result);
}
int mb86H_pcie_prepare_selected(struct pcie_chip *chip)
{
    if(!chip || !chip->board || chip->index!=1)return -EINVAL;
    return mb86H_pcie_secondary_prepare(&chip->board->chip[0],chip);
}

static void window_lock(void *opaque, unsigned long *flags)
{
    struct pcie_board *b = opaque;
    spin_lock_irqsave(&b->window_lock, *flags);
}
static void window_unlock(void *opaque, unsigned long flags)
{
    struct pcie_board *b = opaque;
    spin_unlock_irqrestore(&b->window_lock, flags);
}
static int window_read(void *opaque, uint32_t offset, uint32_t *value)
{
    struct pcie_board *b = opaque;
    if (b->removing || pci_channel_offline(b->pdev)) return -ENODEV;
    if ((offset & 3) || offset > b->window.bar_bytes - 4) return -EINVAL;
    *value = readl(b->bar[2] + offset);
    /* The selector only carries a small page value; all ones is not a
     * valid selector and must not be treated as a restorable snapshot. */
    if (offset == MB86H_PCIE_SELECTOR && *value == U32_MAX)
        return -ENODEV;
    return 0;
}
static int window_write(void *opaque, uint32_t offset, uint32_t value)
{
    struct pcie_board *b = opaque;
    if (b->removing || pci_channel_offline(b->pdev)) return -ENODEV;
    if ((offset & 3) || offset > b->window.bar_bytes - 4) return -EINVAL;
    writel(value, b->bar[2] + offset);
    /* Flush posted writes using the readable selector, never by reading
     * back a side-effect register written by the caller. */
    if (readl(b->bar[2] + MB86H_PCIE_SELECTOR) == U32_MAX)
        return -ENODEV;
    return 0;
}
static const struct mb86H_pcie_io window_io = {
    .read32 = window_read, .write32 = window_write,
    .lock = window_lock, .unlock = window_unlock,
};

/* DMA controller registers are board BAR2 offsets, not chip aperture
 * addresses. They never alter the secondary selector. */
int mb86H_pcie_raw_read(struct pcie_chip *c,u32 offset,u32 *value)
{
    if(!c || !c->board || offset<0x1e0000u || offset>=0x1e1000u)return -EINVAL;
    return window_read(c->board,offset,value);
}
int mb86H_pcie_raw_write(struct pcie_chip *c,u32 offset,u32 value)
{
    if(!c || !c->board || offset<0x1e0000u || offset>=0x1e1000u)return -EINVAL;
    return window_write(c->board,offset,value);
}

static int pcie_probe(struct pci_dev *pdev,const struct pci_device_id *id)
{
    struct pcie_board *b;
    bool diagnostics,retained=false;
    unsigned int i;
    int rc,bar;
    (void)id;

    rc=mb86H_pcie_diagnostics_validate();
    if(rc)return rc;
    const struct mb86H_pcie_device *profile=(const void *)id->driver_data;
    if(pdev->revision!=profile->revision)return -ENODEV;
    diagnostics=mb86H_pcie_diagnostics_requested();
    if(adopt_resident && diagnostics)return -EINVAL;
    b=kzalloc(sizeof(*b),GFP_KERNEL);
    if(!b)return -ENOMEM;
    b->pdev=pdev;
    b->profile=profile;b->chip_count=profile->chips;
    spin_lock_init(&b->window_lock);
    mutex_init(&b->control_lock);mutex_init(&b->update_lock);
    rc=pci_enable_device_mem(pdev);
    if(rc)goto free_board;
    rc=pci_request_selected_regions(pdev,BIT(0)|BIT(2),"mb86H_pcie");
    if(rc)goto disable;
    for(bar=0;bar<=2;bar+=2) {
        resource_size_t minimum=bar==0?0x8000u:MB86H_PCIE_BAR2_BYTES;
        if(!(pci_resource_flags(pdev,bar)&IORESOURCE_MEM) ||
           pci_resource_len(pdev,bar)<minimum) {
            rc=-ENODEV;goto unmap;
        }
        b->bar[bar]=pci_iomap(pdev,bar,minimum);
        if(!b->bar[bar]) {rc=-ENOMEM;goto unmap;}
    }
    b->window.io=&window_io;
    b->window.opaque=b;
    b->window.bar_bytes=MB86H_PCIE_BAR2_BYTES;
    for(i=0;i<b->chip_count;++i) {
        b->chip[i].board=b;
        b->chip[i].profile=profile;
        b->chip[i].sibling=b->chip_count==1?NULL:&b->chip[i^1u];
        b->chip[i].device=&pdev->dev;
        b->chip[i].index=i;
        b->chip[i].path=i?MB86H_PCIE_WINDOWED:MB86H_PCIE_DIRECT;
        b->chip[i].control_lock=&b->control_lock;
        mutex_init(&b->chip[i].receiver_lock);
        mb86H_session_reset(&b->chip[i].session);
    }
    b->diagnostics=(struct mb86H_pcie_diagnostics){
        .pdev=pdev,.bar0=b->bar[0],.chip=b->chip,
        .chip_count=b->chip_count,.removing=&b->removing,
    };
    if(mb86H_pcie_diagnostics_needs_master())pci_set_master(pdev);
    if(diagnostics) {
        rc=mb86H_pcie_diagnostics_run(&b->diagnostics,&retained);
        if(retained) {pci_set_drvdata(pdev,b);return 0;}
        if(rc)goto unmap;
    } else {
        pci_set_master(pdev);
        mutex_lock(&b->control_lock);
        if(adopt_resident) {
            rc=mb86H_pcie_resident_verify_readonly(&b->chip[0]);
            if(!rc && b->chip_count>1)rc=mb86H_pcie_resident_verify_readonly(&b->chip[1]);
        } else {
            rc=mb86H_pcie_boot_device(&b->chip[0]);
            if(!rc && b->chip_count>1)rc=mb86H_pcie_boot_device(&b->chip[1]);
        }
        mutex_unlock(&b->control_lock);
        if(!rc)rc=mb86H_pcie_dvb_attach(&b->chip[0]);
        if(!rc && b->profile->child_dvb) {
            int child_rc=mb86H_pcie_child_dvb_attach(&b->chip[0],&b->chip[1]);
            if(child_rc) {
                dev_warn(&pdev->dev,"XSW child DVB unavailable=%d; primary remains registered\n",
                         child_rc);
                if(b->chip[1].child_dvb)rc=child_rc;
            }
        }
        if(rc) {
            if(b->chip[0].dvb || b->chip[1].child_dvb ||
               b->chip[0].boot_upload || b->chip[1].boot_upload) {
                pci_set_drvdata(pdev,b);
                dev_err(&pdev->dev,
                    "normal DVB attach rc=%d; hardware ownership retained for recovery\n",rc);
                return 0;
            }
            goto unmap;
        }
    }
    pci_set_drvdata(pdev,b);
    rc=mb86H_pcie_diagnostics_bind(&b->diagnostics);
    if(rc) {pci_set_drvdata(pdev,NULL);goto unmap;}
    if(!diagnostics && b->chip[0].dvb && b->chip[1].child_dvb) {
        int entry=device_create_file(&pdev->dev,&dev_attr_resident_update);
        if(entry)dev_warn(&pdev->dev,"live dual resident update entry unavailable=%d\n",entry);
        else b->update_file_created=true;
    }
    if(!diagnostics && b->chip[0].dvb) {
        int entry=device_create_file(&pdev->dev,&dev_attr_stream_status);
        if(entry)dev_warn(&pdev->dev,"stream status entry unavailable=%d\n",entry);
        else b->status_file_created=true;
    }
    dev_info(&pdev->dev,"%s: %s ready\n",b->profile->name,
             diagnostics?"explicit diagnostics owner":"primary DVB owner");
    return 0;
unmap:
    pci_clear_master(pdev);
    for(bar=0;bar<=2;bar+=2)
        if(b->bar[bar])pci_iounmap(pdev,b->bar[bar]);
    pci_release_selected_regions(pdev,BIT(0)|BIT(2));
disable:
    pci_disable_device(pdev);
free_board:
    kfree(b);
    return rc;
}
static void pcie_remove(struct pci_dev *pdev)
{
    struct pcie_board *b = pci_get_drvdata(pdev);
    unsigned long flags;
    int bar;
    unsigned i;
    bool retained=false;
    if(b->status_file_created)device_remove_file(&pdev->dev,&dev_attr_stream_status);
    if(b->update_file_created)device_remove_file(&pdev->dev,&dev_attr_resident_update);
    mb86H_pcie_diagnostics_unbind(&b->diagnostics);
    if(mb86H_pcie_child_dvb_detach(&b->chip[1])) {
        pci_dev_get(pdev);
        dev_err(&pdev->dev,"PCIe remove: child RX1/FW owner retained, physical recovery required\n");
        return;
    }
    for(i=0;i<b->chip_count;++i) {
        struct pcie_chip *c=&b->chip[i];
        if(mb86H_pcie_dvb_detach(c)) {retained=true;continue;}
        if(c->capture && mb86H_pcie_capture_stop(c->capture)) {
            retained=true;
        } else if(c->receiver && mb86H_pcie_transport_ops.receive_stop(c,c->receiver)) {
            /* No callback remains, but DMA quiescence is unknown. Preserve
             * the device reference, BARs and coherent storage until physical
             * recovery; freeing a still-owned destination is unsafe. */
            retained=true;
        } else if(c->capture) {
            /* The existing receiver stop is authoritative for capture too. */
            mb86H_pcie_capture_receiver_stopped(c->capture);
        } else if (!c->receiver && c->probe_buffer) {
            kfree(c->probe_buffer);
            c->probe_buffer=NULL;
        }
        if(c->sniff_role2 && mb86H_pcie_sniff_retained_stop(c))
            retained=true;
        if(c->boot_upload)retained=true;
    }
    if(retained) {
        pci_dev_get(pdev);
        dev_err(&pdev->dev,"PCIe remove: DMA stop unconfirmed; resources retained, physical recovery required\n");
        return;
    }
    for(i=0;i<b->chip_count;++i) if(b->chip[i].capture) {
        mb86H_pcie_capture_cleanup(b->chip[i].capture);b->chip[i].capture=NULL;
    }
    pci_clear_master(pdev);
    spin_lock_irqsave(&b->window_lock, flags);
    b->removing = true;
    spin_unlock_irqrestore(&b->window_lock, flags);
    pci_set_drvdata(pdev, NULL);
    for (bar = 0; bar <= 2; bar += 2) pci_iounmap(pdev, b->bar[bar]);
    pci_release_selected_regions(pdev, BIT(0) | BIT(2));
    pci_disable_device(pdev);
    kfree(b);
}

static int pcie_pm_restore_awake(struct pcie_board *b)
{
    int rc;

    rc=pci_set_power_state(b->pdev,PCI_D0);
    if(rc)return rc;
    pci_restore_state(b->pdev);
    rc=pci_enable_device_mem(b->pdev);
    if(rc)return rc;
    pci_set_master(b->pdev);
    return 0;
}

static int pcie_suspend(struct device *device)
{
    struct pci_dev *pdev=to_pci_dev(device);
    struct pcie_board *b=pci_get_drvdata(pdev);
    pci_power_t target;
    int rc,recover;

    if(!b || b->removing)return -ENODEV;
    if(b->chip[1].child_dvb)return -EOPNOTSUPP;
    if(!b->chip[0].dvb)return -EOPNOTSUPP;
    rc=mb86H_pcie_dvb_suspend(&b->chip[0]);
    if(rc)return rc;
    rc=pci_save_state(pdev);
    if(rc)goto recover_dvb;
    pci_clear_master(pdev);
    pci_disable_device(pdev);
    target=pci_choose_state(pdev,PMSG_SUSPEND);
    rc=pci_set_power_state(pdev,target);
    if(rc)goto recover_pci;
    b->pm_suspended=true;
    dev_info(device,"PCIe PM suspended after clean resident shutdown state=D%d\n",target);
    return 0;
recover_pci:
    recover=pcie_pm_restore_awake(b);
    if(recover)return recover;
recover_dvb:
    recover=mb86H_pcie_dvb_resume(&b->chip[0]);
    return recover?recover:rc;
}

static int pcie_resume(struct device *device)
{
    struct pci_dev *pdev=to_pci_dev(device);
    struct pcie_board *b=pci_get_drvdata(pdev);
    int rc;

    if(!b || b->removing)return -ENODEV;
    if(!b->pm_suspended)return -EINVAL;
    rc=pcie_pm_restore_awake(b);
    if(rc)return rc;
    b->pm_suspended=false;
    rc=mb86H_pcie_dvb_resume(&b->chip[0]);
    if(rc) {
        /* No RX was admitted. Remove bus-master permission while the resident
         * identity or initialization failure remains fenced for inspection. */
        pci_clear_master(pdev);
        return rc;
    }
    return 0;
}

static int pcie_hibernate_unsupported(struct device *device)
{
    dev_warn(device,"PCIe hibernation refused: resident retention/reset boundary is unverified\n");
    return -EOPNOTSUPP;
}

static const struct dev_pm_ops pcie_pm_ops={
    .suspend=pcie_suspend,.resume=pcie_resume,
    .freeze=pcie_hibernate_unsupported,
    .poweroff=pcie_hibernate_unsupported,
    .restore=pcie_hibernate_unsupported,
};
static const struct pci_device_id pcie_ids[] = {
    { PCI_DEVICE_SUB(GV_MVP_XSW_VENDOR, GV_MVP_XSW_DEVICE,
                     GV_MVP_XSW_SUBVENDOR, GV_MVP_XSW_SUBDEVICE),
      .driver_data=(kernel_ulong_t)&gv_mvp_xsw_pcie },
    { PCI_DEVICE_SUB(GV_MVP_XS_VENDOR, GV_MVP_XS_DEVICE,
                     GV_MVP_XS_SUBVENDOR, GV_MVP_XS_SUBDEVICE),
      .driver_data=(kernel_ulong_t)&gv_mvp_xs_pcie },
    { PCI_DEVICE_SUB(GV_MVP_XS_VENDOR, GV_MVP_XS_DEVICE,
                     GV_MVP_XS_SUBVENDOR, GV_MVP_XS_SUBDEVICE_MVP),
      .driver_data=(kernel_ulong_t)&gv_mvp_xs_original_pcie },
    { }
};
MODULE_DEVICE_TABLE(pci, pcie_ids);
static struct pci_driver pcie_driver = {
    .name = "mb86H_pcie", .id_table = pcie_ids,
    .probe = pcie_probe, .remove = pcie_remove,
    .driver.pm = &pcie_pm_ops,
};
module_pci_driver(pcie_driver);
MODULE_DESCRIPTION("mb86H PCIe primary DVB and explicit diagnostics");
MODULE_LICENSE("GPL");
