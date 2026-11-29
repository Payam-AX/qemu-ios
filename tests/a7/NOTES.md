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

## Where it stops now
After the four NAND interrupts the ROM's scheduler idles in `wfi`
(0x1000004e0, called from 0x1000092c8) and no further exception arrives. No
CNTP timer is armed and no further hardware access is made. It looks like a
wait for an external event (the shape fits USB/DFU with nothing to boot), but
that is an inference: no USB block has been seen touched yet.

Next things to try, in order:
- Look at what the ROM's boot task decides after NAND init (follow the code
  from the scheduler, 0x100008ecc, and the "Reading LLB" path).
- Model the still-unmodelled blocks it touches: 0x20E300000 (+0x120..0x12C),
  0x20E010000 (divider-like, written 0x80000001), 0x202220000 (64-bit values
  as lo/hi pairs), 0x20E029000/0x20E02A000 (read-only so far), 0x202240000,
  0x20C900000, 0x20C000000, 0x20E032000, 0x20E01C000.
- If the ROM is waiting for USB, find the USB block (watch for a new page the
  ROM touches) before anything else.

## Known assumptions still unverified
SecureROM base 0x1_0000_0000 and SRAM base 0x1_8000_0000 worked for this ROM.
DRAM base 0x8_0000_0000 and the 1 GiB size are unverified (the ROM has not
touched DRAM yet). Only core 0 and AIC sources routed to core 0 are modelled;
IPIs are not. MIDR_EL1 is a placeholder.
