# A7 (iPhone 5s) bring-up notes

Findings from running a real S5L8960X SecureROM (iBoot-1704.10, 128 KiB,
supplied locally, never committed) through the `iPhone-5s` machine. Everything
below was read from the ROM's own code and the machine's access log. Nothing
here is from Apple documentation, and the register meanings are inferences.

## How to reproduce
    qemu-system-aarch64 -M iPhone-5s,bootrom=<ROM> -display none -monitor none \
        -serial none -d unimp,guest_errors -D a7.log
The log collapses repeated identical accesses ("same access repeated N times").
A line like that at the end of the log is a poll loop = the next block to model.

## Results so far (in the order the ROM exposed them)
1. First call (0x100005ec0) read-modify-writes S3_0_C15_C5_0, setting bits
   44 and 45. Apple implementation-defined register. Now plain logged storage
   (all of S3_0_C15_Cm_Op2, op1=0, is stubbed this way in apple-cyclone).
2. The ROM writes VBAR_EL3: the A7 SecureROM runs at EL3. The first CPU model
   wrongly removed EL3. Fixed. EL2 is still left out (nothing needed it yet).
3. I/O block starts at 0x2_0000_0000 (matches the initial guess).
4. 0x20E000000 + n*0x1000, n=0,2..5: PLL-like. Set bit 27, wait bit 25;
   later set bit 31 (and 29), wait bit 30; later write 0x0a001010, wait bit 25.
   Fixture: locked follows enable, ready follows start.
5. 0x20E010200..: writes 0x80000001 and waits for bit 30 to CLEAR. Reads of an
   unmodelled register return 0, which already satisfies it.
6. 0x20E020000..: power-state registers (target bits 3:0, actual bits 7:4).
   0x20E020268 must reset to ON (0xf) or the ROM waits forever. Fixture:
   reset 0xf, actual mirrors target.
7. After clocks/power the ROM touches (not yet modelled, logged only):
   0x202220000, 0x20E01C000, 0x20E032000, 0x20E300000, 0x20E029000/2A000,
   0x202240000, 0x20C900000, 0x20E100000/103000/104000, 0x20A080000/84000/88000/
   8C000, 0x20C000000.

8. Interrupt controller at 0x20E100000 is AIC v1, the same register layout the
   A6 machine models: +0x10 global enable, +0x3000+4n destination, +0x4100/
   +0x4180 mask set/clear (six words, 192 sources), +0x2004 acknowledge
   (returns 0x10000|irq and masks the source). The ROM routes sources 136..139
   to core 0 and unmasks them. The AP-side logic was ported from s5l8950.c.
9. Generic timers (physical + virtual) are OR'd to the core's FIQ line, as in
   the A6 machine. The ROM has not armed CNTP yet, so no FIQ has fired.
10. NAND controller, four channels 0x4000 apart from 0x20A080000. Sources
    136+n are the channel interrupts. Handler at 0x100003124 reads channel
    status at +0x8 and writes it back (write-1-to-clear); status bit 0 with
    bits 1 and 22 clear is the "command complete" path, bit 3 counts errors.
    Fixture: a write of 1 to channel register 0 sets status bit 0 and raises
    the channel interrupt. The ROM sends four commands (0x1, 0x5, 0xd and one
    with 0x204138 in +0x4), takes four IRQs, and the NAND channel init passes.

11. NAND command data phases. The handler (0x100003124) reads channel status
    at +0x8: bit 0 RX ready, bit 1 TX has room (bits 10:6 = TX fill), bits
    15:11 = RX fill level. It copies min(level, remaining) bytes through the
    FIFO registers (+0x20 RX, TX register address held in the channel table)
    and only signals the waiting task when a buffer is complete. Command word
    (+0x4) bit 8 is set while a command is in flight and cleared by the
    handler on completion. Fixture: after a start write the status is set to
    0xf803 after 20 us, and the interrupt is re-raised while bit 8 stays set.
    The RX FIFO returns zeros, so the NAND "ID" reads as 0: no usable NAND.
12. Completion must be DELAYED. The data-read routine writes the start bit
    (reg 0) first and the command word (+0x4) a few instructions later;
    raising the interrupt synchronously ran the handler too early and the ROM
    then waited forever.
13. 64-bit accesses. The ROM uses 8-byte loads/stores on several blocks. A
    fixture declaring a 4-byte maximum raised a Data Abort, which sent the ROM
    to its panic path and a reset. All fixtures now accept 8 bytes (split).
14. Mailbox-like block at 0x20D001000 (guess: Secure Enclave mailbox): 64-bit
    send word at +0x10 (the ROM sends 0x170ff), 64-bit receive word at +0x38,
    status +0x08 (bit 16 = send full) and +0x20 (bit 17 = receive empty). IRQ
    47 is routed to core 0. Fixture: never full, always empty. No reply ever
    comes; the ROM times out and continues.
15. Reset block at 0x20E027000: the ROM's reset routine (0x100000ebc) writes
    +0xc=0, +4=1, +0=0x80000000, +0xc=4, +0=0 and then spins at 0x100008964.
    Not modelled; seeing these writes means the ROM decided to reset.
16. USB at 0x20C100000, AIC source 162, is a Synopsys DWC2 OTG core in device
    mode: +0x10 GRSTCTL (write 1, poll bit 0 clear, then bit 31), +0x0c GUSBCFG,
    +0x08 GAHBCFG (0x2f), +0x14 write all ones, +0x18 GINTMSK (0x3000 =
    reset+enumdone), endpoint interrupt clears at +0x908.. and +0xb08... The
    A6 machine drives the same IP with the S5L8900 OTG model, reused here
    (GHWCFG1..4 are the A6's and unverified for the A7).
17. The core's DMA registers are 32-bit; the ROM's buffers are in SRAM at
    0x1_8008_xxxx and the core DMAs to 0x0_8008_xxxx. Fixture: alias that low
    window onto the SRAM.

## Where it stops now
The ROM enumerates as a USB device and the built-in test host reports
"device configured (configuration value 1)": the A7 SecureROM is in DFU mode
(no bootable NAND was found, so it falls back to USB). It then waits for a
host to send an image. Run with a bridged host to talk to it from outside:
    -M iPhone-5s,bootrom=<ROM>,usb-tcp-addr=127.0.0.1:1235
Next things to try, in order:
- Confirm DFU by logging the descriptors the ROM returns (VID/PID, DFU
  interface) from the USB model's trace.
- Provide a host that can send the first-stage loader over DFU. The ROM will
  verify the image's signature itself, so a genuine IPSW iBoot is needed.
- Model the Secure Enclave mailbox reply (item 14) only if the ROM needs it
  after receiving an image; it has not so far.
- Still unmodelled but harmless so far: 0x20E300000 (+0x120..0x12C and a
  large table), 0x20E010000, 0x202220000, 0x20E029000/0x20E02A000,
  0x202240000, 0x20C000000, 0x20E032000, 0x20E01C000, the AIC page +0x1020
  (a long timeout loop at 0x10000a2fc).


## Direct-kernel boot of iOS 10.3.3 (14G60) on the iPhone 5s: how far it gets
Run (needs the kernelcache and device tree from your own IPSW; never commit them):
    qemu-system-aarch64 -M iPhone-5s -kernel kernelcache.release.iphone6 \
        -dtb DeviceTree.n51ap.im4p -append "-v serial=3 debug=0x14e cpus=1" \
        -display none -monitor none -serial stdio

Result: the real XNU 3789.70.16 kernel (RELEASE_ARM64_S5L8960X) starts, enables
its MMU, parses the device tree, runs its scheduler (100 Hz FIQ timer ticks),
starts IOKit and prints, on uart0:
    iBoot version: iBoot-1704.10
    AppleKeyStore starting (BUILT: Jun 15 2017 18:52:51)
    AppleCredentialManager::start called
then idles forever: it has no root device (no ramdisk, no storage).

Facts established, each by running the real kernel and reading its own code:
18. The kernelcache (IM4P, "complzss", LZSS, adler32-checked) and the
    DeviceTree (IM4P, raw) are NOT encrypted. 23.6 MB Mach-O, arm64, entry
    0xfffffff007085070 (a branch to _start at 0xfffffff007087058), linked with
    its prelinked kexts below __TEXT.
19. Handover (what iBoot does): x0 = physical address of boot_args; the kernel
    reads virtBase(+8) physBase(+16) memSize(+24) topOfKernelData(+32) and
    builds its page tables at topOfKernelData. Layout used: physBase =
    0x800000000, virtBase = 0xfffffff006000000 (2 MB aligned, below the lowest
    segment), every segment at phys = V - virtBase + physBase; boot_args,
    device tree, EL3 monitor page, then topOfKernelData. deviceTreeP is a
    virtual address (virtBase + offset). Revision 2 / Version 2 worked.
20. The device tree's placeholder properties have bit 31 set in their length.
    The kernel's parser does not mask it (it jumped 2 GB away). iBoot clears it
    on every property; so does the loader.
21. Frequencies in /cpus/cpu0 are 8-byte properties (timebase, clock, fixed,
    bus, memory, peripheral). Zero timebase panics: "rtclock timebase_callback:
    invalid constant". /chosen chip-id, board-id, unique-chip-id, random-seed,
    debug-enabled, firmware-version are filled in.
22. iBoot carves vram, pram and stram out of the TOP of DRAM and describes them
    in the tree; boot_args memSize stops below them while memSizeActual is the
    full DRAM. The kernel maps pram and reads a header from it; an unknown
    header just clears the region. (Placeholder base/size of zero faulted.)
23. CPACR_EL1.FPEN must be enabled at entry (early C code uses NEON).
24. The kernel uses 34 distinct Apple implementation-defined registers across
    S3_0..S3_6_C15_* (HID family and more); op1 4..6 are accessible from EL1 on
    Apple cores, which QEMU's op1 permission check forbids, hence the
    ARM_CP_APPLE_ANY_EL1 flag. Stubs are marked ARM_CP_OVERRIDE so any real
    definition wins.
25. The kernel makes one secure-monitor call, `smc #0x11` (0xfffffff007087b94,
    a two-instruction wrapper): Apple's KPP monitor on A7..A9, resident at EL3.
    The CPU keeps EL3; a stub vector table (SMC from lower EL = "mov x0,#0;
    eret") is installed at VBAR_EL3. Returning 0 was accepted.
26. Serial: uart0 is a Samsung UART at 0x20a0a0000, interrupt 140 (device
    tree); the engine's existing exynos4210 UART model works unchanged.
27. The restore ramdisk of 14G60 (058-74940-063.dmg, 41,578,523 bytes) is an
    IM4P of type "rdsk": 27 header bytes then one 41,578,496-byte OCTET STRING,
    no key bag, no compression marker, payload begins with zeros (the first
    sectors of a raw HFS+ volume). It is NOT encrypted, so it can be loaded as
    is: -initrd 058-74940-063.dmg with boot-arg rd=md0. The loader refuses an
    IM4P that carries a key bag, and adds a "RAMDisk" entry to
    /chosen/memory-map (it renames the first MemoryMapReserved-N slot).

## Next for the kernel boot
- It waits for a root device. Options, in order of effort:
  a) the restore ramdisk (058-74940-063.dmg, 41 MB, HFS+, unencrypted, see
     27) via -initrd and rd=md0: implemented, untested with the real image;
  b) real storage: /ans (an IOP + RTKit-style protocol, firmware preloaded by
     iBoot and not in the IPSW) and an APFS root: large.
- Watch for the Secure Enclave (/sep mailbox at 0x20d000000): the kernel will
  probe it; the current mailbox fixture never replies.
- Unmodelled hardware shows in the log (-d unimp): so far the kernel has made
  no MMIO access at all before idling.

## Known assumptions still unverified
SecureROM base 0x1_0000_0000 and SRAM base 0x1_8000_0000 worked for this ROM.
DRAM base 0x8_0000_0000 and the 1 GiB size are unverified (the ROM has not
touched DRAM yet). Only core 0 and AIC sources routed to core 0 are modelled;
IPIs are not. MIDR_EL1 is a placeholder.
