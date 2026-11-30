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
#include "hw/arm/machines-qom.h"
#include "system/address-spaces.h"
#include "system/system.h"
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

static void a7_init(MachineState *machine)
{
    S5L8960State *s = S5L8960_MACHINE(machine);
    MemoryRegion *sysmem = get_system_memory();

    /* Anything not claimed below falls through to the logging catch-all. */
    memory_region_init_io(&s->unimplemented, OBJECT(s), &a7_unimp_ops, s,
                          "a7.unimplemented", A7_ADDR_SPACE);
    memory_region_add_subregion_overlap(sysmem, 0, &s->unimplemented, -1);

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
    } else {
        warn_report("iPhone-5s: no bootrom= given; the CPU will run "
                    "nothing (the catch-all logs what it fetches)");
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
