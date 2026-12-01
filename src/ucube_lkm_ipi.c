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

/*
 * IPI messages between Linux and the R5 cores, through the kernel IPI mailbox
 * driver (ZynqMP IPI registers are only reachable from Linux through the secure
 * firmware, which that driver handles). One channel pair per RPU core.
 *
 * Device tree, in the uScope node (APU IPI7 to RPU0 / RPU1):
 *   mboxes = <&{/axi/ipi@ff340000/child@ff310000} 0>,
 *            <&{/axi/ipi@ff340000/child@ff310000} 1>,
 *            <&{/axi/ipi@ff340000/child@ff320000} 0>,
 *            <&{/axi/ipi@ff340000/child@ff320000} 1>;
 *   mbox-names = "tx_0", "rx_0", "tx_1", "rx_1";
 * A core whose pair is missing simply has no channel. The child nodes must
 * describe the message buffers (local/remote request/response regions, as
 * the generated ZynqMP device tree does): every doorbell carries a struct
 * ucube_ipi_msg, the management channel. The application's data goes
 * through the shared memory window.
 *
 * The module pushes each core its window: from a remoteproc subdevice whose
 * start() runs every time remoteproc boots the core, and at load to a core
 * that is already running. The core's remoteproc comes from
 *   ucube,rproc = <&{/remoteproc@ffe00000/r5f@0}>, <&{/remoteproc@ffe00000/r5f@1}>;
 * in the uScope node, one entry per core.
 *
 * Userspace, on /dev/uscope_shm_<core>:
 *   ioctl(fd, IOCTL_RING_RPU)  send that R5 a doorbell message
 *   poll()/read()              wait for that R5 to send one back; read()
 *                              returns a u32 with the number of doorbells
 *                              since the last read
 */

#include "ucube_lkm.h"

/* A message for the core, zeroed apart from `cmd`: fill in the data after */
struct zynqmp_ipi_message *ucube_ipi_msg_alloc(struct device *dev, u32 cmd)
{
    struct zynqmp_ipi_message *m;
    struct ucube_ipi_msg body = { .cmd = cmd };

    m = devm_kzalloc(dev, struct_size(m, data, RPU_IPI_MSG_LEN), GFP_KERNEL);
    if (!m)
        return NULL;
    m->len = RPU_IPI_MSG_LEN;
    memcpy(m->data, &body, sizeof(body));
    return m;
}

/* Queue `msg` for core r. `msg` must stay valid until it is sent. */
int ucube_ipi_send(struct ucube_rpu *r, struct zynqmp_ipi_message *msg)
{
    int rc;

    if (!r->ipi_tx || !msg)
        return -ENODEV;

    rc = mbox_send_message(r->ipi_tx, msg);
    return rc < 0 ? rc : 0;
}

/* Reasons in RPU_IPI_CRASH, as enum panic_reason in the firmware's panic.h */
static const char *const crash_reason[] = {
    "no reason", "undefined instruction", "prefetch abort", "data abort",
    "stack overflow", "abort()", "exit()", "assertion failed",
    "pure virtual function called", "unexpected exception", "watchdog expired",
};

/*
 * The core is dead: tell remoteproc (its state becomes "crashed"; the R5
 * driver disables recovery, so the core stays as it is, crash record
 * included), and fail the readers waiting on it
 */
static void ucube_rpu_crashed(struct ucube_rpu *r)
{
    WRITE_ONCE(r->crashed, true);
    wake_up_interruptible(&r->ipi_wq);

    if (r->rproc)
        rproc_report_crash(r->rproc, RPROC_FATAL_ERROR);
}

/* The firmware stopped in panic(): log its crash record */
static void ucube_ipi_crash(struct device *dev, struct ucube_rpu *r, const struct ucube_ipi_msg *msg)
{
    const u32 *d = msg->data;

    dev_err(dev, "R5_%d crashed: %s\n", r->core,
            d[0] < ARRAY_SIZE(crash_reason) ? crash_reason[d[0]] : "unknown reason");
    dev_err(dev, "  pc 0x%08x  lr 0x%08x  sp 0x%08x  cpsr 0x%08x  fsr 0x%08x  far 0x%08x\n",
            d[1], d[3], d[4], d[2], d[5], d[6]);
    ucube_rpu_crashed(r);
}

/*
 * The other core says this one stopped answering: it cannot report itself,
 * so treat it as crashed, without a crash record
 */
static void ucube_ipi_peer_stalled(struct device *dev, struct ucube_rpu *from,
                                   const struct ucube_ipi_msg *msg)
{
    const u32 *d = msg->data;

    if (d[0] >= N_RPU_CORES || d[0] == from->core) {
        dev_warn_ratelimited(dev, "R5_%d reported a stall of core %u\n", from->core, d[0]);
        return;
    }

    dev_err(dev, "R5_%u stalled: no heartbeat for %u ms (seen by R5_%d)\n",
            d[0], d[1], from->core);
    dev_err(dev, "  event loop count %u  interrupt count %u\n", d[2], d[3]);
    ucube_rpu_crashed(&dev_data->rpu[d[0]]);
}

/* R5 sent a message: acknowledge it (or the next one never arrives), act on it */
static void ucube_ipi_rx(struct mbox_client *cl, void *data)
{
    struct ucube_rpu *r = container_of(cl, struct ucube_rpu, ipi_cl);
    struct zynqmp_ipi_message *m = data;
    struct ucube_ipi_msg msg;

    /* The driver copied the buffer before calling us: the ack may come first */
    if (mbox_send_message(r->ipi_rx, NULL) < 0)
        dev_err(cl->dev, "IPI %d ack failed\n", r->core);

    if (!m || m->len < sizeof(msg)) {
        dev_warn_ratelimited(cl->dev, "IPI %d: message without a buffer; "
                             "do the mailbox nodes describe the IPI buffers?\n", r->core);
        return;
    }
    memcpy(&msg, m->data, sizeof(msg));

    switch (msg.cmd) {
    case RPU_IPI_DOORBELL:
        atomic_inc(&r->ipi_count);
        wake_up_interruptible(&r->ipi_wq);
        break;
    case RPU_IPI_CRASH:
        ucube_ipi_crash(cl->dev, r, &msg);
        break;
    case RPU_IPI_PEER_STALLED:
        ucube_ipi_peer_stalled(cl->dev, r, &msg);
        break;
    default:
        dev_warn_ratelimited(cl->dev, "IPI %d: unknown message 0x%08x\n", r->core, msg.cmd);
        break;
    }
}

/* remoteproc just released the core: give it its window */
static int ucube_rproc_start(struct rproc_subdev *sd)
{
    struct ucube_rpu *r = container_of(sd, struct ucube_rpu, rproc_sd);

    /* A new run: whatever crashed before is gone */
    WRITE_ONCE(r->crashed, false);

    /*
     * The firmware may not have set up its IPI channel yet: the message waits
     * in the buffer, still pending, until the firmware enables its interrupt.
     * Never fail the boot over it. No window (shm_size=0): nothing to send.
     */
    if (r->ipi_window && ucube_shm_announce(r))
        dev_warn(dev_data->shm_dev, "core %d: cannot send the shared memory window\n", r->core);
    return 0;
}

/*
 * Hook into core r's remoteproc, so its window is sent every time it boots.
 * Returns whether the core is running now, or true if its remoteproc is not
 * known (then the caller sends the window once, and that is all it gets).
 */
static bool ucube_rproc_attach(struct device *dev, struct ucube_rpu *r)
{
    struct rproc *rproc;
    bool running;
    u32 ph;

    if (of_property_read_u32_index(dev->of_node, "ucube,rproc", r->core, &ph)) {
        dev_warn(dev, "core %d: no ucube,rproc entry, its window is only sent at load\n", r->core);
        return true;
    }

    rproc = rproc_get_by_phandle(ph);
    if (!rproc) {
        dev_warn(dev, "core %d: remoteproc not found, its window is only sent at load\n", r->core);
        return true;
    }

    r->rproc = rproc;
    r->rproc_sd.start = ucube_rproc_start;

    /* rproc->lock serialises us with boot and shutdown, which walk the list */
    mutex_lock(&rproc->lock);
    rproc_add_subdev(rproc, &r->rproc_sd);
    running = rproc->state == RPROC_RUNNING;
    mutex_unlock(&rproc->lock);
    return running;
}

static void ucube_rproc_detach(struct ucube_rpu *r)
{
    struct rproc *rproc = r->rproc;

    if (!rproc)
        return;

    mutex_lock(&rproc->lock);
    rproc_remove_subdev(rproc, &r->rproc_sd);
    mutex_unlock(&rproc->lock);
    rproc_put(rproc);
    r->rproc = NULL;
}

static void ucube_ipi_init_core(struct device *dev, struct ucube_rpu *r)
{
    struct mbox_client *cl = &r->ipi_cl;
    char tx_name[8], rx_name[8];

    snprintf(tx_name, sizeof(tx_name), "tx_%d", r->core);
    snprintf(rx_name, sizeof(rx_name), "rx_%d", r->core);

    /* No pair for this core in the DT: it has no doorbell */
    if (of_property_match_string(dev->of_node, "mbox-names", tx_name) < 0)
        return;

    cl->dev = dev;
    cl->rx_callback = ucube_ipi_rx;
    cl->tx_block = false;
    cl->knows_txdone = false;

    r->ipi_tx = mbox_request_channel_byname(cl, tx_name);
    if (IS_ERR(r->ipi_tx)) {
        dev_err(dev, "IPI %s channel: %ld\n", tx_name, PTR_ERR(r->ipi_tx));
        r->ipi_tx = NULL;
        return;
    }

    r->ipi_rx = mbox_request_channel_byname(cl, rx_name);
    if (IS_ERR(r->ipi_rx)) {
        dev_err(dev, "IPI %s channel: %ld\n", rx_name, PTR_ERR(r->ipi_rx));
        r->ipi_rx = NULL;
        mbox_free_channel(r->ipi_tx);
        r->ipi_tx = NULL;
        return;
    }

    r->ipi_doorbell = ucube_ipi_msg_alloc(dev, RPU_IPI_DOORBELL);
    if (!r->ipi_doorbell) {
        mbox_free_channel(r->ipi_rx);
        mbox_free_channel(r->ipi_tx);
        r->ipi_rx = NULL;
        r->ipi_tx = NULL;
        return;
    }

    dev_info(dev, "IPI channel %d ready\n", r->core);

    /*
     * From now on remoteproc sends the window at every boot. A core that is
     * already running gets its (new) window now. One that is not gets
     * nothing: a message to it would only sit pending, holding back the
     * channel, until it boots and the start hook sends the window anyway.
     */
    if (ucube_rproc_attach(dev, r) && r->ipi_window)
        ucube_shm_announce(r);
}

void ucube_ipi_init(struct device *dev)
{
    for (int i = 0; i < N_RPU_CORES; i++)
        ucube_ipi_init_core(dev, &dev_data->rpu[i]);
}

void ucube_ipi_free(void)
{
    for (int i = 0; i < N_RPU_CORES; i++) {
        struct ucube_rpu *r = &dev_data->rpu[i];

        /* First, so no boot sends on a channel being freed */
        ucube_rproc_detach(r);
        if (r->ipi_rx)
            mbox_free_channel(r->ipi_rx);
        if (r->ipi_tx)
            mbox_free_channel(r->ipi_tx);
        r->ipi_rx = NULL;
        r->ipi_tx = NULL;
    }
}

int ucube_ipi_ring(struct ucube_rpu *r)
{
    return ucube_ipi_send(r, r->ipi_doorbell);
}
