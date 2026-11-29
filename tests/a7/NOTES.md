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

## Where it stops now
The CPU executes `wfi` in the ROM's idle function (0x1000004e0) and sleeps. It
needs an interrupt, so the next work is an interrupt controller and a timer.
0x20E100000 is touched early and is a candidate for the interrupt controller
(it was the AIC base on the A6), but that is a guess to check against the
ROM's accesses and the device tree, not a fact.

## Known assumptions still unverified
SecureROM base 0x1_0000_0000 and SRAM base 0x1_8000_0000 worked for this ROM.
DRAM base 0x8_0000_0000 and the 1 GiB size are unverified (the ROM has not
touched DRAM yet). MIDR_EL1 is a placeholder.
