# stage0/qcom — Qualcomm SM6125 (trinket) chainloader

Target: Xiaomi Redmi Note 8 (`ginkgo`). Build with `make SOC=qcom`.

## Why this is a copy, not an abstraction

`stage0/aarch64` is the MediaTek port. It works — it boots the OPPO A16 — but
that phone is gone, so its code **cannot be tested any more**. Restructuring
2,716 lines of `kernel_payload_main.c` (515 MediaTek references) into a platform
abstraction, with no way to run half the result, is how a working port quietly
rots.

So the SoC-neutral parts were **copied** rather than shared: ext2, the FDT
patcher, extlinux parsing and zlib all arrived here with ~zero MediaTek
references and needed only three edits. MediaTek stays frozen. If an A16 ever
turns up, unifying is easy; until then, duplication is the cheaper mistake.

## The porting seam

Everything the ported code needs from a SoC is one function:

```c
int mk_stage0_storage_read_sector(uint64_t lba, uint8_t *out512);
```

That is why ext2/FDT/extlinux moved without modification.

## What ABL gives us for free

ABL is UEFI-based, but it **exits UEFI before jumping here** — we are entered
with the ARM64 Linux boot protocol (`x0` = FDT), not as an EFI application. That
rules out writing this as a UEFI app, but it also means ABL has already brought
up clocks, regulators, DDR and the eMMC card. It had to: it read the boot image
we are running from off that card.

So `qcom_storage.c` deliberately **does not re-initialise anything** — it issues
CMD17 against the controller in the state ABL left it, in PIO. Re-running init
would mean reimplementing the clock and regulator drivers, and any mistake
leaves the card in a state the kernel then has to recover from.

## Hardware addresses (from the mainline DTS)

| | |
|---|---|
| eMMC (`sdhc_1`) | `0x04744000` — `qcom,sm6125-sdhci`, SDHCI-MSM v5 |
| Debug UART (`uart4`) | `0x04A90000` — `qcom,geni-debug-uart` |

## Status

`make SOC=qcom` produces a complete 58 KB stage0 image. The whole path links:
entry → GPT scan (top-level *and* nested) → ext2 → `extlinux.conf` → FDT patch →
jump. Built with `-Wall -Wextra -Werror`. The MediaTek build is unaffected and
still produces its kpayload.

**Untested on hardware — none of this has ever run.** In rough order of how
likely each is to be what breaks first:

1. **The eMMC driver.** Written from the SDHCI spec plus the DTS; it has never
   moved a byte. The bet that ABL leaves the controller usable is reasonable but
   unverified — if it is wrong, `mk_stage0_storage_init()` is where to look.
2. **The nested-GPT assumption.** The scan expects PRP's layout. On a device
   partitioned some other way the top-level pass should catch it, but neither
   path has seen a real disk.
3. **Entry conditions.** `entry.S` does not capture EL2 state, so the EL2
   restore is deliberately inert (`__mk_saved_el2_valid` stays 0). If ABL hands
   off at EL2 and Linux is unhappy, that is the thread to pull.
4. **The boot image wrapper.** stage0 is a raw binary; ABL wants an Android boot
   image whose kernel is an ARM64 Linux-header payload. `tools/pack-bootimg.sh`
   exists for MediaTek — the qcom equivalent has not been wired up.

## Debugging reality

On a retail Redmi Note 8 the UART pads are not exposed, so `uart_puts_all()` is
usually writing into the void. Test with `fastboot boot` rather than flashing —
a bad image is then just a reboot, not a recovery. Expect the first useful
signal to be "does it reach Linux at all", and plan for a framebuffer-based
status path if that proves too blunt.
