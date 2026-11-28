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

struct S5L8960State {
    MachineState parent_obj;
    ARMCPU *cpu[2];
    MemoryRegion rom;
    MemoryRegion sram;
    MemoryRegion unimplemented;
    char *bootrom;
    unsigned logged;
};

/*
 * Catch-all for everything not modelled: reads return 0, and the first
 * A7_LOG_LIMIT accesses are logged with the guest PC. This region is the
 * bring-up tool: its log is the list of blocks left to model.
 */
static uint64_t a7_unimp_read(void *opaque, hwaddr offset, unsigned size)
{
    S5L8960State *s = opaque;

    if (s->logged++ < A7_LOG_LIMIT) {
        qemu_log_mask(LOG_UNIMP, "A7 unimplemented read  0x%09" HWADDR_PRIx
                      " size %u PC=0x%" PRIx64 "\n", offset, size,
                      current_cpu ? ARM_CPU(current_cpu)->env.pc : 0);
    }
    return 0;
}

static void a7_unimp_write(void *opaque, hwaddr offset, uint64_t value,
                           unsigned size)
{
    S5L8960State *s = opaque;

    if (s->logged++ < A7_LOG_LIMIT) {
        qemu_log_mask(LOG_UNIMP, "A7 unimplemented write 0x%09" HWADDR_PRIx
                      " = 0x%" PRIx64 " size %u PC=0x%" PRIx64 "\n", offset,
                      value, size,
                      current_cpu ? ARM_CPU(current_cpu)->env.pc : 0);
    }
}

static const MemoryRegionOps a7_unimp_ops = {
    .read = a7_unimp_read,
    .write = a7_unimp_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 8,
};

static void a7_init(MachineState *machine)
{
    S5L8960State *s = S5L8960_MACHINE(machine);
    MemoryRegion *sysmem = get_system_memory();

    /* Anything not claimed below falls through to the logging catch-all. */
    memory_region_init_io(&s->unimplemented, OBJECT(s), &a7_unimp_ops, s,
                          "a7.unimplemented", A7_ADDR_SPACE);
    memory_region_add_subregion_overlap(sysmem, 0, &s->unimplemented, -1);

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
