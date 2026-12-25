/*
 * Apple S5L8960 (A7), iPhone 5s N51AP/N53AP: bring-up skeleton.
 *
 * STATUS: UNTESTED SCAFFOLD. It compiles; it has never booted anything,
 * because no A7 SecureROM/iBoot/kernel was available when it was written.
 * It follows the order the iPhone 5 (s5l8950.c) was brought up in:
 *
 *   1. CPU execution (apple-cyclone, target/arm/tcg/cpu64.c) and DRAM.
 *   2. Run the real boot code and LOG EVERY ACCESS to hardware that is not
 *      modelled yet (the catch-all region below), then model that block.
 *   3. Take every peripheral address and interrupt number from the
 *      firmware's own device tree, never from guesses.
 *
 * The addresses below are from memory of public A7 documentation and are
 * UNVERIFIED. They are ASSUMPTIONS; a wrong one shows up as a log line:
 *   SecureROM  0x1_0000_0000   (loaded from the bootrom= file)
 *   SRAM       0x1_8000_0000   (size here is a generous guess)
 *   DRAM       0x8_0000_0000   (1 GiB on the 5s)
 *
 * Usage (once a bootrom exists):
 *   qemu-system-aarch64 -M iPhone-5s,bootrom=<S5L8960X SecureROM> \
 *       -d unimp -D a7.log -nographic
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "hw/core/boards.h"
#include "hw/core/loader.h"
#include "hw/core/irq.h"
#include "hw/core/or-irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/sysbus.h"
#include "hw/arm/ipod_touch_usb_otg.h"
#include "hw/arm/exynos4210.h"
#include "qemu/bswap.h"
#include "qemu/cutils.h"
#include "system/reset.h"
#include "hw/arm/machines-qom.h"
#include "system/address-spaces.h"
#include "system/system.h"
#include "ui/console.h"
#include "target/arm/cpu.h"

#define TYPE_S5L8960_MACHINE MACHINE_TYPE_NAME("iPhone-5s")
OBJECT_DECLARE_SIMPLE_TYPE(S5L8960State, S5L8960_MACHINE)

#define A7_ROM_BASE   0x100000000ULL
#define A7_ROM_SIZE   (1 * MiB)   /* generous; the real ROM is smaller */
#define A7_SRAM_BASE  0x180000000ULL
#define A7_SRAM_SIZE  (4 * MiB)
#define A7_RAM_BASE   0x800000000ULL
#define A7_RAM_SIZE   (1 * GiB)
#define A7_ADDR_SPACE (1ULL << 36)
#define A7_CNTFRQ     24000000
#define A7_LOG_LIMIT  16384
/* Clock/PLL pages: six 4 KiB pages at 0x20E000000, as the SecureROM walks them. */
#define A7_CLK_BASE   0x20E000000ULL
#define A7_CLK_SIZE   0x6000
/* Power-state registers (target in bits 3:0, actual in bits 7:4). */
#define A7_PS_BASE    0x20E020000ULL
#define A7_PS_SIZE    0x1000
/* Interrupt controller: AIC v1 layout, found by comparing the ROM's accesses
 * (+0x10, +0x3000 destinations, +0x4100/+0x4180 mask set/clear) with the A6. */
#define A7_AIC_BASE   0x20E100000ULL
#define A7_AIC_SIZE   0x8000
#define A7_IRQS       192
/* NAND controller: four channels, 0x4000 apart, from 0x20A080000. The ROM
 * routes AIC interrupts 136..139 to CPU0, one per channel. */
#define A7_ANC_BASE   0x20A080000ULL
#define A7_ANC_SIZE   0x10000
#define A7_ANC_IRQ0   136
#define A7_ANC_LATENCY_NS 20000   /* command completion delay (fixture) */
/* Mailbox-like block at 0x20D001000 (guess: the Secure Enclave mailbox): a
 * 64-bit send word at +0x10, a 64-bit receive word at +0x38, status at +0x08
 * (bit 16 = send FIFO full) and +0x20 (bit 17 = receive FIFO empty). */
#define A7_MBOX_BASE  0x20D001000ULL
#define A7_MBOX_SIZE  0x1000
/*
 * USB device controller at 0x20C100000, AIC source 162. Identified from the
 * ROM's own register accesses: +0x10 core soft reset (write 1, poll bit 0
 * clear, then bit 31 AHB-idle), +0x0c GUSBCFG (0x1408), +0x08 GAHBCFG (0x2f),
 * +0x14 write-all-ones to clear status, +0x18 unmask reset+enumdone (0x3000),
 * per-endpoint interrupt clears at +0x908.. and +0xb08..: a Synopsys DWC2 OTG
 * core in device mode. The A6 machine drives the same IP with the S5L8900
 * OTG model, reused here. ID registers (GHWCFG1..4) are the A6's, unverified
 * for the A7.
 */
#define A7_USB_BASE   0x20C100000ULL
#define A7_USB_IRQ    162
/* Debug console: uart0, Samsung UART, from the device tree. */
#define A7_UART0_BASE 0x20A0A0000ULL
#define A7_UART0_IRQ  140
/* iOS 10 kernelcache is linked at 0xfffffff007004000 with its prelinked
 * extensions below it. virtBase must be 2 MB aligned and not above the lowest
 * segment; the kernel then maps [physBase, +memSize) at virtBase and finds
 * every segment at phys = V - virtBase + physBase. */
#define A7_KERNEL_VIRT_BASE 0xfffffff006000000ULL
#define A7_PAGE       0x4000ULL
/*
 * iBoot carves vram, pram and stram out of the top of DRAM and tells the kernel
 * about them through the device tree; the kernel's own memory (boot_args
 * memSize) stops below them while memSizeActual is the full DRAM size.
 */
#define A7_VRAM_SIZE  0x1000000ULL     /* framebuffer */
#define A7_PRAM_SIZE  0x400000ULL      /* persistent RAM (panic/debug logs) */
#define A7_STRAM_SIZE 0x400000ULL
#define A7_CARVEOUT   (A7_VRAM_SIZE + A7_PRAM_SIZE + A7_STRAM_SIZE)

struct S5L8960State {
    MachineState parent_obj;
    ARMCPU *cpu[2];
    MemoryRegion rom;
    MemoryRegion sram;
    MemoryRegion sram_dma;     /* 32-bit DMA view of the SRAM (see a7_init) */
    MemoryRegion unimplemented;
    MemoryRegion clk;
    MemoryRegion ps;
    MemoryRegion aic;
    MemoryRegion anc;
    MemoryRegion mbox;
    uint64_t kernel_entry_pa;  /* direct-kernel boot: physical entry point */
    uint64_t bootargs_pa;      /* ... and the boot_args block passed in x0 */
    uint64_t monitor_pa;       /* EL3 stub answering the kernel's smc #0x11 */
    char *usb_tcp_addr;      /* optional host USB bridge, e.g. 127.0.0.1:1235 */
    uint32_t mbox_regs[A7_MBOX_SIZE / 4];
    uint32_t anc_regs[A7_ANC_SIZE / 4];
    QEMUTimer *anc_timer;
    unsigned anc_start_pending;    /* channels whose start bit was written */
    unsigned anc_recheck_pending;  /* channels to re-raise while in flight */
    unsigned anc_rechecks;
    uint32_t level[A7_IRQS / 32], software[A7_IRQS / 32], mask[A7_IRQS / 32];
    uint32_t destination[A7_IRQS];
    uint32_t aic_global;
    uint32_t ps_regs[A7_PS_SIZE / 4];
    uint32_t clk_regs[A7_CLK_SIZE / 4];
    char *bootrom;
    bool platform_drivers;   /* experimental: let XNU start SoC drivers */
    MemoryRegion mcc_iomem;
    uint32_t mcc_request;
    bool screen;             /* 640x1136 framebuffer for the kernel console */
    uint64_t fb_pa;
    QemuConsole *con;
    bool ans;                /* experimental: fake NAND coprocessor */
    MemoryRegion akf_iomem;
    uint32_t akf_regs[0x2000 / 4];
    uint64_t asp_base;       /* shared command area */
    uint64_t asp_slot[64];   /* each command slot */
    char *nand_path;         /* backing file: {u64 block, 4096 bytes}... */
    FILE *nand_file;
    GHashTable *nand_map;    /* block number -> data offset in the file */
    uint64_t akf_out[64];    /* messages waiting for XNU */
    unsigned akf_head, akf_tail;
    bool force_one_cpu;      /* temporary XNU patch, see a7_load_kernel */
    unsigned logged;
    /* repeat suppression: a polling loop must not fill the log */
    uint64_t last_key;
    unsigned repeats;
};

/*
 * Catch-all for everything not modelled: reads return 0, and the first
 * A7_LOG_LIMIT accesses are logged with the guest PC. This region is the
 * bring-up tool: its log is the list of blocks left to model.
 */
static void a7_log(S5L8960State *s, const char *tag, bool write,
                   hwaddr offset, uint64_t value, unsigned size)
{
    uint64_t pc = current_cpu ? ARM_CPU(current_cpu)->env.pc : 0;
    uint64_t key = (offset * 31) ^ (pc << 1) ^ (uint64_t)write ^ ((uint64_t)size << 60);

    if (key == s->last_key) {
        s->repeats++;
        if ((s->repeats & (s->repeats - 1)) == 0) {   /* power of two */
            qemu_log_mask(LOG_UNIMP, "A7   ... same access repeated %u times"
                          " (0x%09" HWADDR_PRIx " PC=0x%" PRIx64 ")\n",
                          s->repeats, offset, pc);
        }
        return;
    }
    s->last_key = key;
    s->repeats = 1;
    if (s->logged++ >= A7_LOG_LIMIT) {
        return;
    }
    if (write) {
        qemu_log_mask(LOG_UNIMP, "A7 %s write 0x%09" HWADDR_PRIx
                      " = 0x%" PRIx64 " size %u PC=0x%" PRIx64 "\n", tag,
                      offset, value, size, pc);
    } else {
        qemu_log_mask(LOG_UNIMP, "A7 %s read  0x%09" HWADDR_PRIx
                      " = 0x%" PRIx64 " size %u PC=0x%" PRIx64 "\n", tag,
                      offset, value, size, pc);
    }
}

static uint64_t a7_unimp_read(void *opaque, hwaddr offset, unsigned size)
{
    a7_log(opaque, "unimplemented", false, offset, 0, size);
    return 0;
}

static void a7_unimp_write(void *opaque, hwaddr offset, uint64_t value,
                           unsigned size)
{
    a7_log(opaque, "unimplemented", true, offset, value, size);
}

static const MemoryRegionOps a7_unimp_ops = {
    .read = a7_unimp_read,
    .write = a7_unimp_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 8,
};

/*
 * Clock/PLL fixture, inferred from the SecureROM's own loop at 0x100008650:
 * for each page n of 0x20E000000 + n*0x1000 it sets bit 27 of register 0,
 * then polls register 0 until bit 25 is set. So: bit 27 = enable, bit 25 =
 * locked, and locked simply follows enabled. A second stage (found at
 * 0x1000086a8) sets bit 31 and waits for bit 30: ready follows start.
 * Everything else in the pages is plain storage. This is a bring-up fixture, not a model of the real block.
 */
static uint64_t a7_clk_read(void *opaque, hwaddr off, unsigned size)
{
    S5L8960State *s = opaque;
    uint32_t v = s->clk_regs[off >> 2];

    if ((off & 0xfff) == 0) {
        /* stage 1: enable (27) -> locked (25); stage 2: start (31) -> ready (30) */
        v = (v & BIT(27)) ? (v | BIT(25)) : v;
        v = (v & BIT(31)) ? (v | BIT(30)) : (v & ~BIT(30));
    }
    a7_log(s, "clk", false, A7_CLK_BASE + off, v, size);
    return v;
}

static void a7_clk_write(void *opaque, hwaddr off, uint64_t value,
                         unsigned size)
{
    S5L8960State *s = opaque;

    s->clk_regs[off >> 2] = value;
    a7_log(s, "clk", true, A7_CLK_BASE + off, value, size);
}

static const MemoryRegionOps a7_clk_ops = {
    .read = a7_clk_read,
    .write = a7_clk_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 8,    /* the ROM does 64-bit accesses */
    .impl.min_access_size = 4,
    .impl.max_access_size = 4,     /* split into two 32-bit halves */
};

/*
 * Power-state fixture, inferred from two SecureROM loops:
 *  - 0x100008924: write a value, then re-read until
 *    ((reg ^ (reg >> 4)) & 0xf) == 0, i.e. bits 7:4 ("actual") must equal
 *    bits 3:0 ("target");
 *  - 0x100008324: poll register 0x20E020268 until (reg & 0xf0) == 0xf0,
 *    having only cleared bit 28 first, so the register must reset to ON.
 * Model: reset value 0xf (ON); "actual" always mirrors "target" immediately.
 * Resembles the PMGR power-state registers but is a fixture, not a model.
 */
static uint64_t a7_ps_read(void *opaque, hwaddr off, unsigned size)
{
    S5L8960State *s = opaque;
    uint32_t v = s->ps_regs[off >> 2];

    v = (v & ~0xf0u) | ((v & 0xf) << 4);
    a7_log(s, "ps", false, A7_PS_BASE + off, v, size);
    return v;
}

static void a7_ps_write(void *opaque, hwaddr off, uint64_t value,
                        unsigned size)
{
    S5L8960State *s = opaque;

    s->ps_regs[off >> 2] = value;
    a7_log(s, "ps", true, A7_PS_BASE + off, value, size);
}

static const MemoryRegionOps a7_ps_ops = {
    .read = a7_ps_read,
    .write = a7_ps_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 8,    /* the ROM does 64-bit accesses */
    .impl.min_access_size = 4,
    .impl.max_access_size = 4,     /* split into two 32-bit halves */
};

/*
 * AIC v1 interrupt controller, ported from the A6 machine's AP-side logic
 * (s5l8950.c): per-source destination mask, software-set and mask registers,
 * and an acknowledge register that returns 0x10000|irq and masks that source.
 * Only core 0 is used so far; IPIs are not modelled.
 */
static void a7_irq_update(S5L8960State *s)
{
    bool pending = false;

    for (int w = 0; w < A7_IRQS / 32; w++) {
        uint32_t active = (s->level[w] | s->software[w]) & ~s->mask[w];

        for (int b = 0; b < 32; b++) {
            if ((active & (1u << b)) && (s->destination[w * 32 + b] & 1)) {
                pending = true;
            }
        }
    }
    bool held = qatomic_read(&CPU(s->cpu[0])->interrupt_request) &
                CPU_INTERRUPT_HARD;
    if (pending != held) {
        qemu_set_irq(qdev_get_gpio_in(DEVICE(s->cpu[0]), ARM_CPU_IRQ), pending);
    }
}

static void a7_irq_raise(S5L8960State *s, int irq)
{
    s->level[irq / 32] |= 1u << (irq & 31);
    a7_irq_update(s);
}

static uint64_t a7_aic_read(void *opaque, hwaddr off, unsigned size)
{
    S5L8960State *s = opaque;
    uint64_t v = 0;

    if (off == 0) {
        v = 1;
    } else if (off == 4) {
        v = A7_IRQS;
    } else if (off == 0x10) {
        v = s->aic_global;
    } else if (off == 0x20 || off == 0x28) {
        uint64_t ticks = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) /
                         gt_cntfrq_period_ns(s->cpu[0]);
        v = off == 0x20 ? (uint32_t)ticks : ticks >> 32;
    } else if (off == 0x2000) {
        v = current_cpu == CPU(s->cpu[1]) ? 1 : 0;
    } else if (off == 0x2004) {
        for (int w = 0; w < A7_IRQS / 32 && !v; w++) {
            uint32_t active = (s->level[w] | s->software[w]) & ~s->mask[w];

            for (int b = 0; b < 32; b++) {
                int irq = w * 32 + b;

                if ((active & (1u << b)) && (s->destination[irq] & 1)) {
                    s->mask[w] |= 1u << b;        /* ack masks the source */
                    if (irq >= A7_ANC_IRQ0 && irq < A7_ANC_IRQ0 + 4) {
                        s->level[w] &= ~(1u << b);  /* NAND fixture: edge */
                    }
                    v = 0x10000 | irq;
                    break;
                }
            }
        }
        a7_irq_update(s);
    } else if (off >= 0x3000 && off < 0x3000 + A7_IRQS * 4) {
        v = s->destination[(off - 0x3000) / 4];
    } else if (off >= 0x4100 && off < 0x4100 + A7_IRQS / 8) {
        v = s->mask[(off - 0x4100) / 4];
    } else if (off >= 0x4200 && off < 0x4200 + A7_IRQS / 8) {
        v = s->level[(off - 0x4200) / 4];
    }
    a7_log(s, "aic", false, A7_AIC_BASE + off, v, size);
    return v;
}

static void a7_aic_write(void *opaque, hwaddr off, uint64_t value,
                         unsigned size)
{
    S5L8960State *s = opaque;

    if (off == 0x10) {
        s->aic_global = value;
    } else if (off >= 0x3000 && off < 0x3000 + A7_IRQS * 4) {
        s->destination[(off - 0x3000) / 4] = value;
    } else if (off >= 0x4000 && off < 0x4000 + A7_IRQS / 8) {
        s->software[(off - 0x4000) / 4] |= value;
    } else if (off >= 0x4080 && off < 0x4080 + A7_IRQS / 8) {
        s->software[(off - 0x4080) / 4] &= ~value;
    } else if (off >= 0x4100 && off < 0x4100 + A7_IRQS / 8) {
        s->mask[(off - 0x4100) / 4] |= value;
    } else if (off >= 0x4180 && off < 0x4180 + A7_IRQS / 8) {
        s->mask[(off - 0x4180) / 4] &= ~value;
    }
    a7_log(s, "aic", true, A7_AIC_BASE + off, value, size);
    a7_irq_update(s);
}

static const MemoryRegionOps a7_aic_ops = {
    .read = a7_aic_read,
    .write = a7_aic_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 8,    /* the ROM does 64-bit accesses */
    .impl.min_access_size = 4,
    .impl.max_access_size = 4,     /* split into two 32-bit halves */
};

/*
 * NAND controller fixture. The ROM's command routine (0x100002e9c) writes
 * 1 to the channel's register 0, then sleeps until its interrupt handler sets
 * a software flag. So: a write of 1 to register 0 of channel n raises AIC
 * interrupt 136+n. All registers are otherwise plain storage; the handler's
 * accesses show up in the log, which says what to model next.
 */
/*
 * A command takes time on real hardware. The ROM's data-read routine writes
 * the start bit (register 0) first and arms the receive side with a command-
 * word write (register +4) a few instructions later, so completing at once
 * would run the handler before the ROM has set up. Complete after a short
 * delay instead.
 */
static void a7_anc_complete(void *opaque)
{
    S5L8960State *s = opaque;

    for (int ch = 0; ch < 4; ch++) {
        unsigned bit = 1u << ch;
        /* command word (+4) bit 8 is set while a command is in flight and the
         * handler clears it on completion (0x100003354), so while it stays set
         * the controller keeps interrupting, as it would with data remaining */
        bool inflight = s->anc_regs[((ch << 14) | 4) >> 2] & 0x100;
        bool fire = (s->anc_start_pending & bit) ||
                    ((s->anc_recheck_pending & bit) && inflight &&
                     s->anc_rechecks < 4096);

        s->anc_start_pending &= ~bit;
        s->anc_recheck_pending &= ~bit;
        if (fire) {
            s->anc_rechecks++;
            s->anc_regs[((ch << 14) | 8) >> 2] |= 3 | (31 << 11);
            a7_irq_raise(s, A7_ANC_IRQ0 + ch);
        }
    }
}

static uint64_t a7_anc_read(void *opaque, hwaddr off, unsigned size)
{
    S5L8960State *s = opaque;
    uint32_t v = s->anc_regs[off >> 2];

    a7_log(s, "anc", false, A7_ANC_BASE + off, v, size);
    return v;
}

static void a7_anc_write(void *opaque, hwaddr off, uint64_t value,
                         unsigned size)
{
    S5L8960State *s = opaque;

    a7_log(s, "anc", true, A7_ANC_BASE + off, value, size);
    if ((off & 0x3fff) == 8) {
        s->anc_regs[off >> 2] &= ~value;          /* status: write 1 to clear */
        s->anc_recheck_pending |= 1u << (off >> 14);
        timer_mod(s->anc_timer,
                  qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + A7_ANC_LATENCY_NS);
        return;
    }
    s->anc_regs[off >> 2] = value;
    if ((off & 0x3fff) == 0 && (value & 1)) {
        /*
         * Status, as read by the handler at 0x100003124:
         *   bit 0  RX ready, bit 1  TX has room (bits 10:6 = TX fill level),
         *   bits 15:11 = RX fill level.
         * With bits 0 and 1 set the handler runs its TX branch (0x3188) and
         * falls straight into its RX branch (0x3268), so one interrupt with
         * TX room and a full RX FIFO carries a command through both phases.
         * Commands with no buffers just complete. Set when the delay ends.
         */
        s->anc_start_pending |= 1u << (off >> 14);
        s->anc_rechecks = 0;
        timer_mod(s->anc_timer,
                  qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + A7_ANC_LATENCY_NS);
    }
}

static const MemoryRegionOps a7_anc_ops = {
    .read = a7_anc_read,
    .write = a7_anc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 8,    /* the ROM does 64-bit accesses */
    .impl.min_access_size = 4,
    .impl.max_access_size = 4,     /* split into two 32-bit halves */
};

/*
 * Mailbox fixture, from the ROM's send routine (0x100000ab8) and receive
 * routine (0x100000a08): receive tests bit 17 of +0x20 ("empty"), else reads
 * the 64-bit word at +0x38; send tests bit 16 of +0x08 ("full"), else writes
 * the 64-bit word at +0x10. Here: always empty and never full, so the ROM
 * waits for a reply that never comes instead of spinning on zero words.
 */
/*
 * Fake ANS coprocessor: no firmware runs; answer RTBuddy's mailbox protocol.
 * A message is 64 bits: endpoint in [63:56], management type in [55:52].
 */
#define A7_AKF_BASE      0x208040000ULL
#define A7_AKF_RECV_IRQ  0x37          /* "replies waiting" */

static void a7_akf_irq(S5L8960State *s)
{
    if (s->akf_head != s->akf_tail) {
        a7_irq_raise(s, A7_AKF_RECV_IRQ);
    } else {
        s->level[A7_AKF_RECV_IRQ / 32] &= ~(1u << (A7_AKF_RECV_IRQ & 31));
        a7_irq_update(s);
    }
}

static void a7_akf_reply(S5L8960State *s, uint64_t msg)
{
    info_report("ans -> ios  %016" PRIx64, msg);
    s->akf_out[s->akf_tail++ % 64] = msg;
    a7_akf_irq(s);
}

#define A7_ASP_ENDPOINT  5

/*
 * The NAND backing file only holds blocks that were written, as records of a
 * little-endian block number followed by 4096 bytes. Others read as zero.
 */
static void a7_nand_open(S5L8960State *s)
{
    uint64_t lba;
    off_t off = 0, end;

    s->nand_map = g_hash_table_new_full(g_int64_hash, g_int64_equal,
                                        g_free, g_free);
    s->nand_file = fopen(s->nand_path, "r+b");
    if (!s->nand_file) {
        s->nand_file = fopen(s->nand_path, "w+b");
    }
    if (!s->nand_file) {
        error_report("iPhone-5s: cannot open NAND file %s", s->nand_path);
        exit(1);
    }
    fseeko(s->nand_file, 0, SEEK_END);
    end = ftello(s->nand_file);
    while (off + 8 + 4096 <= end && !fseeko(s->nand_file, off, SEEK_SET) &&
           fread(&lba, 8, 1, s->nand_file) == 1) {
        int64_t *key = g_new(int64_t, 1);
        off_t *data = g_new(off_t, 1);

        *key = le64_to_cpu(lba);
        *data = off + 8;
        g_hash_table_insert(s->nand_map, key, data);
        off += 8 + 4096;
    }
    info_report("iPhone-5s: NAND file %s holds %u blocks", s->nand_path,
                g_hash_table_size(s->nand_map));
}

static void a7_nand_block(S5L8960State *s, uint32_t lba, uint64_t pa,
                          bool write)
{
    uint8_t buf[4096] = { 0 };
    int64_t key = lba;
    off_t *found = g_hash_table_lookup(s->nand_map, &key);

    if (!write) {
        if (found && (fseeko(s->nand_file, *found, SEEK_SET) ||
                      fread(buf, sizeof(buf), 1, s->nand_file) != 1)) {
            error_report("iPhone-5s: NAND read failed, block %u", lba);
        }
        address_space_write(&address_space_memory, pa, MEMTXATTRS_UNSPECIFIED,
                            buf, sizeof(buf));
        return;
    }

    address_space_read(&address_space_memory, pa, MEMTXATTRS_UNSPECIFIED,
                       buf, sizeof(buf));
    if (found) {
        fseeko(s->nand_file, *found, SEEK_SET);
    } else {
        uint64_t le = cpu_to_le64(lba);
        int64_t *k = g_new(int64_t, 1);

        found = g_new(off_t, 1);
        fseeko(s->nand_file, 0, SEEK_END);
        fwrite(&le, 8, 1, s->nand_file);
        *found = ftello(s->nand_file);
        *k = key;
        g_hash_table_insert(s->nand_map, k, found);
    }
    if (fwrite(buf, sizeof(buf), 1, s->nand_file) != 1) {
        error_report("iPhone-5s: NAND write failed, block %u", lba);
    }
}

/*
 * ASPStorage messages: type in [3:0]. For signals (from us, type 2) the
 * signal number is in [11:4] and its value starts at bit 12.
 */
static void a7_asp_receive(S5L8960State *s, uint64_t msg)
{
    uint64_t ep = (uint64_t)A7_ASP_ENDPOINT << 56;

    if ((msg & 0xfff) == 0xfe3) {       /* protocol version request */
        a7_akf_reply(s, ep | (10 << 12) | (0xfe << 4) | 2);
    } else if ((msg & 0xf) == 0) {      /* command area address */
        s->asp_base = msg >> 16;
        a7_akf_reply(s, ep | (0xfd << 4) | 2);
    } else if ((msg & 0xf) == 1) {      /* slot setup: remember its address */
        unsigned tag = (msg >> 4) & 0xff;

        if (tag < 64) {
            s->asp_slot[tag] = s->asp_base + ((msg >> 12) & 0xfff) * 0x40;
        }
    } else if ((msg & 0xf) == 3 && ((msg >> 4) & 0xff) < 64) {
        unsigned tag = (msg >> 4) & 0xff;
        uint32_t cmd[16] = { 0 };

        address_space_read(&address_space_memory, s->asp_slot[tag],
                           MEMTXATTRS_UNSPECIFIED, cmd, sizeof(cmd));
        info_report("asp cmd tag %u: %08x %08x %08x %08x %08x %08x %08x %08x "
                    "%08x %08x %08x %08x", tag, cmd[0], cmd[1], cmd[2], cmd[3],
                    cmd[4], cmd[5], cmd[6], cmd[7], cmd[8], cmd[9], cmd[10],
                    cmd[11]);
        if ((cmd[0] & 0xff) == 0x00) {          /* NAND geometry */
            uint32_t geo[6] = {
                cpu_to_le32(3906250),           /* blocks: 16 GB */
                cpu_to_le32(4096),              /* bytes per block */
                cpu_to_le32(16),                /* preferred blocks per I/O */
                cpu_to_le32(1),                 /* LBA formatted */
                cpu_to_le32(1),                 /* utility formatted */
                0,                              /* no load pending */
            };

            address_space_write(&address_space_memory, s->asp_slot[tag] + 0x30,
                                MEMTXATTRS_UNSPECIFIED, geo, sizeof(geo));
        }
        /* block read (0x10) or write (0x11): first block, count, pages */
        if (s->nand_file &&
            ((cmd[0] & 0xff) == 0x10 || (cmd[0] & 0xff) == 0x11)) {
            bool write = (cmd[0] & 0xff) == 0x11;
            uint32_t lba = le32_to_cpu(cmd[1]);
            uint32_t count = MIN(le32_to_cpu(cmd[2]), 2048);

            for (uint32_t k = 0; k < count; k++) {
                uint32_t page;

                address_space_read(&address_space_memory,
                                   s->asp_slot[tag] + 0x30 + k * 4,
                                   MEMTXATTRS_UNSPECIFIED, &page, 4);
                a7_nand_block(s, lba + k, (uint64_t)le32_to_cpu(page) << 12,
                              write);
            }
            if (write) {
                fflush(s->nand_file);
                info_report("nand write: block %u count %u", lba, count);
            }
        }
        a7_akf_reply(s, ep | (tag << 4) | 2);   /* completed, status 0 */
    }
}

static void a7_akf_receive(S5L8960State *s, uint64_t msg)
{
    unsigned ep = msg >> 56, type = (msg >> 52) & 0xf;

    info_report("ios -> ans  %016" PRIx64, msg);
    if (ep == A7_ASP_ENDPOINT) {
        a7_asp_receive(s, msg & 0xffffffffffffffULL);
        return;
    }
    if (ep) {
        return;                       /* other services: not handled */
    }
    if (type == 2) {                  /* hello ack: list the endpoints */
        /* management (0), crash log (1) and endpoint 5, "ANSEndpoint1" */
        a7_akf_reply(s, (8ULL << 52) | (1ULL << 5) | 0x3);
    } else if (type == 8) {           /* list accepted: we are powered on */
        a7_akf_reply(s, (7ULL << 52) | 0x20);
    } else if (type == 3) {           /* ping */
        a7_akf_reply(s, (4ULL << 52) | (msg & 0xfffffffffffffULL));
    } else if (type == 6) {           /* power state request */
        a7_akf_reply(s, (7ULL << 52) | (msg & 0xfffffffffffffULL));
    }
}

static uint64_t a7_akf_read(void *opaque, hwaddr off, unsigned size)
{
    S5L8960State *s = opaque;
    uint64_t v = s->akf_regs[off / 4];

    if (off == 0x1008) {              /* to the coprocessor: always empty */
        v = (v & ~(1u << 16)) | (1u << 17);
    } else if (off == 0x1020) {
        v = (v & 1) | (s->akf_head == s->akf_tail ? 1u << 17 : 0);
    } else if (off == 0x1038) {
        v = 0;
        if (s->akf_head != s->akf_tail) {
            v = s->akf_out[s->akf_head++ % 64];
            a7_akf_irq(s);
        }
    }
    return v;
}

static void a7_akf_write(void *opaque, hwaddr off, uint64_t value,
                         unsigned size)
{
    S5L8960State *s = opaque;
    bool was_running = s->akf_regs[0x28 / 4] & 0x10;

    if (off == 0x1010) {
        a7_akf_receive(s, value);
        return;
    }
    s->akf_regs[off / 4] = value;
    if (off == 0x28 && (value & 0x10) && !was_running) {
        a7_akf_reply(s, (1ULL << 52) | (10 << 16) | 10);   /* hello, v10 */
    }
}

static const MemoryRegionOps a7_akf_ops = {
    .read = a7_akf_read,
    .write = a7_akf_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 8 },
    .impl = { .min_access_size = 4, .max_access_size = 8 },
};

static uint64_t a7_mbox_read(void *opaque, hwaddr off, unsigned size)
{
    S5L8960State *s = opaque;
    uint32_t v = s->mbox_regs[off >> 2];

    if (off == 0x20) {
        v |= BIT(17);
    } else if (off == 0x08) {
        v &= ~BIT(16);
    }
    a7_log(s, "mbox", false, A7_MBOX_BASE + off, v, size);
    return v;
}

static void a7_mbox_write(void *opaque, hwaddr off, uint64_t value,
                          unsigned size)
{
    S5L8960State *s = opaque;

    s->mbox_regs[off >> 2] = value;
    a7_log(s, "mbox", true, A7_MBOX_BASE + off, value, size);
}

static const MemoryRegionOps a7_mbox_ops = {
    .read = a7_mbox_read,
    .write = a7_mbox_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 8,    /* the ROM does 64-bit accesses */
    .impl.min_access_size = 4,
    .impl.max_access_size = 4,     /* split into two 32-bit halves */
};

static void a7_irq_set(void *opaque, int irq, int level)
{
    S5L8960State *s = opaque;

    if (level) {
        s->level[irq / 32] |= 1u << (irq & 31);
    } else {
        s->level[irq / 32] &= ~(1u << (irq & 31));
    }
    a7_irq_update(s);
}


/* ---------------- direct-kernel boot (iOS 10.3.3 kernelcache) ---------------- */

static bool a7_der_hdr(const uint8_t *p, size_t avail, uint8_t *tag,
                       size_t *hdr, size_t *len)
{
    size_t l, h = 2;

    if (avail < 2) {
        return false;
    }
    *tag = p[0];
    l = p[1];
    if (l & 0x80) {
        int n = l & 0x7f;

        if (n < 1 || n > 4 || avail < 2 + (size_t)n) {
            return false;
        }
        l = 0;
        for (int i = 0; i < n; i++) {
            l = (l << 8) | p[2 + i];
        }
        h = 2 + n;
    }
    *hdr = h;
    *len = l;
    return h + l <= avail;
}

/* Payload of an IM4P (Apple img4 payload); a file that is not one is
 * returned as is. */
static void a7_im4p_payload(const uint8_t *d, size_t n, const uint8_t **pl,
                            size_t *pl_len)
{
    uint8_t tag;
    size_t h, l;
    const uint8_t *p, *end;
    bool seen = false;

    *pl = d;
    *pl_len = n;
    if (n < 16 || d[0] != 0x30 || !a7_der_hdr(d, n, &tag, &h, &l)) {
        return;
    }
    p = d + h;
    end = d + h + l;
    while (p < end) {
        size_t eh, el;

        if (!a7_der_hdr(p, end - p, &tag, &eh, &el)) {
            return;
        }
        if (tag == 0x16 && el == 4 && !memcmp(p + eh, "IM4P", 4)) {
            seen = true;
        } else if (tag == 0x04 && seen) {
            *pl = p + eh;
            *pl_len = el;
            return;
        }
        p += eh + el;
    }
}

/* Does an IM4P carry a key bag (an encrypted payload)? */
static bool a7_im4p_encrypted(const uint8_t *d, size_t n)
{
    uint8_t tag;
    size_t h, l;
    const uint8_t *p, *end;
    bool seen = false, payload = false;

    if (n < 16 || d[0] != 0x30 || !a7_der_hdr(d, n, &tag, &h, &l)) {
        return false;
    }
    p = d + h;
    end = d + h + l;
    while (p < end) {
        size_t eh, el;

        if (!a7_der_hdr(p, end - p, &tag, &eh, &el)) {
            return false;
        }
        if (tag == 0x16 && el == 4 && !memcmp(p + eh, "IM4P", 4)) {
            seen = true;
        } else if (tag == 0x04 && seen) {
            if (payload) {
                return true;            /* a second OCTET STRING: the KBAG */
            }
            payload = true;
        }
        p += eh + el;
    }
    return false;
}

/* Apple's "complzss": 0x180-byte header (big-endian adler32, uncompressed and
 * compressed sizes), then classic LZSS (4096 window, 18 max, threshold 2). */
static uint8_t *a7_lzss(const uint8_t *in, size_t in_len, size_t *out_len)
{
    enum { N = 4096, F = 18, THRESHOLD = 2 };
    uint32_t usize = ldl_be_p(in + 12), csize = ldl_be_p(in + 16);
    const uint8_t *src = in + 0x180, *end;
    uint8_t *out, *dst, text_buf[N + F - 1];
    unsigned flags = 0;
    int r = N - F;

    if (in_len < 0x180 || (size_t)csize > in_len - 0x180 || !usize) {
        return NULL;
    }
    end = src + csize;
    out = g_malloc(usize);
    dst = out;
    memset(text_buf, ' ', N - F);
    while (src < end && dst < out + usize) {
        if (((flags >>= 1) & 0x100) == 0) {
            flags = *src++ | 0xFF00;
            if (src >= end) {
                break;
            }
        }
        if (flags & 1) {
            uint8_t c = *src++;

            *dst++ = c;
            text_buf[r++] = c;
            r &= N - 1;
        } else {
            int i, j;

            if (src + 1 >= end) {
                break;
            }
            i = *src++;
            j = *src++;
            i |= (j & 0xF0) << 4;
            j = (j & 0x0F) + THRESHOLD;
            for (int k = 0; k <= j && dst < out + usize; k++) {
                uint8_t c = text_buf[(i + k) & (N - 1)];

                *dst++ = c;
                text_buf[r++] = c;
                r &= N - 1;
            }
        }
    }
    *out_len = dst - out;
    return out;
}

/* ---- Apple device tree: nprops, nchildren, props{name[32], len, data}, kids */

static uint32_t a7_dt_prop_name_len(const uint8_t *p, uint32_t *len)
{
    *len = ldl_le_p(p + 32) & 0x7fffffff;
    return 36 + ((*len + 3) & ~3u);
}

static const uint8_t *a7_dt_skip(const uint8_t *p)
{
    uint32_t np = ldl_le_p(p), nc = ldl_le_p(p + 4);

    p += 8;
    while (np--) {
        uint32_t len;

        p += a7_dt_prop_name_len(p, &len);
    }
    while (nc--) {
        p = a7_dt_skip(p);
    }
    return p;
}

/* Find a property by node path ("chosen/memory-map") and name; returns a
 * pointer to the property record (name field), or NULL. */
static uint8_t *a7_dt_find(uint8_t *node, const char *path, const char *prop)
{
    uint32_t np = ldl_le_p(node), nc = ldl_le_p(node + 4);
    uint8_t *p = node + 8, *hit = NULL;

    if (path[0] == '\0') {
        while (np--) {
            uint32_t len;

            if (!strncmp((char *)p, prop, 32)) {
                hit = p;
            }
            p += a7_dt_prop_name_len(p, &len);
        }
        return hit;
    }
    while (np--) {
        uint32_t len;

        p += a7_dt_prop_name_len(p, &len);
    }
    while (nc--) {
        uint8_t *kid = p, *q = kid + 8;
        uint32_t knp = ldl_le_p(kid);
        char name[33] = "";
        size_t cl = strcspn(path, "/");

        while (knp--) {
            uint32_t len;

            if (!strncmp((char *)q, "name", 32)) {
                strncpy(name, (char *)q + 36, 32);
            }
            q += a7_dt_prop_name_len(q, &len);
        }
        if (strlen(name) == cl && !strncmp(name, path, cl)) {
            return a7_dt_find(kid, path[cl] ? path + cl + 1 : path + cl, prop);
        }
        p = (uint8_t *)a7_dt_skip(kid);
    }
    return NULL;
}

/*
 * The IPSW's device tree marks placeholder properties by setting bit 31 of the
 * property length ("iBoot: fill me in"). The kernel's parser does not mask that
 * bit, so iBoot clears it on every property before the handover. Do the same.
 */
static uint8_t *a7_dt_clear_flags(uint8_t *p)
{
    uint32_t np = ldl_le_p(p), nc = ldl_le_p(p + 4);

    p += 8;
    while (np--) {
        uint32_t len = ldl_le_p(p + 32) & 0x7fffffff;

        stl_le_p(p + 32, len);
        p += 36 + ((len + 3) & ~3u);
    }
    while (nc--) {
        p = a7_dt_clear_flags(p);
    }
    return p;
}

/* Find a node by path ("chosen/memory-map"); returns a pointer to its header. */
static uint8_t *a7_dt_find_node(uint8_t *node, const char *path)
{
    uint32_t np = ldl_le_p(node), nc = ldl_le_p(node + 4);
    uint8_t *p = node + 8;
    size_t cl = strcspn(path, "/");

    if (path[0] == '\0') {
        return node;
    }
    while (np--) {
        uint32_t len;

        p += a7_dt_prop_name_len(p, &len);
    }
    while (nc--) {
        uint8_t *kid = p, *q = kid + 8;
        uint32_t knp = ldl_le_p(kid);
        char name[33] = "";

        while (knp--) {
            uint32_t len;

            if (!strncmp((char *)q, "name", 32)) {
                strncpy(name, (char *)q + 36, 32);
            }
            q += a7_dt_prop_name_len(q, &len);
        }
        if (strlen(name) == cl && !strncmp(name, path, cl)) {
            return a7_dt_find_node(kid, path[cl] ? path + cl + 1 : path + cl);
        }
        p = (uint8_t *)a7_dt_skip(kid);
    }
    return NULL;
}

/* Turn the first "MemoryMapReserved-N" placeholder of /chosen/memory-map into
 * a named entry {base, size}, as iBoot does for RAMDisk, Kernel, etc. */
static bool a7_dt_memory_map_add(uint8_t *root, const char *name, uint64_t base,
                                 uint64_t size)
{
    uint8_t *mm = a7_dt_find_node(root, "chosen/memory-map");
    uint32_t np;
    uint8_t *p;

    if (!mm) {
        warn_report("iPhone-5s: device tree has no chosen/memory-map");
        return false;
    }
    np = ldl_le_p(mm);
    p = mm + 8;
    while (np--) {
        uint32_t len;
        uint32_t step = a7_dt_prop_name_len(p, &len);

        if (!strncmp((char *)p, "MemoryMapReserved-", 18) && len == 16) {
            memset(p, 0, 32);
            pstrcpy((char *)p, 32, name);
            stq_le_p(p + 36, base);
            stq_le_p(p + 44, size);
            return true;
        }
        p += step;
    }
    warn_report("iPhone-5s: no free memory-map slot for %s", name);
    return false;
}

#define A7_FB_WIDTH   640
#define A7_FB_HEIGHT  1136
#define A7_FB_STRIDE  (A7_FB_WIDTH * 4)

/* Show the framebuffer named in boot_args; no display controller yet. */
static void a7_fb_update(void *opaque)
{
    S5L8960State *s = opaque;
    DisplaySurface *surface = qemu_console_surface(s->con);
    uint8_t *ram = memory_region_get_ram_ptr(MACHINE(s)->ram);

    if (!s->fb_pa) {
        return;
    }
    for (int y = 0; y < A7_FB_HEIGHT; y++) {
        memcpy(surface_data(surface) + y * surface_stride(surface),
               ram + s->fb_pa - A7_RAM_BASE + y * A7_FB_STRIDE, A7_FB_STRIDE);
    }
    dpy_gfx_update(s->con, 0, 0, A7_FB_WIDTH, A7_FB_HEIGHT);
}

static const GraphicHwOps a7_fb_ops = { .gfx_update = a7_fb_update };

/*
 * Memory-cache controller handshake. The driver writes the level it wants to
 * MCC + 0x830 bits [4:0], then polls + 0x834 until bits [9:5] and [25:21]
 * match it ([4:0] is read back as the current level). Report every request as
 * completed at once.
 */
static uint64_t a7_mcc_read(void *opaque, hwaddr addr, unsigned size)
{
    uint32_t request = *(uint32_t *)opaque;

    uint32_t level = request & 0x1f;

    return addr == 0 ? request : level | level << 5 | level << 21;
}

static void a7_mcc_write(void *opaque, hwaddr addr, uint64_t val,
                         unsigned size)
{
    if (addr == 0) {
        *(uint32_t *)opaque = val;
    }
}

static const MemoryRegionOps a7_mcc_ops = {
    .read = a7_mcc_read,
    .write = a7_mcc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

/* Overwrite a property's value in place when the length matches. */
static bool a7_dt_set(uint8_t *root, const char *path, const char *prop,
                      const void *val, uint32_t want)
{
    uint8_t *rec = a7_dt_find(root, path, prop);
    uint32_t len;

    if (!rec) {
        warn_report("iPhone-5s: device tree has no %s/%s", path, prop);
        return false;
    }
    a7_dt_prop_name_len(rec, &len);
    if (len != want) {
        warn_report("iPhone-5s: device tree %s/%s is %u bytes, not %u",
                    path, prop, len, want);
        return false;
    }
    memcpy(rec + 36, val, want);
    return true;
}

static bool a7_dt_set_u32(uint8_t *root, const char *path, const char *prop,
                          uint32_t v)
{
    uint8_t b[4];

    stl_le_p(b, v);
    return a7_dt_set(root, path, prop, b, 4);
}

static bool a7_dt_set_u64(uint8_t *root, const char *path, const char *prop,
                          uint64_t v)
{
    uint8_t b[8];

    stq_le_p(b, v);
    return a7_dt_set(root, path, prop, b, 8);
}

/*
 * Boot the iOS kernelcache directly, the way iBoot would hand it over, without
 * the SecureROM/iBoot (which are signed and encrypted). The kernel's own start
 * code (0xfffffff007087058) takes x0 = physical address of boot_args, reads
 * virtBase/physBase/memSize/topOfKernelData from it, and builds its page tables.
 */
static void a7_kernel_reset(void *opaque)
{
    S5L8960State *s = opaque;

    CPUARMState *env = &s->cpu[0]->env;

    cpu_set_pc(CPU(s->cpu[0]), s->kernel_entry_pa);
    env->xregs[0] = s->bootargs_pa;
    /*
     * State iBoot leaves behind: FP/SIMD enabled at EL1 (the kernel's early C
     * code uses NEON before it ever touches CPACR_EL1), and a resident EL3
     * monitor. The real A7 keeps Apple's KPP monitor at EL3 and the kernel
     * calls it with smc #0x11; here VBAR_EL3 points at a stub (see
     * a7_load_kernel) and SCR_EL3 makes EL1 AArch64 and non-secure.
     */
    env->cp15.cpacr_el1 = 3 << 20;
    env->cp15.scr_el3 = SCR_RW | SCR_NS;
    env->cp15.vbar_el[3] = s->monitor_pa;
    pstate_write(env, PSTATE_MODE_EL1h | PSTATE_D | PSTATE_A | PSTATE_I |
                      PSTATE_F);
    arm_rebuild_hflags(env);
}

static void a7_load_kernel(S5L8960State *s, MachineState *machine)
{
    const uint64_t ram_actual = machine->ram_size;
    const uint64_t ram = ram_actual - A7_CARVEOUT;   /* usable by the kernel */
    uint8_t *kfile, *dtfile, *kernel, *dt;
    gsize kfile_len, dtfile_len;
    const uint8_t *kpl, *dtpl;
    size_t kpl_len, dtpl_len, klen;
    uint64_t lowest = UINT64_MAX, highest = 0, entry_v = 0;
    uint32_t ncmds;
    const uint8_t *lc;
    uint8_t *bootargs;
    uint64_t ba_pa, dt_pa, top;
    GError *err = NULL;

    if (!machine->dtb) {
        error_report("iPhone-5s: -kernel needs -dtb (the DeviceTree .im4p)");
        exit(1);
    }
    if (!g_file_get_contents(machine->kernel_filename, (char **)&kfile,
                             &kfile_len, &err) ||
        !g_file_get_contents(machine->dtb, (char **)&dtfile, &dtfile_len,
                             &err)) {
        error_report("iPhone-5s: %s", err->message);
        exit(1);
    }

    /* kernelcache: IM4P -> complzss -> Mach-O */
    a7_im4p_payload(kfile, kfile_len, &kpl, &kpl_len);
    if (kpl_len > 8 && !memcmp(kpl, "complzss", 8)) {
        kernel = a7_lzss(kpl, kpl_len, &klen);
        if (!kernel) {
            error_report("iPhone-5s: cannot decompress the kernelcache");
            exit(1);
        }
    } else {
        kernel = g_memdup2(kpl, kpl_len);
        klen = kpl_len;
    }
    if (klen < 32 || ldl_le_p(kernel) != 0xfeedfacf) {
        error_report("iPhone-5s: kernel is not a 64-bit Mach-O");
        exit(1);
    }

    /* pass 1: extent and entry point */
    ncmds = ldl_le_p(kernel + 16);
    lc = kernel + 32;
    for (uint32_t i = 0; i < ncmds; i++, lc += ldl_le_p(lc + 4)) {
        uint32_t cmd = ldl_le_p(lc);

        if (cmd == 0x19) {
            uint64_t vm = ldq_le_p(lc + 24), vsz = ldq_le_p(lc + 32);

            if (vsz) {
                lowest = MIN(lowest, vm);
                highest = MAX(highest, vm + vsz);
            }
        } else if (cmd == 0x5) {
            entry_v = ldq_le_p(lc + 16 + 32 * 8);    /* ARM_THREAD_STATE64 pc */
        }
    }
    if (lowest < A7_KERNEL_VIRT_BASE || highest - A7_KERNEL_VIRT_BASE > ram) {
        error_report("iPhone-5s: kernel [0x%" PRIx64 ", 0x%" PRIx64 ") does "
                     "not fit above virtBase", lowest, highest);
        exit(1);
    }

    /* pass 2: copy each file-backed segment to phys = V - virtBase + physBase */
    lc = kernel + 32;
    for (uint32_t i = 0; i < ncmds; i++, lc += ldl_le_p(lc + 4)) {
        if (ldl_le_p(lc) == 0x19) {
            uint64_t vm = ldq_le_p(lc + 24), off = ldq_le_p(lc + 40);
            uint64_t fsz = ldq_le_p(lc + 48);
            char name[17] = "";

            if (!fsz) {
                continue;
            }
            if (off + fsz > klen) {
                error_report("iPhone-5s: truncated Mach-O segment");
                exit(1);
            }
            strncpy(name, (char *)lc + 8, 16);
            /* TEMPORARY, opt-in: no CPU driver registers yet, so
             * ml_get_max_cpus() would sleep for ever.  14G60 only. */
            if (s->force_one_cpu) {
                const struct { uint64_t va; uint32_t old, new; } fix[] = {
                    { 0xfffffff00718a95cULL, 0x54000160, 0x1400000b },
                    { 0xfffffff00718a998ULL, 0xb9400900, 0x52800020 }, /* return 1 */
                    /* skip IOSecureBSDRoot: no IOPlatformExpert service */
                    { 0xfffffff00735e854ULL, 0xf0ffe7e0, 0x52800015 },
                    { 0xfffffff00735e858ULL, 0x910df800, 0x14000026 },
                };
                /* With platform drivers a CPU registers by itself, and
                 * skipping the wait would publish 0 CPUs to userspace: only
                 * the secure-root patches (from index 2) apply then. */
                for (int k = s->platform_drivers ? 2 : 0;
                     k < ARRAY_SIZE(fix); k++) {
                    uint64_t d = fix[k].va - vm;
                    if (fix[k].va >= vm && d + 4 <= fsz &&
                        ldl_le_p(kernel + off + d) == fix[k].old) {
                        stl_le_p(kernel + off + d, fix[k].new);
                        info_report("iPhone-5s: forced-CPU patch at 0x%" PRIx64,
                                    fix[k].va);
                    }
                }
            }
            rom_add_blob_fixed(name, kernel + off, fsz,
                               A7_RAM_BASE + (vm - A7_KERNEL_VIRT_BASE));
        }
    }
    s->kernel_entry_pa = A7_RAM_BASE + (entry_v - A7_KERNEL_VIRT_BASE);

    /* boot_args, device tree, then topOfKernelData (page tables go there) */
    ba_pa = ROUND_UP(A7_RAM_BASE + (highest - A7_KERNEL_VIRT_BASE), A7_PAGE);
    dt_pa = ba_pa + A7_PAGE;

    a7_im4p_payload(dtfile, dtfile_len, &dtpl, &dtpl_len);
    dt = g_memdup2(dtpl, dtpl_len);
    {
        /* values iBoot would fill in; blank placeholders in the IPSW's tree */
        uint8_t seed[64];

        for (int i = 0; i < 64; i++) {
            seed[i] = (uint8_t)(i * 37 + 11);
        }
        a7_dt_set_u32(dt, "chosen", "chip-id", 0x8960);
        a7_dt_set_u32(dt, "chosen", "board-id", 0);
        a7_dt_set_u64(dt, "chosen", "unique-chip-id", 0x0123456789abcdefULL);
        a7_dt_set_u32(dt, "chosen", "debug-enabled", 1);
        if (s->platform_drivers) {
            /* Placeholder for the clock table iBoot would fill. */
            uint8_t clk[384];

            for (int k = 0; k < 96; k++) {
                stl_le_p(clk + k * 4, 24000000);
            }
            a7_dt_set(dt, "arm-io", "clock-frequencies", clk, sizeof(clk));
            if (s->ans) {
                /* iBoot reports where it preloaded the ANS firmware. */
                uint8_t base[8], len[8];

                stq_le_p(base, 0x83c000000ULL);
                stq_le_p(len, 0x200000);
                a7_dt_set(dt, "arm-io/ans/iop-ans-nub", "region-base", base, 8);
                a7_dt_set(dt, "arm-io/ans/iop-ans-nub", "region-size", len, 8);
            }
            {
                uint8_t vs0[8], vs1[64];
                /* SOC domain: a small index, not a frequency */
                stl_le_p(vs0, 1); stl_le_p(vs0 + 4, 900);
                for (int k = 0; k < 8; k++) {
                    stl_le_p(vs1 + k * 8, 300000000 + k * 142000000);
                    stl_le_p(vs1 + k * 8 + 4, 800 + k * 30);
                }
                a7_dt_set(dt, "arm-io/pmgr", "voltage-states0", vs0, 8);
                a7_dt_set(dt, "arm-io/pmgr", "voltage-states1", vs1, 64);
            }
        }
        if (s->platform_drivers) {
            /* iBoot passes the NVRAM image here. All zeros makes XNU's
             * partition walk loop for ever, so no platform nubs appear. */
            uint8_t nv[0x2000] = { 0 };
            const struct { uint8_t sig; const char *name; } part[] = {
                { 0x70, "common" }, { 0x7f, "wwwwwwwwwwww" },
            };

            for (int k = 0; k < ARRAY_SIZE(part); k++) {
                uint8_t *h = nv + k * 0x1000;
                unsigned sum;

                h[0] = part[k].sig;
                stw_le_p(h + 2, 0x1000 / 16);
                memcpy(h + 4, part[k].name, strlen(part[k].name));
                sum = h[0];
                for (int j = 2; j < 16; j++) {
                    sum += h[j];
                    sum = (sum & 0xff) + (sum >> 8);
                }
                h[1] = sum;
            }
            if (!a7_dt_set(dt, "chosen", "nvram-proxy-data", nv, sizeof(nv))) {
                warn_report("iPhone-5s: could not fill nvram-proxy-data");
            }
        }
        a7_dt_set(dt, "chosen", "random-seed", seed, 64);
        {
            char fw[256] = "iBoot-1704.10";

            a7_dt_set(dt, "chosen", "firmware-version", fw, 256);
        }
        /*
         * Clocks the kernel reads from cpu0 (all 8 bytes wide). 24 MHz is the
         * generic-timer rate the CPU model already uses; the rest are
         * plausible A7 values, only required to be non-zero for now.
         */
        a7_dt_set_u64(dt, "cpus/cpu0", "timebase-frequency", 24000000);
        a7_dt_set_u64(dt, "cpus/cpu0", "fixed-frequency", 24000000);
        a7_dt_set_u64(dt, "cpus/cpu0", "clock-frequency", 1296000000);
        a7_dt_set_u64(dt, "cpus/cpu0", "bus-frequency", 400000000);
        a7_dt_set_u64(dt, "cpus/cpu0", "memory-frequency", 800000000);
        a7_dt_set_u64(dt, "cpus/cpu0", "peripheral-frequency", 100000000);
        {
            uint64_t vram = A7_RAM_BASE + ram;
            uint64_t pram = vram + A7_VRAM_SIZE;
            uint64_t stram = pram + A7_PRAM_SIZE;
            uint8_t reg[16];

            stq_le_p(reg, vram);  stq_le_p(reg + 8, A7_VRAM_SIZE);
            a7_dt_set(dt, "vram", "reg", reg, 16);
            stq_le_p(reg, pram);  stq_le_p(reg + 8, A7_PRAM_SIZE);
            a7_dt_set(dt, "pram", "reg", reg, 16);
            stq_le_p(reg, stram); stq_le_p(reg + 8, A7_STRAM_SIZE);
            a7_dt_set(dt, "stram", "reg", reg, 16);
        }
    }
    a7_dt_clear_flags(dt);
    if (s->platform_drivers) {
        /* The I2C controllers are not modelled and their drivers panic on the
         * first transfer: spoil every string IOKit could match on. */
        static const char *const absent[] = { "arm-io/i2c0", "arm-io/i2c1" };

        for (int k = 0; k < ARRAY_SIZE(absent); k++) {
            uint8_t *node = a7_dt_find_node(dt, absent[k]), *p;
            uint32_t np;

            if (!node) {
                warn_report("iPhone-5s: no node %s", absent[k]);
                continue;
            }
            np = ldl_le_p(node);
            p = node + 8;
            while (np--) {
                uint32_t len, step = a7_dt_prop_name_len(p, &len);

                if ((!strncmp((char *)p, "compatible", 32) ||
                     !strncmp((char *)p, "name", 32) ||
                     !strncmp((char *)p, "device_type", 32)) && len) {
                    memset(p + 36, 'x', len - 1); /* every entry */
                }
                p += step;
            }
        }
    }
    s->monitor_pa = ROUND_UP(dt_pa + dtpl_len, A7_PAGE);
    {
        /*
         * Minimal EL3 monitor: a 0x800-byte vector table whose "synchronous,
         * lower EL, AArch64" entry (+0x400) returns 0 to the caller. Every
         * other entry spins so a stray exception is easy to spot.
         */
        uint8_t *vec = g_malloc0(A7_PAGE);

        for (int i = 0; i < 16; i++) {
            stl_le_p(vec + i * 0x80, 0x14000000);        /* b . */
        }
        stl_le_p(vec + 0x400, 0xd2800000);               /* mov x0, #0 */
        stl_le_p(vec + 0x404, 0xd69f03e0);               /* eret */
        rom_add_blob_fixed("a7.monitor", vec, A7_PAGE, s->monitor_pa);
    }
    top = s->monitor_pa + A7_PAGE;

    if (machine->initrd_filename) {
        uint8_t *rfile;
        gsize rlen;
        const uint8_t *rpl;
        size_t rpl_len;
        uint64_t rd_pa = top;

        if (!g_file_get_contents(machine->initrd_filename, (char **)&rfile,
                                 &rlen, &err)) {
            error_report("iPhone-5s: %s", err->message);
            exit(1);
        }
        if (a7_im4p_encrypted(rfile, rlen)) {
            error_report("iPhone-5s: %s is an encrypted IM4P (it has a key "
                         "bag); this emulator has no keys, so it cannot be "
                         "used as a ramdisk", machine->initrd_filename);
            exit(1);
        }
        a7_im4p_payload(rfile, rlen, &rpl, &rpl_len);
        rom_add_blob_fixed("a7.ramdisk", rpl, rpl_len, rd_pa);
        a7_dt_memory_map_add(dt, "RAMDisk", rd_pa, ROUND_UP(rpl_len, A7_PAGE));
        top = ROUND_UP(rd_pa + rpl_len, A7_PAGE);
        info_report("iPhone-5s: ramdisk %zu bytes at pa=0x%" PRIx64, rpl_len,
                    rd_pa);
    }

    /* Copy the tree only now: rom_add_blob_fixed() snapshots it, and the
     * ramdisk code above still edits it. */
    rom_add_blob_fixed("a7.devicetree", dt, dtpl_len, dt_pa);

    /* boot_args (XNU pexpert/arm64/boot.h, revision 2 / version 2) */
    bootargs = g_malloc0(A7_PAGE);
    stw_le_p(bootargs + 0, 2);                     /* Revision */
    stw_le_p(bootargs + 2, 2);                     /* Version */
    stq_le_p(bootargs + 8, A7_KERNEL_VIRT_BASE);   /* virtBase */
    stq_le_p(bootargs + 16, A7_RAM_BASE);          /* physBase */
    stq_le_p(bootargs + 24, ram);                  /* memSize */
    stq_le_p(bootargs + 32, top);                  /* topOfKernelData */
    if (s->screen) {
        QEMU_BUILD_BUG_ON(A7_FB_STRIDE * A7_FB_HEIGHT > A7_VRAM_SIZE);
        s->fb_pa = A7_RAM_BASE + ram;              /* the vram carve-out */
        stq_le_p(bootargs + 40, s->fb_pa);         /* Video.v_baseAddr */
        stq_le_p(bootargs + 48, 0);                /* v_display: 0 = text console */
        stq_le_p(bootargs + 56, A7_FB_STRIDE);     /* v_rowBytes */
        stq_le_p(bootargs + 64, A7_FB_WIDTH);      /* v_width */
        stq_le_p(bootargs + 72, A7_FB_HEIGHT);     /* v_height */
        stq_le_p(bootargs + 80, 32);               /* v_depth */
        info_report("iPhone-5s: screen framebuffer at pa=0x%" PRIx64, s->fb_pa);
    }
    /* Video at +40 (zero: no framebuffer yet), machineType at +88 */
    stq_le_p(bootargs + 96, A7_KERNEL_VIRT_BASE + (dt_pa - A7_RAM_BASE));
    stl_le_p(bootargs + 104, dtpl_len);            /* deviceTreeLength */
    pstrcpy((char *)bootargs + 108, 608,
            machine->kernel_cmdline ? machine->kernel_cmdline
                                    : "-v serial=3 debug=0x14e cpus=1");
    stq_le_p(bootargs + 720, 0);                   /* bootFlags */
    stq_le_p(bootargs + 728, ram_actual);          /* memSizeActual */
    rom_add_blob_fixed("a7.bootargs", bootargs, A7_PAGE, ba_pa);
    s->bootargs_pa = ba_pa;

    info_report("iPhone-5s: kernel entry pa=0x%" PRIx64 ", boot_args pa=0x%"
                PRIx64 ", device tree pa=0x%" PRIx64 ", top=0x%" PRIx64,
                s->kernel_entry_pa, ba_pa, dt_pa, top);
    qemu_register_reset(a7_kernel_reset, s);
}

static void a7_init(MachineState *machine)
{
    S5L8960State *s = S5L8960_MACHINE(machine);
    MemoryRegion *sysmem = get_system_memory();

    /* Anything not claimed below falls through to the logging catch-all. */
    memory_region_init_io(&s->unimplemented, OBJECT(s), &a7_unimp_ops, s,
                          "a7.unimplemented", A7_ADDR_SPACE);
    memory_region_add_subregion_overlap(sysmem, 0, &s->unimplemented, -1);

    if (s->ans && s->nand_path && *s->nand_path) {
        a7_nand_open(s);
    }
    if (s->ans) {
        memory_region_init_io(&s->akf_iomem, OBJECT(s), &a7_akf_ops, s,
                              "a7.akf", 0x2000);
        memory_region_add_subregion_overlap(sysmem, A7_AKF_BASE,
                                            &s->akf_iomem, 1);
    }

    memory_region_init_io(&s->mcc_iomem, OBJECT(s), &a7_mcc_ops,
                          &s->mcc_request, "a7.mcc", 8);
    memory_region_add_subregion_overlap(sysmem, 0x200000830ULL,
                                        &s->mcc_iomem, 1);

    memory_region_init_io(&s->clk, OBJECT(s), &a7_clk_ops, s, "a7.clk",
                          A7_CLK_SIZE);
    memory_region_add_subregion_overlap(sysmem, A7_CLK_BASE, &s->clk, 1);

    for (int i = 0; i < A7_PS_SIZE / 4; i++) {
        s->ps_regs[i] = 0xf;                     /* reset: ON */
    }
    memory_region_init_io(&s->ps, OBJECT(s), &a7_ps_ops, s, "a7.ps",
                          A7_PS_SIZE);
    memory_region_add_subregion_overlap(sysmem, A7_PS_BASE, &s->ps, 1);

    memory_region_init_io(&s->aic, OBJECT(s), &a7_aic_ops, s, "a7.aic",
                          A7_AIC_SIZE);
    memory_region_add_subregion_overlap(sysmem, A7_AIC_BASE, &s->aic, 1);
    memory_region_init_io(&s->anc, OBJECT(s), &a7_anc_ops, s, "a7.anc",
                          A7_ANC_SIZE);
    memory_region_add_subregion_overlap(sysmem, A7_ANC_BASE, &s->anc, 1);

    memory_region_init_io(&s->mbox, OBJECT(s), &a7_mbox_ops, s, "a7.mbox",
                          A7_MBOX_SIZE);
    memory_region_add_subregion_overlap(sysmem, A7_MBOX_BASE, &s->mbox, 1);

    {
        /* Same hardware IP and the same model as the A6 machine's USB. */
        uint32_t hwcfg[] = {0, 0x7a8f60d0, 0x082000e8, 0x01f08024};
        DeviceState *usb = ipod_touch_init_usb_otg(
            qemu_allocate_irq(a7_irq_set, s, A7_USB_IRQ), hwcfg);
        synopsys_usb_state *otg = S5L8900USBOTG(usb);

        synopsys_usb_set_tcp_addr(otg, s->usb_tcp_addr);
        otg->builtin_host = !otg->server_host && !getenv("IT_USB_TCP");
        sysbus_realize_and_unref(SYS_BUS_DEVICE(usb), &error_fatal);
        memory_region_add_subregion_overlap(sysmem, A7_USB_BASE, &otg->iomem,
                                            1);
    }

    s->anc_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, a7_anc_complete, s);

    memory_region_add_subregion(sysmem, A7_RAM_BASE, machine->ram);
    if (s->screen) {
        s->con = graphic_console_init(NULL, 0, &a7_fb_ops, s);
        qemu_console_resize(s->con, A7_FB_WIDTH, A7_FB_HEIGHT);
    }

    /* The SecureROM region must exist for rom_add_file_fixed to fill it. */
    memory_region_init_rom(&s->rom, NULL, "a7.securerom", A7_ROM_SIZE,
                           &error_fatal);
    memory_region_add_subregion(sysmem, A7_ROM_BASE, &s->rom);

    memory_region_init_ram(&s->sram, NULL, "a7.sram", A7_SRAM_SIZE,
                           &error_fatal);
    memory_region_add_subregion(sysmem, A7_SRAM_BASE, &s->sram);
    /*
     * The USB core's DMA registers hold 32-bit addresses, but the ROM's
     * buffers live in SRAM at 0x1_8008_xxxx: the controller DMAs to
     * 0x0_8008_xxxx (seen in the log as writes with PC=0). Fixture: alias that
     * low window onto the SRAM so those transfers land in the buffer.
     */
    memory_region_init_alias(&s->sram_dma, NULL, "a7.sram-dma", &s->sram, 0,
                             A7_SRAM_SIZE);
    memory_region_add_subregion_overlap(sysmem, A7_SRAM_BASE & 0xffffffffULL,
                                        &s->sram_dma, 1);

    if (s->bootrom) {
        if (rom_add_file_fixed(s->bootrom, A7_ROM_BASE, -1) < 0) {
            error_report("iPhone-5s: cannot load bootrom '%s'", s->bootrom);
            exit(1);
        }
    } else if (!machine->kernel_filename) {
        warn_report("iPhone-5s: no bootrom= or -kernel given; the CPU will "
                    "run nothing (the catch-all logs what it fetches)");
    }

    for (int i = 0; i < 2; i++) {
        Object *cpu = object_new(machine->cpu_type);

        s->cpu[i] = ARM_CPU(cpu);
        object_property_set_link(cpu, "memory", OBJECT(sysmem), &error_abort);
        object_property_set_int(cpu, "cntfrq", A7_CNTFRQ, &error_abort);
        object_property_set_int(cpu, "rvbar", A7_ROM_BASE, &error_abort);
        /* Core 1 is started by the kernel through the power manager. */
        object_property_set_bool(cpu, "start-powered-off", i != 0,
                                 &error_abort);
        qdev_realize(DEVICE(cpu), NULL, &error_fatal);
        object_unref(cpu);

        /*
         * Wiring taken from the A6 machine: the ARM generic timers (physical
         * and virtual) are OR'd together and drive the core's FIQ line. The
         * SecureROM arms CNTP_TVAL and then sleeps in wfi, so without this
         * nothing can ever wake it.
         */
        DeviceState *timers = qdev_new(TYPE_OR_IRQ);

        qdev_prop_set_uint16(timers, "num-lines", 2);
        qdev_realize_and_unref(timers, NULL, &error_fatal);
        qdev_connect_gpio_out(DEVICE(s->cpu[i]), GTIMER_PHYS,
                              qdev_get_gpio_in(timers, 0));
        qdev_connect_gpio_out(DEVICE(s->cpu[i]), GTIMER_VIRT,
                              qdev_get_gpio_in(timers, 1));
        qdev_connect_gpio_out(timers, 0,
                              qdev_get_gpio_in(DEVICE(s->cpu[i]), ARM_CPU_FIQ));
    }

    exynos4210_uart_create(A7_UART0_BASE, 256, 0, serial_hd(0),
                           qemu_allocate_irq(a7_irq_set, s, A7_UART0_IRQ),
                           true);

    if (machine->kernel_filename) {
        a7_load_kernel(s, machine);
    }
}

static char *a7_get_bootrom(Object *obj, Error **errp)
{
    return g_strdup(S5L8960_MACHINE(obj)->bootrom);
}

static void a7_set_bootrom(Object *obj, const char *value, Error **errp)
{
    S5L8960State *s = S5L8960_MACHINE(obj);

    g_free(s->bootrom);
    s->bootrom = g_strdup(value);
}

static char *a7_get_usb_tcp(Object *obj, Error **errp)
{
    return g_strdup(S5L8960_MACHINE(obj)->usb_tcp_addr);
}

static void a7_set_usb_tcp(Object *obj, const char *value, Error **errp)
{
    S5L8960State *s = S5L8960_MACHINE(obj);

    g_free(s->usb_tcp_addr);
    s->usb_tcp_addr = g_strdup(value);
}

static bool a7_get_force_one_cpu(Object *obj, Error **errp)
{
    return S5L8960_MACHINE(obj)->force_one_cpu;
}

static void a7_set_force_one_cpu(Object *obj, bool value, Error **errp)
{
    S5L8960_MACHINE(obj)->force_one_cpu = value;
}

static bool a7_get_platform_drivers(Object *obj, Error **errp)
{
    return S5L8960_MACHINE(obj)->platform_drivers;
}

static void a7_set_platform_drivers(Object *obj, bool value, Error **errp)
{
    S5L8960_MACHINE(obj)->platform_drivers = value;
}

static bool a7_get_screen(Object *obj, Error **errp)
{
    return S5L8960_MACHINE(obj)->screen;
}

static void a7_set_screen(Object *obj, bool value, Error **errp)
{
    S5L8960_MACHINE(obj)->screen = value;
}

static bool a7_get_ans(Object *obj, Error **errp)
{
    return S5L8960_MACHINE(obj)->ans;
}

static void a7_set_ans(Object *obj, bool value, Error **errp)
{
    S5L8960_MACHINE(obj)->ans = value;
}

static char *a7_get_nand(Object *obj, Error **errp)
{
    return g_strdup(S5L8960_MACHINE(obj)->nand_path);
}

static void a7_set_nand(Object *obj, const char *value, Error **errp)
{
    S5L8960State *s = S5L8960_MACHINE(obj);

    g_free(s->nand_path);
    s->nand_path = g_strdup(value);
}

static void a7_class_init(ObjectClass *klass, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(klass);

    mc->desc = "iPhone 5s (N51AP/N53AP, S5L8960/A7) bring-up skeleton";
    mc->init = a7_init;
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("apple-cyclone");
    mc->default_cpus = 2;
    mc->max_cpus = 2;
    mc->default_ram_size = A7_RAM_SIZE;
    mc->default_ram_id = "a7.dram";
    object_class_property_add_str(klass, "nand", a7_get_nand, a7_set_nand);
    object_class_property_add_bool(klass, "ans", a7_get_ans, a7_set_ans);
    object_class_property_add_bool(klass, "screen",
                                   a7_get_screen, a7_set_screen);
    object_class_property_add_bool(klass, "platform-drivers",
                                   a7_get_platform_drivers,
                                   a7_set_platform_drivers);
    object_class_property_add_bool(klass, "force-one-cpu",
                                   a7_get_force_one_cpu,
                                   a7_set_force_one_cpu);
    object_class_property_set_description(klass, "force-one-cpu",
        "Temporary: patch the iOS 10.3.3 (14G60) kernel to assume one CPU");
    object_class_property_add_str(klass, "bootrom", a7_get_bootrom,
                                  a7_set_bootrom);
    object_class_property_add_str(klass, "usb-tcp-addr", a7_get_usb_tcp,
                                  a7_set_usb_tcp);
    object_class_property_set_description(klass, "usb-tcp-addr",
        "host USB bridge address host:port (default: built-in test host)");
    object_class_property_set_description(klass, "bootrom",
        "S5L8960X SecureROM image, loaded at 0x100000000 (supplied by you)");
}

static const TypeInfo a7_machine = {
    .name = TYPE_S5L8960_MACHINE,
    .parent = TYPE_MACHINE,
    .interfaces = arm_machine_interfaces,
    .instance_size = sizeof(S5L8960State),
    .class_init = a7_class_init,
};

static void a7_register_types(void)
{
    type_register_static(&a7_machine);
}
type_init(a7_register_types)
