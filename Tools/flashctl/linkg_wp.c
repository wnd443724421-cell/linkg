// SPDX-License-Identifier: GPL-2.0
/**
 * @file linkg_wp.c
 * @brief LinkG T113 板 W25Q256JV 写保护诊断与持久解除工具
 * @author LinkG
 * @version 2.0.0
 * @date 2026-12-15
 */

#define pr_fmt(fmt) "linkg_wp: " fmt

#include <linux/delay.h>
#include <linux/device.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/mtd/spi-nor.h>
#include <linux/slab.h>
#include <linux/spi/spi.h>
#include <linux/spi/spi-mem.h>
#include <linux/string.h>

/****************************** 模块常量 ******************************/

#define FLASH_DEVICE        "spi0.0"        // LinkG 板载启动 Flash
#define FLASH_CAPACITY      (32U << 20)     // 32 MiB
#define FLASH_READ_SR2      0x35U           // Winbond 状态寄存器 2
#define FLASH_READ_SR3      0x15U           // Winbond 状态寄存器 3
#define FLASH_BP_MASK       GENMASK(5, 2)   // W25Q256JV 的 BP3 至 BP0
#define FLASH_CMP           BIT(6)          // SR2 的范围反转位
#define FLASH_WPS           BIT(2)          // SR3 的独立块保护选择位
#define FLASH_MODEL         "W25Q256JVEIQ"  // 由维护人员核对实际物料
#define FLASH_WRITE_MS      200U            // 等待状态寄存器写入完成的上限

/****************************** 全局上下文 ******************************/

static char action[24]  = "status"; // 无参数加载时仅诊断
static char confirm[24] = "";       // 持久解锁需要显式确认型号

module_param_string(action, action, sizeof(action), 0400);
module_param_string(confirm, confirm, sizeof(confirm), 0400);
MODULE_PARM_DESC(action, "status (default) or unlock-persistent");
MODULE_PARM_DESC(confirm, "Required for unlock-persistent: " FLASH_MODEL);

/****************************** 内部辅助 ******************************/

/**
 * @brief 仅允许诊断或明确指定型号的持久解锁，错误参数在访问总线前拒绝。
 */
static int flash_check_args(void)
{
    if (!strcmp(action, "status") && !confirm[0])
    {
        return 0;
    }
    if (!strcmp(action, "unlock-persistent") && !strcmp(confirm, FLASH_MODEL))
    {
        return 0;
    }

    pr_err("use action=status or action=unlock-persistent confirm=%s; no write\n", FLASH_MODEL);
    return -EINVAL;
}

/**
 * @brief 解释 W25Q256JV 的范围保护。独立块模式无法仅凭 BP 判断保护范围。
 */
static const char *flash_protection(const u8 sr[3])
{
    u8 bp = (sr[0] & FLASH_BP_MASK) >> 2;

    if (sr[2] & FLASH_WPS)
    {
        return "INDIVIDUAL";
    }
    if (bp == 0)
    {
        return (sr[1] & FLASH_CMP) ? "FULL" : "NONE";
    }
    if (bp >= 10)
    {
        return (sr[1] & FLASH_CMP) ? "NONE" : "FULL";
    }
    return "PARTIAL";
}

/**
 * @brief 输出原始读数和解码结果，显示状态与是否允许写入分别判断。
 */
static void flash_report(const char *phase, const u8 sr[3])
{
    pr_info("%s JEDEC=EF4019 SR1=%02X SR2=%02X SR3=%02X\n", phase, sr[0], sr[1], sr[2]);
    pr_info("BP=%X CMP=%u WPS=%u SRP=%u SRL=%u protection=%s\n",
            (unsigned int)((sr[0] & FLASH_BP_MASK) >> 2), !!(sr[1] & FLASH_CMP),
            !!(sr[2] & FLASH_WPS), !!(sr[0] & BIT(7)), !!(sr[1] & BIT(0)), flash_protection(sr));
}

/**
 * @brief 用现有 SPI MEM 实例读取寄存器，传输缓冲区由调用方分配。
 */
static int flash_read(struct spi_mem *mem, u8 *buf, u8 cmd, unsigned int size)
{
    struct spi_mem_op op = SPI_MEM_OP(SPI_MEM_OP_CMD(cmd, 1), SPI_MEM_OP_NO_ADDR,
                                      SPI_MEM_OP_NO_DUMMY, SPI_MEM_OP_DATA_IN(size, buf, 1));

    memset(buf, 0xff, size);
    return spi_mem_exec_op(mem, &op);
}

/**
 * @brief 读取芯片 ID 和三个状态字节，只识别指定型号。
 */
static int flash_snapshot(struct spi_mem *mem, u8 *buf, u8 sr[3])
{
    static const u8 commands[] = { SPINOR_OP_RDSR, FLASH_READ_SR2, FLASH_READ_SR3 };
    unsigned int i;
    int          ret;

    ret = flash_read(mem, buf, SPINOR_OP_RDID, 3);
    if (ret)
    {
        return ret;
    }
    if (buf[0] != 0xef || buf[1] != 0x40 || buf[2] != 0x19)
    {
        pr_err("unsupported JEDEC=%3phN\n", buf);
        return -ENODEV;
    }

    for (i = 0; i < ARRAY_SIZE(commands); i++)
    {
        ret = flash_read(mem, buf, commands[i], 1);
        if (ret)
        {
            return ret;
        }
        sr[i] = buf[0];
    }
    return 0;
}

/**
 * @brief 有界等待写周期结束，期间禁止其他 NOR 请求插入。
 */
static int flash_wait_ready(struct spi_mem *mem, u8 *buf)
{
    unsigned long deadline = jiffies + msecs_to_jiffies(FLASH_WRITE_MS);
    int           ret;

    do
    {
        usleep_range(1000, 2000);
        ret = flash_read(mem, buf, SPINOR_OP_RDSR, 1);
        if (ret || !(buf[0] & SR_WIP))
        {
            return ret;
        }
    } while (time_before(jiffies, deadline));

    return -ETIMEDOUT;
}

/**
 * @brief 在同一把 NOR 锁内确认写使能，只发送一个 SR1 数据字节，不重试写入。
 */
static int flash_write_sr1(struct spi_mem *mem, u8 *buf, u8 before)
{
    struct spi_mem_op enable  = SPI_MEM_OP(SPI_MEM_OP_CMD(SPINOR_OP_WREN, 1), SPI_MEM_OP_NO_ADDR,
                                           SPI_MEM_OP_NO_DUMMY, SPI_MEM_OP_NO_DATA);
    struct spi_mem_op disable = SPI_MEM_OP(SPI_MEM_OP_CMD(SPINOR_OP_WRDI, 1), SPI_MEM_OP_NO_ADDR,
                                           SPI_MEM_OP_NO_DUMMY, SPI_MEM_OP_NO_DATA);
    struct spi_mem_op write   = SPI_MEM_OP(SPI_MEM_OP_CMD(SPINOR_OP_WRSR, 1), SPI_MEM_OP_NO_ADDR,
                                           SPI_MEM_OP_NO_DUMMY, SPI_MEM_OP_DATA_OUT(1, buf, 1));
    int ret;
    int wait_ret;
    int disable_ret;

    ret = spi_mem_exec_op(mem, &enable);
    if (ret)
    {
        goto disable_write;
    }

    ret = flash_read(mem, buf, SPINOR_OP_RDSR, 1);
    if (ret)
    {
        goto disable_write;
    }
    if (buf[0] != (before | SR_WEL))
    {
        pr_err("unexpected SR1 after WREN=%02x\n", buf[0]);
        ret = -EACCES;
        goto disable_write;
    }

    buf[0] = before & ~FLASH_BP_MASK;
    ret = spi_mem_exec_op(mem, &write);
    // 传输报错时，芯片也可能已经收到指令。等待就绪后再退出。
    wait_ret = flash_wait_ready(mem, buf);
    if (!ret)
    {
        ret = wait_ret;
    }

disable_write:
    disable_ret = spi_mem_exec_op(mem, &disable);
    if (disable_ret)
    {
        pr_err("WRDI failed rc=%d\n", disable_ret);
    }
    return ret ? ret : disable_ret;
}

/**
 * @brief 每次加载都重新读取三次芯片 ID 和状态，未取得稳定结果时拒绝处理。
 */
static int flash_read_stable(struct spi_mem *mem, u8 *buf, u8 sr[3])
{
    u8           next[3];
    unsigned int i;
    int          ret;

    for (i = 0; i < 3; i++)
    {
        ret = flash_snapshot(mem, buf, next);
        if (ret)
        {
            return ret;
        }
        if ((next[0] & SR_WIP) || (i && memcmp(sr, next, sizeof(next))))
        {
            pr_err("busy or inconsistent status\n");
            return -EBUSY;
        }
        memcpy(sr, next, sizeof(next));
    }
    return 0;
}

/**
 * @brief 先诊断，再决定是否清除已知故障的 BP 位。两种操作共用检查流程。
 */
static int flash_run(struct spi_mem *mem, u8 *buf)
{
    u8   before[3];
    u8   after[3];
    bool eligible;
    int  ret;

    ret = flash_read_stable(mem, buf, before);
    if (ret)
    {
        return ret;
    }

    flash_report("before", before);
    eligible = before[0] == 0xfc && before[1] == 0x02 && before[2] == 0x61;
    if (!strcmp(action, "status"))
    {
        pr_info("status only, eligible=%s, no write\n", eligible ? "yes" : "no");
        return 0;
    }

    if (before[0] & SR_WEL)
    {
        pr_err("write enable already set, no write\n");
        return -EBUSY;
    }
    if (!(before[0] & FLASH_BP_MASK) && !(before[1] & FLASH_CMP) && !(before[2] & FLASH_WPS))
    {
        pr_info("already unprotected, no write\n");
        return 0;
    }
    if (!eligible)
    {
        pr_err("expected FC 02 61, no write\n");
        return -EOPNOTSUPP;
    }

    ret = flash_write_sr1(mem, buf, before[0]);
    if (ret)
    {
        pr_err("write cycle failed, recheck status before any further action\n");
        return ret;
    }
    ret = flash_read_stable(mem, buf, after);
    if (ret)
    {
        return ret;
    }
    flash_report("after", after);
    if (after[0] != (before[0] & ~FLASH_BP_MASK) || after[1] != before[1] || after[2] != before[2])
    {
        pr_err("status verification failed, stop and check WP#\n");
        return -EIO;
    }
    pr_info("BP cleared, SR1/SR2/SR3 verified\n");
    return 0;
}

/****************************** 生命周期 ******************************/

/**
 * @brief 加载时只执行一次，与当前驱动共享设备引用和访问锁，不接管总线。
 */
static int __init linkg_wp_init(void)
{
    struct device  *dev;
    struct spi_mem *mem;
    struct spi_nor *nor;
    u8             *buf;
    int             ret;

    ret = flash_check_args();
    if (ret)
    {
        return ret;
    }

    pr_info("action=%s\n", action);
    buf = kmalloc(16, GFP_KERNEL);
    if (!buf)
    {
        return -ENOMEM;
    }

    // 设备引用由本函数在退出前归还，设备锁保护驱动绑定关系。
    ret = -ENODEV;
    dev = bus_find_device_by_name(&spi_bus_type, NULL, FLASH_DEVICE);
    if (!dev)
    {
        goto free_buf;
    }
    if (!device_trylock(dev))
    {
        ret = -EBUSY;
        goto put_dev;
    }
    if (!dev->driver || strcmp(dev->driver->name, "spi-nor"))
    {
        goto unlock_dev;
    }
    mem = dev_get_drvdata(dev);
    if (!mem || mem->spi != to_spi_device(dev))
    {
        goto unlock_dev;
    }
    nor = spi_mem_get_drvdata(mem);
    if (!nor || nor->dev != dev || nor->spimem != mem || nor->mtd.type != MTD_NORFLASH ||
        nor->mtd.size != FLASH_CAPACITY || nor->mtd.writesize != 1 || nor->mtd.erasesize != 4096 ||
        nor->addr_width != 4 || nor->reg_proto != SNOR_PROTO_1_1_1 || nor->prepare || nor->unprepare)
    {
        goto unlock_dev;
    }

    // 与 MTD 读写、擦除互斥。驱动忙时退出，不等待或抢占。
    if (!mutex_trylock(&nor->lock))
    {
        ret = -EBUSY;
        goto unlock_dev;
    }
    ret = flash_run(mem, buf);
    mutex_unlock(&nor->lock);

unlock_dev:
    device_unlock(dev);
put_dev:
    put_device(dev);
free_buf:
    kfree(buf);
    if (ret)
    {
        pr_err("stopped rc=%d\n", ret);
    }
    return ret;
}

/**
 * @brief 卸载时不执行任何芯片操作。
 */
static void __exit linkg_wp_exit(void)
{
    pr_info("unloaded\n");
}

module_init(linkg_wp_init);
module_exit(linkg_wp_exit);

MODULE_LICENSE("GPL");
MODULE_VERSION("2.0.0");
MODULE_DESCRIPTION("LinkG T113 W25Q256JV status and opt-in persistent BP recovery");
