/*
 *  uCube kernel driver
 *
 * Copyright (C) 2013 University of Nottingham Ningbo China
 * Author: Filippo Savi <filssavi@gmail.com>
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 as
 * published by the Free Software Foundation.
 *
 * This program is distributed "as is" WITHOUT ANY WARRANTY of any
 * kind, whether express or implied; without even the implied warranty
 * of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 */

#ifndef UCUBE_LKM_H
#define UCUBE_LKM_H

#include <linux/init.h>
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/uaccess.h>
#include <linux/types.h>
#include <linux/cdev.h>
#include <linux/slab.h>
#include <linux/dma-mapping.h>
#include <linux/vmalloc.h>
#include <linux/interrupt.h>
#include <linux/platform_device.h>
#include <linux/of.h>
#include <linux/string.h>
#include <linux/types.h>
#include <linux/poll.h>
#include <asm/pgtable.h>
#include <linux/clk.h>
#include <linux/mutex.h>
#include <linux/device.h>
#include <linux/fpga/fpga-mgr.h>
#include <linux/fpga/fpga-region.h>
#include <linux/mailbox_client.h>
#include <linux/mailbox/zynqmp-ipi-message.h>
#include <linux/remoteproc.h>
#include <linux/wait.h>
#include <linux/atomic.h>

#define N_MINOR_NUMBERS	6

/* One shared memory + doorbell device per RPU core: /dev/uscope_shm_<core> */
#define N_RPU_CORES 2
#define SHM_MINOR_BASE 4        /* minor of /dev/uscope_shm_0 */

#define N_SCOPE_CHANNELS 6
#define KERNEL_BUFFER_LENGTH N_SCOPE_CHANNELS*1024*sizeof(u64)
#define BITSTREAM_BUFFER_SIZE 32000000


#define IRQ_NUMBER 22

#define IOCTL_NEW_DATA_AVAILABLE 1
#define IOCTL_GET_BUFFER_ADDRESS 2
#define IOCTL_PROGRAM_FPGA 3
#define IOCTL_RING_RPU 4        /* on /dev/uscope_shm_<core>: ring that core */


#define ZYNQ_BUS_0_ADDRESS_BASE 0x40000000
#define ZYNQ_BUS_0_ADDRESS_TOP 0x7fffffff

#define ZYNQ_BUS_1_ADDRESS_BASE 0x80000000
#define ZYNQ_BUS_1_ADDRESS_TOP 0xBfffffff

#define ZYNQMP_BUS_0_ADDRESS_BASE 0x400000000
#define ZYNQMP_BUS_0_ADDRESS_TOP  0x4FFFFFFFF

#define ZYNQMP_BUS_1_ADDRESS_BASE 0x500000000
#define ZYNQMP_BUS_1_ADDRESS_TOP  0x5FFFFFFFF



/* R5 clock = RPLL / RPU_CLK_DIV; rpu_clk accepts RPU_CLK_MIN..RPU_CLK_MAX */
#define RPU_CLK_DIV 2
#define RPU_CLK_MIN 375000000U
#define RPU_CLK_MAX 500000000U

#define FCLK_0_DEFAULT_FREQ 100000000
#define FCLK_1_DEFAULT_FREQ 40000000
#define FCLK_2_DEFAULT_FREQ 40000000
#define FCLK_3_DEFAULT_FREQ 40000000

/* One PL reference clock plus its sysfs controls */
struct ucube_fclk {
    struct clk *clk;
    bool on;
    struct device_attribute rate_attr;
    struct device_attribute en_attr;
};

/*
 * Management messages, one per doorbell, in the IPI message buffers (32
 * bytes, described by the IPI mailbox nodes in the device tree). Must match
 * struct ipi_msg and IPI_MSG_* in the firmware (uscope_firmware
 * src/hal/ipi.h). The application's data goes through the shared memory
 * window, never through these.
 */
struct ucube_ipi_msg {
    u32 cmd;
    u32 data[7];
};
#define RPU_IPI_MSG_LEN         sizeof(struct ucube_ipi_msg)    /* 32 */

/* Both ways: the application's protocol has something in the window */
#define RPU_IPI_DOORBELL        0x55490001U
/*
 * Linux -> R5: the core's window, data[0] address, data[1] size. Sent every
 * time remoteproc starts the core, and at load to a core already running.
 */
#define RPU_IPI_SHM_WINDOW      0x55490002U
/*
 * R5 -> Linux: the firmware stopped in panic(). data[] is its crash record:
 * reason, pc, cpsr, lr, sp, fsr, far (uscope_firmware src/runtime/panic.h).
 */
#define RPU_IPI_CRASH           0x55490003U
/*
 * R5_0 -> Linux: the other core stopped answering (the firmware's supervisor).
 * data[0] the core that stalled, data[1] how long its heartbeat has not
 * moved in ms, data[2] its event loop count, data[3] its interrupt count.
 */
#define RPU_IPI_PEER_STALLED    0x55490004U

/* Per RPU core: shared memory window and IPI doorbell (ucube_lkm_shm.c, ucube_lkm_ipi.c) */
struct ucube_rpu {
    int core;
    /* Shared memory window */
    void *shm_va;
    dma_addr_t shm_phys;
    size_t shm_size;
    /* IPI messages, DT mailboxes "tx_<core>" / "rx_<core>" */
    struct mbox_client ipi_cl;
    struct mbox_chan *ipi_tx;
    struct mbox_chan *ipi_rx;
    wait_queue_head_t ipi_wq;
    atomic_t ipi_count;         /* doorbells received from this core */
    /*
     * The firmware sent RPU_IPI_CRASH, or the other core RPU_IPI_PEER_STALLED
     * about this one: read() and poll() on the core's device fail until
     * remoteproc starts the core again
     */
    bool crashed;
    /*
     * Messages sent to the core, built once: the mailbox framework queues
     * the pointer, so a message must outlive its send. ipi_window is NULL
     * when the window cannot be announced (none, or out of the R5's reach).
     */
    struct zynqmp_ipi_message *ipi_doorbell;
    struct zynqmp_ipi_message *ipi_window;
    /*
     * The core's remoteproc, from the uScope node's ucube,rproc, and the
     * subdevice whose start() sends the window whenever it boots. NULL if
     * not found: the window is then only sent at load.
     */
    struct rproc *rproc;
    struct rproc_subdev rproc_sd;
};

/* STRUCTURE FOR THE DEVICE SPECIFIC DATA*/
struct scope_device_data {
    struct device_node *fpga_node;
    struct device devs[N_MINOR_NUMBERS];
    struct cdev cdevs[N_MINOR_NUMBERS];
    u32 *read_data_buffer_32;
    u64 *read_data_buffer_64;
    u32 *dma_buffer_32;
    u64 *dma_buffer_64;
    u8 *bitstream_buffer;
    size_t bitstream_len; 
    dma_addr_t physaddr;
    int new_data_available;
    struct ucube_fclk fclk[4];
    struct ucube_fclk rpu_pll;      /* ZynqMP RPLL, normally the R5 clock source */
    struct mutex fclk_lock;
    bool is_zynqmp;
    u32 dma_buf_size;
    /* Platform device the shared memory windows were allocated for */
    struct device *shm_dev;
    struct ucube_rpu rpu[N_RPU_CORES];
};

/* Shared module state */
extern struct scope_device_data *dev_data;

/* RPU core served by a /dev/uscope_shm_<core> minor, or NULL for other minors */
static inline struct ucube_rpu *ucube_minor_rpu(int minor)
{
    if (minor < SHM_MINOR_BASE || minor >= SHM_MINOR_BASE + N_RPU_CORES)
        return NULL;
    return &dev_data->rpu[minor - SHM_MINOR_BASE];
}

extern int irq_line;
/* DMA and interrupt handling */
extern const struct attribute_group uscope_lkm_attr_group;
irqreturn_t ucube_lkm_irq(int irq, void *dev_id);

/* Character device operations */
extern struct file_operations ucube_lkm_file_ops;

/* FPGA programming */
int ucube_program_fpga(void);
bool ucube_fpga_loaded(void);

/* PL reference clock control */
int ucube_fclk_set_enabled(struct ucube_fclk *f, bool on);
void ucube_fclk_add_files(struct device *dev, struct ucube_fclk *f, int i);
void ucube_clk_add_files(struct device *dev, struct ucube_fclk *f, const char *name);
void ucube_rpu_clk_add_files(struct device *dev, struct ucube_fclk *f);


/* Shared memory window */
int ucube_shm_alloc(struct device *dev);
void ucube_shm_free(struct device *dev);
int ucube_shm_mmap(struct ucube_rpu *r, struct vm_area_struct *vma);
int ucube_shm_announce(struct ucube_rpu *r);

/* IPI messages */
struct zynqmp_ipi_message *ucube_ipi_msg_alloc(struct device *dev, u32 cmd);
int ucube_ipi_send(struct ucube_rpu *r, struct zynqmp_ipi_message *msg);
void ucube_ipi_init(struct device *dev);
void ucube_ipi_free(void);
int ucube_ipi_ring(struct ucube_rpu *r);

#endif /* UCUBE_LKM_H */
