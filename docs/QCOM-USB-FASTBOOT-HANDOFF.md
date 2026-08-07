# MinKernel on SM6125 (ginkgo) — USB/fastboot handoff

Status as of the last session. Written so someone else (or another model) can
pick this up without re-deriving anything.

**Short version:** all the device-specific hardware bring-up works and is
verified against a real Linux host — the host enumerates us at high speed and
sends SETUP packets. The USB *gadget* layer does not work: we wedge the CPU
between receiving a SETUP packet and issuing the data-stage `STARTTRANSFER`.
`USB_ENABLE` is `0` in `stage0/qcom/stage0.c`, so the phone boots normally.

---

## 1. What this is

`MinKernel/stage0` is a bare-metal ARM64 chainloader. It is packed as an
Android boot image and started by the phone's ABL (UEFI) via the ARM64 Linux
boot protocol (`x0` = FDT). Two SoC targets share the tree:

    make SOC=mtk    -> stage0/aarch64   (MediaTek, oppo-a16) — hardware no longer available
    make SOC=qcom   -> stage0/qcom      (Qualcomm SM6125 "trinket", Redmi Note 8 "ginkgo")

Goal of the USB work: implement fastboot in stage0 so the bootloader can be
flashed/booted without relying on ABL's own fastboot.

---

## 2. Hardware map (all from the ginkgo mainline DTS + Linux drivers, not guessed)

| Block | Address | Notes |
|---|---|---|
| GCC (clocks) | `0x01400000` size `0x1f0000` | `qcom,gcc-sm6125` |
| `usb30_prim_gdsc` | GCC + `0x1a004` | clear `SW_COLLAPSE` (bit0), poll `PWR_ON` (bit31) |
| `GCC_USB30_PRIM_MASTER` | GCC + `0x1a010` | branch: set bit0, poll `CLK_OFF` (bit31) clear |
| `GCC_USB30_PRIM_SLEEP` | GCC + `0x1a014` | |
| `GCC_USB30_PRIM_MOCK_UTMI` | GCC + `0x1a018` | |
| `GCC_SYS_NOC_USB3_PRIM_AXI` | GCC + `0x1a080` | enable before the core's own clocks |
| `GCC_CFG_NOC_USB3_PRIM_AXI` | GCC + `0x1a084` | |
| `GCC_AHB2PHY_USB` | GCC + `0x1d008` | the PHY's AHB path |
| `GCC_QUSB2PHY_PRIM_BCR` | GCC + `0x1c000` | PHY block reset |
| `GCC_USB30_PRIM_BCR` | GCC + `0x1a000` | **never used yet** — see §6 |
| QUSB2 PHY | `0x01613000` size `0x180` | `qcom,sm6115-qusb2-phy` |
| QSCRATCH wrapper | `0x04ef8800` size `0x400` | `qcom,sm6125-dwc3` — the *parent* node |
| dwc3 core | `0x04e00000` size `0xcd00` | `snps,dwc3`, `maximum-speed = "high-speed"` |
| apps_smmu | `0x0c600000` size `0x80000` | dwc3 `iommus = <&apps_smmu 0x100 0x0>` |
| IMEM restart_reason | `0x0c12565c` | bootloader magic `0x77665500` |
| PSCI | SMC `x0=0x84000009` | `SYSTEM_RESET`; there is **no** `qcom,pshold` node in sm6125.dtsi |

USB 2.0 only (`maximum-speed = "high-speed"`), so there is no PIPE PHY and none
of the SuperSpeed link/U1/U2 handling.

Reference sources used (all on disk):

    ~/Documents/skunk/ginkgo/mainline-linux/drivers/usb/dwc3/{core.c,core.h,gadget.c,gadget.h,ep0.c,dwc3-qcom.c}
    ~/Documents/skunk/ginkgo/mainline-linux/drivers/phy/qualcomm/phy-qcom-qusb2.c
    ~/Documents/skunk/ginkgo/mainline-linux/drivers/clk/qcom/gcc-sm6125.c
    ~/Documents/skunk/ginkgo/ginkgo-kernel/                       (downstream MSM kernel)
    decompiled DT:  dtc -I dtb -O dts <dtb from test-harness/boot-ginkgo-test.img>

---

## 3. Verified working (evidence, not assumption)

| Stage | Evidence |
|---|---|
| GDSC + branch clocks | dwc3 registers readable at all |
| dwc3 identity | `GSNPSID = 0x5533330a` (DWC_usb3 rev **3.30a**) |
| QUSB2 PHY | `PHY PLL locked` |
| QSCRATCH VBUS override | link leaves `DISCONNECTED`; host sees an attach |
| Core init, device mode | `GSTS` CURMOD = 0 |
| `DEVTEN` | events arrive: `0x0101` RESET, `0x0201` CONNECT_DONE, `0x00030601` SUSPEND |
| Event buffer DMA | those events are read out of our buffer correctly |
| Host attach | `usb 1-9: new high-speed USB device number N using xhci_hcd` |
| SETUP delivery | on-screen trace reaches `usb step: setup` |

Also working, unrelated to USB: boot menu (framebuffer text, PMIC keys, edge
detection, countdown), Peacock logo + `MinKernel` wordmark, shared menu renderer
for both SoCs, reboot-to-fastboot, GPT scan.

---

## 4. Session 3 findings — and one retracted conclusion

**RETRACTED: "the SoC hard-resets".** ABL prints `PONReason HARD_RESET` on the
boot after a failure, and that was mistaken for a TZ-triggered reset. It is not:
the operator holds POWER to recover the frozen phone, and that is what ABL is
reporting. **The phone genuinely freezes.** Do not chase a reset.

**FREEZE, NOT RESET — confirmed.** The device sits on the debug screen
indefinitely; it does not reboot. The `PONReason HARD_RESET` seen on later boots
is the operator power-cycling to recover. Three explanations for `ta:` were
offered and all three were wrong (wedged FIFO from event-path prints;
post-reset ABL bytes; TZ reset). Do not trust any of them.

**Latest control experiment:** with every `uart_puts_all()` removed from the USB
event path, the freeze still happens and the log now ends at **`MARK-C`** —
i.e. on entry to the poll loop, before any event is handled. Raw bytes are:

    [mk] MARK-C device started\r\r\n \r ta:

and then the stream stops. `ta:` is four trailing bytes of unknown origin,
emitted as the CPU stops. It is NOT in the image (byte-searched).

So the UART is exonerated as the *cause* — removing it did not fix the freeze —
but it is still unusable past this point.

**`ta:` origin is still unexplained.** It ends every capture, identically. It is NOT in
the image — byte-searched for the exact 3-byte sequence (note `strings` has a
4-char minimum and will not find it). Deterministic output implies a
deterministic cause, so it is worth explaining rather than dismissing as noise.

**SMMU state, measured (do not re-derive):**

    sCR0 = 0x00200406   CLIENTPD=0 (SMMU ENABLED), USFCFG=1 (unmatched -> fault)
    nSMR = 0x36
    SID 0x100 -> SMR[2],  S2CR = 0x00000001  ->  TYPE=0 = TRANSLATION

dwc3 DMA is translated through a context bank ABL owns, not bypassed.

**Do NOT write S2CR.** Writing `(1<<16)` to request BYPASS reads back as
`0x00020000` — TYPE=2 = **FAULT** — and the USB block then dies immediately
after the SMMU dump instead of reaching device init. The write is transformed,
not applied; SMMU global registers are frequently secure-only on Qualcomm.
Never set `sCR0.CLIENTPD`: it bypasses every master on this SMMU.

**Evidence AGAINST the SMMU being the fault:** event-buffer DMA works fine under
TYPE=0, so ABL's context bank evidently maps DRAM.

**Methodology note that cost real time:** `uart-log cat` immediately after
`fastboot boot` returns a truncated capture, which was misread as "the code
died earlier". Always wait ~10 s before reading a slice.

---

## 4-old. The failure as originally characterised

Host side, every time:

    usb 1-9: new high-speed USB device number N using xhci_hcd
    usb 1-9: device descriptor read/64, error -110      (timeout — nothing answered)
    usb 1-9: device descriptor read/64, error -71       (protocol error)
    usb 1-9: Device not responding to setup address.
    usb usb1-port9: unable to enumerate USB device

Phone side: the on-screen trace (`qcom_usb.c:usb_step()`, drawn on text row 20)
freezes at **`setup`**. That trace point is in `qcom_usb_handle_event()` right
before `ep0_handle_setup()`. The next trace point (`starttx`, inside
`queue_trb()`) is never reached.

So: the host's `GET_DESCRIPTOR` arrives, the SETUP TRB completes, the endpoint
event is decoded — and we hang before issuing the data stage. **The CPU is
wedged**, not merely slow: no further output of any kind, and the power key
(polled every loop iteration) stops responding.

Between those two trace points there is only: a `dsb`, byte parsing of the
setup packet, and a bounded copy loop. That does not add up, which means the
model of what is executing there is wrong. **That is the thing to attack.**

Note there are now EL2 exception vectors installed (`entry.S`), and they do
**not** fire — so it is not a synchronous abort or SError. That is consistent
with a bus stall (an access that never returns a response) rather than a fault.

---

## 4b. Session 2 findings (UART capture available)

Grok added a GENI UART driver (`qcom_uart.c`) and `tools/uart-log`, which makes
this debuggable. It also fixed several real things: `DEPSTARTCFG` resource index
now in `DEPCMD[31:16]` (was `PAR0`), `ISP_IMI` on the EP0 TRB, a
`GCC_USB30_PRIM_BCR` pulse, `g_xfer_active` tracking, and an
`XferNotReady`-driven status stage (§6.1 below — now implemented).

Ruled OUT this session, with evidence — do not re-chase these:

- **Relocation / link-at-0.** `src` printed on-device as `0x40094f8d`
  = load base `0x40080000` + link offset `0x14f8d`. Descriptor addressing is
  correct.
- **Watchdog reset.** `WDT0_EN` at `0xf017000+0x08` reads **0** — ABL hands over
  with the watchdog DISABLED. A bite would reset, not freeze, anyway.
  `pet_wdt()` is implemented now but is not load-bearing here.
- **`dc civac` on the framebuffer.** Was a real hang (Device-mapped memory);
  `fb_flush_range()` is now a barrier only, since the D-cache is off.
- **Event-drain loop.** Bounded and correct; `count` decrements properly.

Still true and important:

- **The GENI UART wedges once USB is active.** Every log ends mid-string with
  `ta:` — a string that exists NOWHERE in the image (verified with `strings`).
  Use the framebuffer trace (`usb_step()`, text row 22-23) past that point; it
  is the only channel that survives.
- **The stall lands in code that cannot stall** — a bounded ≤32-iteration copy
  loop, and then the gap between two adjacent `usb_step_hex()` calls. Marker
  granularity says one thing and the code says another, which means something
  about the execution model is still wrong. That contradiction is the thing to
  attack next, not the control-transfer logic.
- `MARK-D` never prints, so the CPU never leaves the 120k-bounded poll loop.

## 5. Bugs already found and fixed — do not re-find these

1. **A read of an unpowered block hangs the CPU.** Probing `GSNPSID` before
   enabling the GDSC wedged the phone. "Read-only probing is safe" is false on
   this SoC. `qcom_gcc_usb_enable()` must run first, always.
2. **`SUSPHY` / `ENBLSLPM` must be cleared** in `GUSB2PHYCFG` (bits 6 and 8).
   The DTS says `snps,dis_u2_susphy_quirk` / `snps,dis_enblslpm_quirk`. With
   `SUSPHY` set, endpoint commands never complete — `CMDACT` stays set forever.
3. **`DEVTEN` must be written** or the core posts *no* events at all, while
   `DSTS` link state still updates. Looks identical to broken DMA. (Bits 10/11
   are read-only on 3.30a: write `0xC57`, reads back `0x257`.)
4. **QSCRATCH VBUS override is mandatory** (`dwc3-qcom.c`):
   `SS_PHY_CTRL |= LANE0_PWR_PRESENT(24)`, `HS_PHY_CTRL |= UTMI_OTG_VBUS_VALID(20) | SW_SESSVLD_SEL(28)`.
   Without it the core never believes a host is attached and never asserts the
   pull-up, regardless of PHY health. The wrapper node (`usb@4ef8800`) is the
   *parent* of the core node — easy to miss.
5. **`DALEPENA` (`0xc720`) must be set** or endpoints do nothing and the armed
   SETUP TRB never completes.
6. **`sm6115_phy_cfg` uses `msm8996_regs_layout`, not the v2 layout.**
   `PORT_TUNE1` is `0x80`, not `0x240`.
7. **One TRB cannot be shared** between the armed SETUP receive and the data
   stage — the controller still owns it.
8. **Control transfers need a status stage**; skipping it gives EPROTO (-71).
9. **Do not re-run full endpoint config on every event.** Linux issues
   `DEPSTARTCFG` once; on CONNECT_DONE it does only `SETEPCONFIG` with
   `ACTION_MODIFY` (`2<<30`), and on RESET no endpoint config at all.
   Re-running it under a live transfer wedges the core.
10. **`GEVNTCOUNT` is write-to-decrement** — writing 0 clears nothing; read and
    write the value back.
11. **`VBAR_EL2` was saved but never set**, so every fault vanished into ABL's
    torn-down vectors and presented as "the phone stops printing". Now installed.
12. **The D-cache is ON at handoff** (ABL is UEFI). Originally worked around with
    `dc civac` in `qcom_fb.c`. `entry.S` now disables the D-cache outright
    (clean+invalidate by set/way, clear `SCTLR_EL2.C`), so DMA is coherent by
    construction and no maintenance is needed anywhere.
13. **Cache maintenance ops themselves can hang** under ABL's page tables — the
    memory type of our BSS is unknown and `dc` on Device memory is not
    architecturally guaranteed. This is why #12 is done globally rather than
    per-buffer.
14. **Printing is far too slow for the USB path.** `uart_puts_all()` mirrors to
    `qcom_fb_puts()`, which flushed the whole 10 MB framebuffer (~158k cache
    ops) per string. USB control transfers have millisecond deadlines
    (`SET_ADDRESS` status: 50 ms). Use `qcom_fb_puts_at()` (one text row) inside
    the event path, or nothing.

---

## 6. Known-wrong / not implemented (ranked, from a driver-source audit)

1. **The status stage is guessed, not event-driven.** dwc3 wants control
   transfers driven by `XferNotReady` with `DEPEVT_STATUS_CONTROL_STATUS`
   (`ep0.c:1141-1200`). We infer the direction from the request type instead.
   `DWC3_DEPCFG_XFER_NOT_READY_EN` (BIT(10)) is now set, but nothing consumes
   those events. **This is the most likely remaining cause and the first thing
   to implement.**
2. **`ENDTRANSFER` handling is new and unproven.** The resource index is now
   captured from `DEPCMD[22:16]` after `STARTTRANSFER`, and `ENDTRANSFER` is
   issued before re-arming, but this was added late and never seen working.
3. **`DEPSTARTCFG` resource index belongs in `DEPCMD[31:16]`**, not `PAR0`.
   Correct by accident for index 0; wrong if index 2 is ever needed
   (SET_CONFIGURATION).
4. **`GCC_USB30_PRIM_BCR` (GCC+`0x1a000`) block reset is never done.**
   `dwc3-qcom.c:638` asserts it, waits ~10 µs, deasserts, before touching the
   core. We inherit whatever state ABL left, including possibly host mode.
5. **QSCRATCH power-event IRQ not masked.** `PWR_EVNT_IRQ_STAT` = QSCRATCH+`0x58`,
   `PWR_EVNT_IRQ_MASK` = QSCRATCH+`0x5c`. Mask and clear so the wrapper cannot
   assert into a stale GIC config. (DAIF is masked now, which mitigates this.)
6. **Endpoint-event `status` field partially ignored.** `DEPEVT_STATUS_BUSERR`
   is reported; the rest of bits 15:12 and the `parameters` field (31:16) are not.
7. **`DCFG.NUMP`, `GRXTHRCFG.PKTCNTSEL`** not programmed. Low priority.
   **Do not** add `GTXFIFOSIZ`/`GRXFIFOSIZ` — `gadget.c:4315` says reset values
   suffice.
8. **SMMU never checked.** Believed not to be the problem (event-buffer DMA
   works through the same StreamID `0x100`), and an SMMU fault would not hang a
   CPU. If it needs ruling out: read `sGFSR` (GR0+`0x48`) and `sGFSYNR0/1/2`
   (+`0x50/54/58`) after a run; non-zero with SID `0x100` means bad DMA
   addresses. GR0 = `0x0c600000`. Do **not** set `sCR0.CLIENTPD` — the display
   controller streams the framebuffer through this SMMU.

---

## 7. Build / flash / test

```sh
cd ~/Documents/bro/PeacockProject/MinKernel

# build (clean between SoC switches — out/stage0 is shared and WILL reuse objects)
rm -rf out/stage0 && make SOC=qcom stage0

# pack: MUST use the matching phone's boot image for dtb + cmdline
./tools/pack-bootimg.sh \
  --kernel out/stage0/mk-stage0.bin \
  --out out/bootimg/mk-ginkgo-spare.img \
  --from-stock ~/Documents/skunk/ginkgo/test-harness/boot-ginkgo-test.img

# flash (this unit ignores `fastboot boot` — flash to boot and reboot)
fastboot flash boot out/bootimg/mk-ginkgo-spare.img && fastboot reboot
```

Enable USB: set `#define USB_ENABLE 1` in `stage0/qcom/stage0.c` (~line 395).

Host-side check:

```sh
journalctl -k -n 30 --no-pager | tail -20
```

---

## 8. Device gotchas (these cost hours)

- **There are two ginkgo phones.**
  - `18002ff0` — daily driver, custom ROM. `~/Documents/skunk/ginkgo/dailydriver-backup/`
    and `/tmp/stock-boot.img` both belong to **this** phone.
  - `ce0568ba` — the spare, used for all testing. Boots
    `~/Documents/skunk/ginkgo/test-harness/boot-ginkgo-test.img`.
    **Does not support `fastboot boot`** — it returns OKAY and does nothing.
    Flash to `boot` and reboot instead.
- **Packing with the wrong phone's dtb** produces an image ABL refuses (Redmi
  logo → straight back to fastboot) or one that dies partway with no obvious
  cause. A dead/partial screen right after changing images is a dtb-mismatch
  suspect *before* it is a code suspect.
- **The spare has no usable volume buttons** (they need a needle). Gate anything
  interactive on the **power** key.
- **`out/stage0` is shared between SoC targets.** `make SOC=mtk` after
  `make SOC=qcom` will silently reuse qcom objects and report success. Always
  `rm -rf out/stage0` when switching.
- The framebuffer text console **wraps to the top** when full — on-screen log
  ordering cannot be trusted once it fills.

---

## 9. Where the code lives

    stage0/qcom/qcom_usb.c    dwc3 + PHY + QSCRATCH + EP0 (the incomplete part)
    stage0/qcom/qcom_gcc.c    GDSC + branch clocks
    stage0/qcom/stage0.c      caller; USB_ENABLE, reboot_to_fastboot(), fault handler
    stage0/qcom/entry.S       ARM64 header, EL2 vectors, DAIF mask, D-cache disable
    stage0/qcom/qcom_spmi.c   PMIC access (read + narrow write path)
    stage0/qcom/qcom_menu.c   menu state machine (drawing is in stage0/common)
    stage0/common/mk_menu.c   shared menu renderer, both SoCs

Git: all committed on `master`, nothing pushed.

---

## 10. Suggested order of attack

1. Implement the **`XferNotReady`-driven status stage** (§6.1). This is how the
   controller expects control transfers to be driven and is the most likely
   reason the data stage never completes.
2. If it still wedges at `setup`, instrument *inside* `ep0_handle_setup()` with
   `qcom_fb_puts_at()` (cheap) to find the exact statement — the current trace
   granularity is too coarse to explain a hang in straight-line C.
3. Add the `GCC_USB30_PRIM_BCR` reset (§6.4) so the core starts from a known
   state rather than inheriting ABL's.
4. Rule the SMMU in or out once, cheaply, by reading `sGFSR` (§6.8).
