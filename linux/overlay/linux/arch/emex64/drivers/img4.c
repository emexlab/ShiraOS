/* SPDX-License-Identifier: GPL-2.0 */

#include <linux/init.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/io.h>
#include <linux/capability.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/iopoll.h>
#include <linux/unaligned.h>
#include <linux/sched.h>
#include <uapi/linux/emex64_img4.h>
#include <asm/ebootinfo.h>
#include <asm/emex64.h>

#define NVRAM_PHYS                   (EMEX64_MMIO_PHYS + 11 * EMEX64_MMIO_PAGE)

#define NVRAM_BYTES                  0x10000

#define NVRAM_REG_NONCE_CTRL         0x10008
#define NVRAM_REG_AP_NONCE           0x10010
#define NVRAM_REG_BOOT_NONCE         0x10030
#define NVRAM_REG_AP_NONCE_GENERATOR 0x10050

#define NVRAM_NONCE_GENERATE         1
#define NVRAM_NONCE_COMMIT           2
#define NVRAM_NONCE_BYTES            32

static u8 boot_digest[EMEX64_IM4M_DIGEST_SIZE] __ro_after_init;
static u8 install_digest[EMEX64_IM4M_DIGEST_SIZE] __ro_after_init;
static u64 ecid __ro_after_init;
static struct emex64_img4_device img4_device __ro_after_init;
static bool install_environment __ro_after_init;
static DEFINE_MUTEX(nonce_commit_lock);
static bool nonce_committed;

static int emex64_get_apnonce(struct emex64_apnonce *nonce,
                              bool generate)
{
    void __iomem *regs;
    u64 value;
    int i, j;
    int ret = 0;

    regs = ioremap(NVRAM_PHYS + NVRAM_REG_NONCE_CTRL, 8 + NVRAM_NONCE_BYTES);
    if(!regs)
    {
        return -ENOMEM;
    }

    mutex_lock(&nonce_commit_lock);
    if(generate)
    {
        writeq(NVRAM_NONCE_GENERATE, regs);
        if(readq(regs))
        {
            ret = -EIO;
            goto out;
        }
    }

    for(i = 0; i < NVRAM_NONCE_BYTES; i += 8)
    {
        value = readq(regs + 8 + i);
        for(j = 0; j < 8; j++)
        {
            nonce->bytes[i + j] = (u8)(value >> (8 * j));
        }
    }

out:
    mutex_unlock(&nonce_commit_lock);
    iounmap(regs);
    return ret;
}

static int emex64_get_bootnonce(struct emex64_apnonce *nonce)
{
    void __iomem *regs = ioremap(NVRAM_PHYS + NVRAM_REG_BOOT_NONCE, NVRAM_NONCE_BYTES);
    if(!regs)
    {
        return -ENOMEM;
    }

    for(int i = 0; i < NVRAM_NONCE_BYTES; i += 8)
    {
        u64 value = readq(regs + i);
        for(int j = 0; j < 8; j++)
        {
            nonce->bytes[i + j] = (u8)(value >> (8 * j));
        }
    }

    iounmap(regs);
    return 0;
}

static ssize_t apnonce_read(struct file *file,
                            char __user *buf,
                            size_t count,
                            loff_t *pos)
{
    struct emex64_apnonce nonce;
    int ret;

    ret = emex64_get_apnonce(&nonce, false);
    if(ret)
    {
        return ret;
    }

    return simple_read_from_buffer(buf, count, pos, nonce.bytes, sizeof(nonce.bytes));
}

static ssize_t bootnonce_read(struct file *file,
                              char __user *buf,
                              size_t count,
                              loff_t *pos)
{
    struct emex64_apnonce nonce;
    int ret = emex64_get_bootnonce(&nonce);
    if(ret)
    {
        return ret;
    }

    return simple_read_from_buffer(buf, count, pos, nonce.bytes, sizeof(nonce.bytes));
}

static long apnonce_ioctl(struct file *file,
                          unsigned int cmd,
                          unsigned long arg)
{
    struct emex64_apnonce nonce;
    int ret;

    if(cmd != EMEX64_APNONCE_GENERATE)
    {
        return -ENOTTY;
    }

    if(!capable(CAP_SYS_ADMIN))
    {
        return -EPERM;
    }

    if(install_environment)
    {
        return -EPERM;
    }

    ret = emex64_get_apnonce(&nonce, true);
    if(ret)
    {
        return ret;
    }

    return copy_to_user((void __user *)arg, &nonce, sizeof(nonce)) ? -EFAULT : 0;
}

static ssize_t apngen_read(struct file *file,
                           char __user *buf,
                           size_t count,
                           loff_t *pos)
{
    void __iomem *reg;
    __le64 generator;

    reg = ioremap(NVRAM_PHYS + NVRAM_REG_AP_NONCE_GENERATOR, 8);
    if(!reg)
    {
        return -ENOMEM;
    }

    generator = cpu_to_le64(readq(reg));
    iounmap(reg);

    return simple_read_from_buffer(buf, count, pos, &generator, sizeof(generator));
}

static int emex64_commit_boot_nonce(void)
{
    void __iomem *ctrl;
    u64 status;

    ctrl = ioremap(NVRAM_PHYS + NVRAM_REG_NONCE_CTRL, 8);
    if(!ctrl)
    {
        return -ENOMEM;
    }

    writeq(NVRAM_NONCE_COMMIT, ctrl);
    status = readq(ctrl);

    iounmap(ctrl);
    return status ? -EIO : 0;
}

static ssize_t boot_read(struct file *file, char __user *buf, size_t count, loff_t *pos)
{
    return simple_read_from_buffer(buf, count, pos, boot_digest, sizeof(boot_digest));
}

static ssize_t install_read(struct file *file, char __user *buf, size_t count, loff_t *pos)
{
    return simple_read_from_buffer(buf, count, pos, install_digest, sizeof(install_digest));
}

static ssize_t ecid_read(struct file *file, char __user *buf, size_t count, loff_t *pos)
{
    return simple_read_from_buffer(buf, count, pos, &ecid, sizeof(ecid));
}

static long img4_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
    if(cmd != EMEX64_IM4M_GET_DEVICE)
    {
        return -ENOTTY;
    }
    return copy_to_user((void __user *)arg, &img4_device, sizeof(img4_device)) ? -EFAULT : 0;
}

static long install_ioctl(struct file *file,
                          unsigned int cmd,
                          unsigned long arg)
{
    if(cmd != EMEX64_IM4M_COMMIT_NONCE)
    {
        return img4_ioctl(file, cmd, arg);
    }

    if(!capable(CAP_SYS_ADMIN))
    {
        return -EPERM;
    }

    mutex_lock(&nonce_commit_lock);

    int ret;
    if(nonce_committed)
    {
        ret = -EALREADY;
        goto out;
    }

    ret = emex64_commit_boot_nonce();
    if(!ret)
    {
        nonce_committed = true;
        pr_info("emex64-img4: BootNonce committed\n");
    }

out:
    mutex_unlock(&nonce_commit_lock);
    return ret;
}

static const struct file_operations boot_fops = {
    .owner = THIS_MODULE,
    .read = boot_read,
    .unlocked_ioctl = img4_ioctl,
};

static const struct file_operations install_fops = {
    .owner = THIS_MODULE,
    .read = install_read,
    .unlocked_ioctl = install_ioctl,
};

static const struct file_operations ecid_fops = {
    .owner = THIS_MODULE,
    .read = ecid_read,
    .unlocked_ioctl = img4_ioctl,
};

/*
 * new silly /dev devices >~<
 *
 * but they are now 0400, since
 * normal users shouldn't be able to
 * read these kind of informations.
 */
static struct miscdevice boot_misc = {
    .minor = MISC_DYNAMIC_MINOR,
    .name = "im4m",
    .fops = &boot_fops,
    .mode = 0400,
};

static struct miscdevice install_misc = {
    .minor = MISC_DYNAMIC_MINOR,
    .name = "install-im4m",
    .fops = &install_fops,
    .mode = 0400,
};

static struct miscdevice ecid_misc = {
    .minor = MISC_DYNAMIC_MINOR,
    .name = "ecid",
    .fops = &ecid_fops,
    .mode = 0400,
};

static const struct file_operations apnonce_fops = {
    .owner = THIS_MODULE,
    .read = apnonce_read,
    .unlocked_ioctl = apnonce_ioctl,
};

static const struct file_operations bootnonce_fops = {
    .owner = THIS_MODULE,
    .read = bootnonce_read,
    .unlocked_ioctl = img4_ioctl,
};

static const struct file_operations apngen_fops = {
    .owner = THIS_MODULE,
    .read = apngen_read,
};

static struct miscdevice apnonce_misc = {
    .minor = MISC_DYNAMIC_MINOR,
    .name = "apnonce",
    .fops = &apnonce_fops,
    .mode = 0400,
};

static struct miscdevice bootnonce_misc = {
    .minor = MISC_DYNAMIC_MINOR,
    .name = "bootnonce",
    .fops = &bootnonce_fops,
    .mode = 0400,
};

static struct miscdevice apngen_misc = {
    .minor = MISC_DYNAMIC_MINOR,
    .name = "apngen",
    .fops = &apngen_fops,
    .mode = 0400,
};

static DEFINE_MUTEX(nvram_lock);

static loff_t nvram_llseek(struct file *file, loff_t offset, int whence)
{
    return fixed_size_llseek(file, offset, whence, NVRAM_BYTES);
}

static ssize_t nvram_read(struct file *file, char __user *buf,
                          size_t count, loff_t *pos)
{
    void __iomem *regs;
    u8 *data;
    size_t done = 0;
    ssize_t ret;

    if(!capable(CAP_SYS_RAWIO))
    {
        return -EPERM;
    }

    if(*pos < 0 || *pos > NVRAM_BYTES)
    {
        return -EINVAL;
    }

    if(count > NVRAM_BYTES - (size_t)*pos)
    {
        count = NVRAM_BYTES - (size_t)*pos;
    }

    if(!count)
    {
        return 0;
    }

    data = kmalloc(count, GFP_KERNEL);
    if(!data)
    {
        return -ENOMEM;
    }

    regs = ioremap(NVRAM_PHYS, NVRAM_BYTES);
    if(!regs)
    {
        kfree(data);
        return -ENOMEM;
    }

    mutex_lock(&nvram_lock);

    while(done < count)
    {
        size_t offset = (size_t)*pos + done;
        size_t aligned = offset & ~(size_t)7;
        size_t skip = offset & 7;
        size_t n = count - done;
        u64 word = readq(regs + aligned);
        size_t j;

        if(n > 8 - skip)
        {
            n = 8 - skip;
        }

        for(j = 0; j < n; j++)
        {
            data[done + j] = (u8)(word >> (8 * (skip + j)));
        }

        done += n;
    }

    mutex_unlock(&nvram_lock);
    iounmap(regs);

    if(copy_to_user(buf, data, count))
    {
        ret = -EFAULT;
    }
    else
    {
        *pos += count;
        ret = count;
    }

    kfree(data);
    return ret;
}

static ssize_t nvram_write(struct file *file, const char __user *buf,
                           size_t count, loff_t *pos)
{
    void __iomem *regs;
    u8 *data;
    size_t done = 0;
    ssize_t ret;

    if(!capable(CAP_SYS_RAWIO))
    {
        return -EPERM;
    }

    if(*pos < 0 || *pos > NVRAM_BYTES)
    {
        return -EINVAL;
    }

    if(!count)
    {
        return 0;
    }

    /* Reject the entire request rather than writing past the boundary. */
    if(count > NVRAM_BYTES - (size_t)*pos)
    {
        return -ENOSPC;
    }

    /* Copy all userspace bytes before changing persistent storage. */
    data = memdup_user(buf, count);
    if(IS_ERR(data))
    {
        return PTR_ERR(data);
    }

    regs = ioremap(NVRAM_PHYS, NVRAM_BYTES);
    if(!regs)
    {
        kfree(data);
        return -ENOMEM;
    }

    mutex_lock(&nvram_lock);
    ret = -EIO;

    while(done < count)
    {
        size_t offset = (size_t)*pos + done;
        size_t aligned = offset & ~(size_t)7;
        size_t skip = offset & 7;
        size_t n = count - done;
        u64 old = readq(regs + aligned);
        u64 word = old;
        size_t j;

        if(n > 8 - skip)
        {
            n = 8 - skip;
        }

        /* Preserve neighboring bytes for unaligned writes. */
        for(j = 0; j < n; j++)
        {
            unsigned int shift = 8 * (skip + j);

            word &= ~(0xffULL << shift);
            word |= (u64)data[done + j] << shift;
        }

        if(word != old)
        {
            writeq(word, regs + aligned);

            if(readq(regs + aligned) != word)
            {
                goto out;
            }
        }

        done += n;
    }

    *pos += count;
    ret = count;

out:
    mutex_unlock(&nvram_lock);
    iounmap(regs);
    kfree(data);
    return ret;
}

static const struct file_operations nvram_fops = {
    .owner = THIS_MODULE,
    .read = nvram_read,
    .write = nvram_write,
    .llseek = nvram_llseek,
};

static struct miscdevice nvram_misc = {
    .minor = MISC_DYNAMIC_MINOR,
    .name = "nvram",
    .fops = &nvram_fops,
    .mode = 0600,
};

#define LLBF_PHYS                   (EMEX64_MMIO_PHYS + 35 * EMEX64_MMIO_PAGE)
#define LLBF_FLASH_BYTES            0x100000UL
#define LLBF_ERASE_BYTES            0x1000UL

#define LLBF_REG_CTRL               0x00
#define LLBF_REG_STATUS             0x08
#define LLBF_REG_CAPACITY           0x10
#define LLBF_REG_OFFSET             0x18
#define LLBF_REG_DATA               0x20
#define LLBF_REG_ERASE_SIZE         0x28
#define LLBF_REG_DMA_ADDR           0x30
#define LLBF_REG_ERROR              0x38

#define LLBF_CTRL_ERASE             (1ULL << 0)
#define LLBF_CTRL_FLUSH             (1ULL << 2)
#define LLBF_CTRL_CLEAR_ERROR       (1ULL << 3)

#define LLBF_STATUS_READY           (1ULL << 0)
#define LLBF_STATUS_BUSY            (1ULL << 1)
#define LLBF_STATUS_ERROR           (1ULL << 2)
#define LLBF_STATUS_LOCKED          (1ULL << 3)

static DEFINE_MUTEX(llbf_lock);

static int llbf_wait(void __iomem *regs)
{
    u64 status;
    int ret = readq_poll_timeout(regs + LLBF_REG_STATUS, status, (status & LLBF_STATUS_ERROR) || ((status & LLBF_STATUS_READY) && !(status & LLBF_STATUS_BUSY)), 10, 1000000);
    if(ret)
    {
        pr_err("emex64-llbf: controller timeout (status=0x%llx)\n", (unsigned long long)status);
        return ret;
    }

    if(status & LLBF_STATUS_ERROR)
    {
        pr_err("emex64-llbf: controller error=0x%llx\n", (unsigned long long)readq(regs + LLBF_REG_ERROR));
        return -EIO;
    }

    return 0;
}

static int llbf_command(void __iomem *regs, u64 command)
{
    writeq(command, regs + LLBF_REG_CTRL);
    return llbf_wait(regs);
}

static int llbf_open(struct inode *inode, struct file *file)
{
    if(!install_environment || !capable(CAP_SYS_RAWIO))
    {
        return -EPERM;
    }

    if(!(file->f_mode & FMODE_WRITE))
    {
        return -EACCES;
    }

    return nonseekable_open(inode, file);
}

static ssize_t llbf_write(struct file *file, const char __user *buf, size_t count, loff_t *pos)
{
    void __iomem *regs;
    u8 *data;
    u64 status;
    size_t offset;
    ssize_t ret;

    if(!install_environment || !capable(CAP_SYS_RAWIO))
    {
        return -EPERM;
    }

    if(!count)
    {
        return 0;
    }

    if(count > LLBF_FLASH_BYTES)
    {
        return -EFBIG;
    }

    data = kvmalloc(LLBF_FLASH_BYTES, GFP_KERNEL);
    if(!data)
    {
        return -ENOMEM;
    }

    memset(data, 0xff, LLBF_FLASH_BYTES);
    if(copy_from_user(data, buf, count))
    {
        ret = -EFAULT;
        goto free_data;
    }

    if(mutex_lock_interruptible(&llbf_lock))
    {
        ret = -ERESTARTSYS;
        goto free_data;
    }

    if(*pos != 0)
    {
        ret = -EINVAL;
        goto unlock;
    }

    regs = ioremap(LLBF_PHYS, EMEX64_MMIO_PAGE);
    if(!regs)
    {
        ret = -ENOMEM;
        goto unlock;
    }

    if(readq(regs + LLBF_REG_CAPACITY) != LLBF_FLASH_BYTES ||
       readq(regs + LLBF_REG_ERASE_SIZE) != LLBF_ERASE_BYTES)
    {
        ret = -ENODEV;
        goto unmap;
    }

    status = readq(regs + LLBF_REG_STATUS);
    if(status & LLBF_STATUS_LOCKED)
    {
        ret = -EROFS;
        goto unmap;
    }
    if(status & LLBF_STATUS_BUSY)
    {
        ret = -EBUSY;
        goto unmap;
    }

    ret = llbf_command(regs, LLBF_CTRL_CLEAR_ERROR);
    if(ret)
    {
        goto unmap;
    }

    pr_info("emex64-llbf: erasing flash\n");
    for(offset = 0; offset < LLBF_FLASH_BYTES; offset += LLBF_ERASE_BYTES)
    {
        writeq(offset, regs + LLBF_REG_OFFSET);
        ret = llbf_command(regs, LLBF_CTRL_ERASE);
        if(ret)
        {
            goto unmap;
        }
        cond_resched();
    }

    pr_info("emex64-llbf: programming %zu bytes\n", count);
    writeq(0, regs + LLBF_REG_OFFSET);
    for(offset = 0; offset < ALIGN(count, 8); offset += 8)
    {
        writeq(get_unaligned_le64(data + offset), regs + LLBF_REG_DATA);
        if((offset & (LLBF_ERASE_BYTES - 1)) == LLBF_ERASE_BYTES - 8)
        {
            ret = llbf_wait(regs);
            if(ret)
            {
                goto unmap;
            }
            cond_resched();
        }
    }

    ret = llbf_wait(regs);
    if(ret)
    {
        goto unmap;
    }

    ret = llbf_command(regs, LLBF_CTRL_FLUSH);
    if(ret)
    {
        goto unmap;
    }

    pr_info("emex64-llbf: verifying flash\n");
    writeq(0, regs + LLBF_REG_OFFSET);
    for(offset = 0; offset < LLBF_FLASH_BYTES; offset += 8)
    {
        u64 word = readq(regs + LLBF_REG_DATA);

        if(word != get_unaligned_le64(data + offset))
        {
            ret = llbf_wait(regs);
            if(!ret)
            {
                pr_err("emex64-llbf: readback mismatch at 0x%zx\n", offset);
                ret = -EIO;
            }
            goto unmap;
        }

        if((offset & (LLBF_ERASE_BYTES - 1)) == LLBF_ERASE_BYTES - 8)
        {
            ret = llbf_wait(regs);
            if(ret)
            {
                goto unmap;
            }
            cond_resched();
        }
    }

    *pos += count;
    ret = count;
    pr_info("emex64-llbf: firmware installed successfully\n");

unmap:
    iounmap(regs);
unlock:
    mutex_unlock(&llbf_lock);
free_data:
    kvfree(data);
    return ret;
}

static const struct file_operations llbf_fops = {
    .owner = THIS_MODULE,
    .open = llbf_open,
    .write = llbf_write,
};

static struct miscdevice llbf_misc = {
    .minor = MISC_DYNAMIC_MINOR,
    .name = "llbf",
    .fops = &llbf_fops,
    .mode = 0200,
};

static int __init emex64_img4_init(void)
{
    const struct eboot_info *ei = &emex64_eboot_info;
    u64 flags;
    int ret;

    if(ei->magic != EBOOT_INFO_MAGIC || ei->version < 2)
    {
        return 0;
    }

    flags = ei->im4m_flags;
    install_environment = !!(flags & EBOOT_IM4M_INSTALL);

    if(!(flags & EBOOT_IM4M_CURRENT))
    {
        return 0;
    }

    memcpy(boot_digest, ei->im4m_digest, sizeof(boot_digest));

    if(!memchr_inv(boot_digest, 0, sizeof(boot_digest)))
    {
        return -EINVAL;
    }

    img4_device.ecid = ei->img4_ecid;
    img4_device.epoch = ei->img4_epoch;
    img4_device.chip = ei->img4_chip;
    img4_device.board = ei->img4_board;

    memcpy(img4_device.nonce_hash, ei->img4_nonce_hash, sizeof(img4_device.nonce_hash));

    if(!img4_device.ecid)
    {
        return -EINVAL;
    }

    if(flags & EBOOT_IM4M_INSTALL)
    {
        memcpy(install_digest, ei->install_im4m_digest, sizeof(install_digest));
        if(!memchr_inv(install_digest, 0, sizeof(install_digest)))
        {
            return -EINVAL;
        }
    }

    ret = misc_register(&boot_misc);
    if(ret)
    {
        return ret;
    }

    if(flags & EBOOT_IM4M_INSTALL)
    {
        ret = misc_register(&install_misc);
        if(ret)
        {
            goto deregister_boot;
        }
    }

    ecid = img4_device.ecid;

    ret = misc_register(&ecid_misc);
    if(ret)
    {
        goto deregister_install;
    }

    pr_info("emex64-img4: authenticated boot manifest handoff available\n");

    ret = misc_register(&apnonce_misc);
    if(ret)
    {
        goto deregister_ecid;
    }

    ret = misc_register(&apngen_misc);
    if(ret)
    {
        goto deregister_apnonce;
    }

    ret = misc_register(&nvram_misc);
    if(ret)
    {
        goto deregister_apngen;
    }

    ret = misc_register(&bootnonce_misc);
    if(ret)
    {
        goto deregister_nvram;
    }

    if(install_environment)
    {
        ret = misc_register(&llbf_misc);
        if(ret)
        {
            goto deregister_bootnonce;
        }
        pr_info("emex64-llbf: restore firmware programming available\n");
    }

    return ret;

deregister_bootnonce:
    misc_deregister(&bootnonce_misc);
deregister_nvram:
    misc_deregister(&nvram_misc);
deregister_apngen:
    misc_deregister(&apngen_misc);
deregister_apnonce:
    misc_deregister(&apnonce_misc);
deregister_ecid:
    misc_deregister(&ecid_misc);
deregister_install:
    if(flags & EBOOT_IM4M_INSTALL)
    {
        misc_deregister(&install_misc);
    }
deregister_boot:
    misc_deregister(&boot_misc);
    return ret;
}

late_initcall(emex64_img4_init);
