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
#include "hw/core/boards.h"
#include "hw/core/loader.h"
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

struct S5L8960State {
    MachineState parent_obj;
    ARMCPU *cpu[2];
    MemoryRegion rom;
    MemoryRegion sram;
    MemoryRegion unimplemented;
    MemoryRegion clk;
    MemoryRegion ps;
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
    .valid.max_access_size = 4,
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
    .valid.max_access_size = 4,
};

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

    memory_region_add_subregion(sysmem, A7_RAM_BASE, machine->ram);

    /* The SecureROM region must exist for rom_add_file_fixed to fill it. */
    memory_region_init_rom(&s->rom, NULL, "a7.securerom", A7_ROM_SIZE,
                           &error_fatal);
    memory_region_add_subregion(sysmem, A7_ROM_BASE, &s->rom);

    memory_region_init_ram(&s->sram, NULL, "a7.sram", A7_SRAM_SIZE,
                           &error_fatal);
    memory_region_add_subregion(sysmem, A7_SRAM_BASE, &s->sram);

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
