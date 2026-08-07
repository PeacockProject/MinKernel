# MinKernel on SM6125 (ginkgo) — USB/fastboot handoff

Written so someone else (or another model) can pick this up without
re-deriving anything.

**Short version: fastboot works.** The device enumerates on a real Linux host,
answers commands, and keeps answering while the boot menu is on screen:

```
$ fastboot devices
MinKernel-ginkgo    fastboot
$ fastboot getvar product
product: MinKernel
```

`USB_ENABLE` is `1`. The remaining work is the fastboot *command set*, not the
USB stack.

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

## 2. Hardware map (from the ginkgo mainline DTS + Linux drivers, not guessed)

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
| `GCC_USB30_PRIM_BCR` | GCC + `0x1a000` | pulsed at bring-up |
| QUSB2 PHY | `0x01613000` size `0x180` | `qcom,sm6115-qusb2-phy` |
| QSCRATCH wrapper | `0x04ef8800` size `0x400` | `qcom,sm6125-dwc3` — the *parent* node |
| dwc3 core | `0x04e00000` size `0xcd00` | `snps,dwc3`, `maximum-speed = "high-speed"` |
| apps_smmu | `0x0c600000` size `0x80000` | dwc3 `iommus = <&apps_smmu 0x100 0x0>` |
| IMEM restart_reason | `0x0c12565c` | bootloader magic `0x77665500` |
| APSS watchdog | `0x0f017000` | `WDT0_RST` +`0x04`, `WDT0_EN` +`0x08` — **disabled** at handoff |
| PSCI | SMC `x0=0x84000009` | `SYSTEM_RESET`; there is **no** `qcom,pshold` node in sm6125.dtsi |

USB 2.0 only (`maximum-speed = "high-speed"`), so there is no PIPE PHY and none
of the SuperSpeed link/U1/U2 handling.

Reference sources used (all on disk):

    ~/Documents/skunk/ginkgo/mainline-linux/drivers/usb/dwc3/{core.c,core.h,gadget.c,gadget.h,ep0.c,dwc3-qcom.c}
    ~/Documents/skunk/ginkgo/mainline-linux/drivers/phy/qualcomm/phy-qcom-qusb2.c
    ~/Documents/skunk/ginkgo/mainline-linux/drivers/clk/qcom/gcc-sm6125.c
    ~/Documents/skunk/ginkgo/ginkgo-kernel/                       (downstream MSM kernel)
    decompiled DT:  dtc -I dtb -O dts <dtb from the matching phone's boot.img>

---

## 3. What works (verified on hardware, not assumed)

Full enumeration and a working fastboot session. The device-side log for one
complete run:

    GET_DESCRIPTOR(DEVICE, 64)   -> 18 bytes
    SET_ADDRESS(n)
    GET_DESCRIPTOR(DEVICE, 18)   -> full descriptor at the new address
    GET_DESCRIPTOR(CONFIG, 9)    -> config header
    GET_DESCRIPTOR(CONFIG, 32)   -> full config
    GET_DESCRIPTOR(STRING, 0/1/2/3)
    SET_CONFIGURATION(1)         -> "bulk endpoints up"
    bulk OUT len=0xe -> "getvar:product" -> bulk IN done

Host side:

    usb 1-3: New USB device found, idVendor=18d1, idProduct=4ee0, bcdDevice= 1.00

| Stage | Evidence |
|---|---|
| GDSC + branch clocks | dwc3 registers readable at all |
| dwc3 identity | `GSNPSID = 0x5533330a` (DWC_usb3 rev **3.30a**) |
| QUSB2 PHY | `PHY PLL locked` |
| QSCRATCH VBUS override | host sees an attach |
| Event buffer DMA | events read out of our buffer correctly |
| EP0 control transfers | all three stages, both 2-stage and 3-stage |
| Addressing | `DCFG` reads back the right `DEVADDR`; host proceeds |
| String descriptors | `fastboot devices` shows `MinKernel-ginkgo` |
| Bulk endpoints | `getvar` round trips, repeatedly |
| Fastboot during menu | commands answered with the menu on screen |

Also working, unrelated to USB: boot menu, Peacock logo + `MinKernel` wordmark,
shared menu renderer for both SoCs, reboot-to-fastboot, GPT scan.

---

## 4. The bug that ate most of the debugging: it was the tracer

For a long time this looked like a hardware hang — the phone froze between
receiving a SETUP packet and issuing the data stage, with no output on any
channel, and EL2 vectors that never fired.

**It was `qcom_fb_puts_at()`.** The on-screen debug tracer was the thing dying,
not the USB code around it.

How it was established, so nobody repeats the search:

- Replacing the `usb_step()` markers in `ep0_handle_setup()` with UART made
  execution walk straight past the points it had died at for hours.
- The death then moved to the *next* remaining framebuffer call —
  `usb_step_hex("len"/"src"/"dst")`, which sits between the descriptor
  selection and the copy.
- Every stall location ever recorded (`setup`, `s4-traced`, `s5-copying`, the
  gap before `dst`) was a `qcom_fb_puts_at()` call and nothing else.
- It explains the one fact that never fit: the poll loop surviving ~28k
  iterations, because nothing writes to the screen until an event arrives.

`usb_step()`, `usb_step_hex()` and `qcom_usb_show_progress()` keep their
signatures and emit nothing. **Do not put the framebuffer back on the USB
path.**

### Retracted conclusions from earlier sessions — do not chase these

- **"The SoC hard-resets."** No. `PONReason HARD_RESET` is the operator
  power-cycling to recover a frozen phone.
- **"The watchdog bites."** No. `WDT0_EN` reads `0` — disabled at handoff.
- **"`dsb sy` in `fb_flush_range()` stalls."** No. Removing it changed nothing.
- **"The SMMU faults."** No evidence. Event-buffer DMA works through the same
  StreamID `0x100` under `TYPE=0` (TRANSLATION). Also: **do not write `S2CR`** —
  requesting BYPASS (`1<<16`) reads back as `0x00020000` (TYPE=2 = FAULT), i.e.
  the write is transformed, not applied. Never set `sCR0.CLIENTPD`; the display
  controller streams through this SMMU.
- **`ta:`** is garbage from an aborted GENI transfer as the UART dies. It exists
  nowhere in the image (byte-searched; note `strings` has a 4-char minimum and
  will never find a 3-byte sequence). It is a symptom, not a clue.

---

## 5. Bugs found and fixed — do not re-find these

1. **A read of an unpowered block hangs the CPU.** Probing `GSNPSID` before
   enabling the GDSC wedged the phone. "Read-only probing is safe" is false on
   this SoC. `qcom_gcc_usb_enable()` must run first, always.
2. **`SUSPHY` / `ENBLSLPM` must be cleared** in `GUSB2PHYCFG` (bits 6 and 8).
   With `SUSPHY` set, endpoint commands never complete — `CMDACT` stays set.
3. **`DEVTEN` must be written** or the core posts *no* events, while `DSTS` link
   state still updates. (Bits 10/11 are read-only on 3.30a: write `0xC57`, reads
   back `0x257`.)
4. **QSCRATCH VBUS override is mandatory** (`dwc3-qcom.c`):
   `SS_PHY_CTRL |= LANE0_PWR_PRESENT(24)`,
   `HS_PHY_CTRL |= UTMI_OTG_VBUS_VALID(20) | SW_SESSVLD_SEL(28)`.
   The wrapper node (`usb@4ef8800`) is the *parent* of the core node.
5. **`DALEPENA` (`0xc720`) must be set** or endpoints do nothing.
6. **`sm6115_phy_cfg` uses `msm8996_regs_layout`.** `PORT_TUNE1` is `0x80`.
7. **One TRB per PHYSICAL endpoint, not one for EP0.** ep0 (OUT) and ep1 (IN)
   both have descriptors live at once — the data stage runs on ep1 while ep0 is
   re-armed for the next SETUP. Sharing one TRB meant `ep0_out_start()`
   overwrote the descriptor ep1 was still using, killing enumeration right after
   SET_ADDRESS.
8. **Control transfers need a status stage**; skipping it gives EPROTO (-71).
9. **Do not re-run full endpoint config on every event.** `DEPSTARTCFG` once;
   CONNECT_DONE does only `SETEPCONFIG` with `ACTION_MODIFY` (`2<<30`).
10. **`GEVNTCOUNT` is write-to-decrement** — read and write the value back.
11. **`VBAR_EL2` was saved but never set.** Now installed. The fault handler
    also issues a PSCI `SYSTEM_RESET` after printing, because both debug
    channels die together and "it stopped printing" otherwise cannot
    distinguish an abort from a stalled bus access. It does not reboot, which
    is how a bus stall was confirmed over an exception.
12. **The D-cache is ON at handoff** (ABL is UEFI). `entry.S` now disables it
    outright (clean+invalidate by set/way, clear `SCTLR_EL2.C`), so DMA is
    coherent by construction.
13. **Cache maintenance ops themselves can hang** under ABL's page tables.
    This is why #12 is global rather than per-buffer.
14. **Printing is far too slow for the USB path.** `uart_puts_all()` mirrored to
    `qcom_fb_puts()`, which flushed the whole 10 MB framebuffer per string.
15. **`DCFG.DEVADDR` must be programmed on the SET_ADDRESS SETUP**, not after
    the status stage. This is what `dwc3_ep0_set_address()` does; the core
    completes status at the old address itself. Deferring it failed in a way
    that reads as a hardware problem: `DCFG` read back the correct `DEVADDR`,
    the status stage completed, SETUP was re-armed — and the host's request to
    the new address was simply never delivered. **This was the fix that made it
    enumerate.**
16. **`ENDTRANSFER` only when a transfer is actually active.** `queue_trb()`
    guarded this; `ep0_out_start()` did not.
17. **`DEPSTARTCFG` for the bulk pair needs resource index 2**, not 0. Index 0
    restarts the control endpoints' configuration.
18. **Per-endpoint state must cover all four physical endpoints.**
    `g_rsc_idx`/`g_xfer_active` were sized 2 and the guards read `ep < 2`, so
    bulk transfers were silently untracked.
19. **String descriptors are why `fastboot devices` printed `????????????`.**
    The host had nothing to print. Not a communication failure.

---

## 6. Two live hazards

### 6.1 The verbose UART tracing in `qcom_usb.c` is load-bearing

Removing the per-byte dots and shortening the per-SETUP dump — changes with no
logic in them at all — **puts the original stall back**, at the first
GET_DESCRIPTOR:

    [mk] S req=0x8006
    ta:
    usb 1-3: device descriptor read/64, error -110

The explicit settle delay before `STARTTRANSFER` (in `queue_trb()`) is not
sufficient on its own. **The timing dependency this path has is still not
understood.** The verbose build is the one that works and is what is committed.
Do not trim it without testing on hardware.

### 6.2 ABL answers the same getvars, so host output alone proves nothing

ABL's fastboot replies `ginkgo` to `getvar:product` and `0.4` to
`getvar:version`. Identical answers made it impossible to tell which of the two
was talking, and this cost real time twice in one session: once reading a
working run as failed, once reading a failed `fastboot boot` (ABL still in
charge) as success.

Mitigated by answering `MinKernel` and serial `MinKernel-ginkgo`. **The
device-side UART log remains the authoritative evidence** — only stage0 prints
`[mk] fastboot: "..."`.

---

## 7. Design notes worth keeping

**Fastboot during the menu works only because enumeration finishes first.**
Control transfers have deadlines the menu's redraw path cannot meet. An attempt
that removed the poll loop and let the menu own the wait from the start made
enumeration race the redraws: the status stage missed its deadline,
`STARTTRANSFER` returned `CmdErr` (st=1), and ep0 stayed wedged through every
following bus reset. Bulk commands have no such deadline — a slow frame only
delays a reply the host is willing to wait for.

So the order is: bring up USB → enumerate in the blocking poll loop → POWER →
menu, which drains USB from `delay_poll()` (the same wall-clock a bare spin
used to burn).

**The menu's auto-boot countdown is suspended by fastboot activity.**
`qcom_usb_cmd_count()` bumps per command; the menu resets its ticks when it
moves. A phone answering commands is not unattended.

---

## 8. Remaining work

1. **The fastboot command set.** Currently only `getvar:version`,
   `getvar:product`, empty OKAY for unknown variables, FAIL otherwise. The real
   implementation already exists in `stage0/aarch64/mtk_usb.c` (download, flash,
   boot, the full getvar set) but is bound to the MediaTek transport via
   `fastboot_send_response(base, ...)`. **Factor that into a transport-agnostic
   layer both back ends call — do not make a second copy in the qcom file.**
2. **The serial is a fixed string.** Both ginkgo units report
   `MinKernel-ginkgo`, which is fine for one phone on the bench and wrong the
   moment two are attached. Read the real SoC serial out of SMEM.
3. **Explain the timing dependency in §6.1**, then trim the tracing.
4. **Multi-packet bulk transfers.** The OUT buffer is one 512-byte max packet,
   which covers commands but not `download:` payloads.
5. Optional: QSCRATCH power-event IRQ mask (`PWR_EVNT_IRQ_STAT` QSCRATCH+`0x58`,
   `_MASK` +`0x5c`); `DCFG.NUMP`/`GRXTHRCFG.PKTCNTSEL`. **Do not** add
   `GTXFIFOSIZ`/`GRXFIFOSIZ` — `gadget.c:4315` says reset values suffice.

---

## 9. Build / flash / test

```sh
cd ~/Documents/bro/PeacockProject/MinKernel

# build (clean between SoC switches — out/stage0 is shared and WILL reuse objects)
rm -rf out/stage0 && make SOC=qcom stage0

# pack: MUST use the matching phone's boot image for dtb + cmdline
./tools/pack-bootimg.sh \
  --kernel out/stage0/mk-stage0.bin \
  --out out/bootimg/mk-ginkgo-dd.img \
  --from-stock ~/Documents/skunk/ginkgo/dailydriver-backup/boot.img

fastboot boot out/bootimg/mk-ginkgo-dd.img
```

UART capture (`tools/uart-log`, background daemon, live log `/tmp/uart-live.log`):

```sh
./tools/uart-log mark t1
fastboot boot out/bootimg/mk-ginkgo-dd.img
sleep 25                     # do NOT read immediately — see §10
./tools/uart-log cat t1 | grep -aE "fastboot:|bulk|MARK-"
```

Verify it is really us:

```sh
fastboot devices          # MinKernel-ginkgo  -> stage0    |  18002ff0 -> ABL
fastboot getvar product   # MinKernel         -> stage0    |  ginkgo   -> ABL
```

---

## 10. Device gotchas (these cost hours)

- **There are two ginkgo phones.**
  - `18002ff0` — daily driver. Pack with
    `~/Documents/skunk/ginkgo/dailydriver-backup/boot.img`. Supports
    `fastboot boot`, so its boot partition is never overwritten. **Use this one.**
  - `ce0568ba` — the spare. Packs with
    `~/Documents/skunk/ginkgo/test-harness/boot-ginkgo-test.img`.
    **Does not support `fastboot boot`** — returns OKAY and does nothing.
    Flash to `boot` and reboot instead.
- **Packing with the wrong phone's dtb** produces an image ABL refuses or one
  that dies partway with no obvious cause. Suspect a dtb mismatch *before*
  suspecting code.
- **Once stage0 is running, `fastboot boot` goes to OUR fastboot**, which does
  not implement `boot` and fails. Reboot to ABL first.
- **`uart-log cat` immediately after `fastboot boot` returns a truncated
  capture**, which reads as "the code died earlier". Wait ~10–25 s.
- **`out/stage0` is shared between SoC targets.** Always `rm -rf out/stage0`
  when switching.
- **The spare has no usable volume buttons.** Gate anything interactive on POWER.
- The framebuffer text console **wraps to the top** when full.
- Commit hygiene: no Claude/Anthropic co-author or "Generated with" trailers.

---

## 11. Where the code lives

    stage0/qcom/qcom_usb.c    dwc3 + PHY + QSCRATCH + EP0 + bulk + fastboot responder
    stage0/qcom/qcom_gcc.c    GDSC + branch clocks
    stage0/qcom/stage0.c      caller; USB_ENABLE, poll loop, reboot, fault handler
    stage0/qcom/entry.S       ARM64 header, EL2 vectors, DAIF mask, D-cache disable
    stage0/qcom/qcom_menu.c   menu state machine; drains USB in delay_poll()
    stage0/qcom/qcom_fb.c     framebuffer — KEEP OFF THE USB PATH (§4)
    stage0/common/mk_menu.c   shared menu renderer, both SoCs
    stage0/aarch64/mtk_usb.c  the full fastboot command set, MTK-bound (§8.1)
    tools/uart-log            background UART capture daemon

Git: committed on `master`, nothing pushed. The USB work is commits
`d749380`, `a7f1d2a`, `0795bc6`, `0731ef7`, `fb1de7a`, `4aa7b5c`, `888d7ce` —
each message carries the evidence for its change.
