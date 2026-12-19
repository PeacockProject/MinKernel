"""Exercise the compiled Daisy fastboot download path without a phone.

Run after make -B bootimg-nokernel SOC=qcom DEVICE=daisy.
Requires Python unicorn and llvm-nm. Optionally pass a PRP image path.
"""
from pathlib import Path
import struct
import subprocess
import sys
import zlib
from unicorn.arm64_const import UC_ARM64_REG_X1, UC_ARM64_REG_X2

from unicorn import UC_HOOK_CODE, Uc, UC_ARCH_ARM64, UC_MODE_ARM, UC_HOOK_MEM_READ
from unicorn.arm64_const import UC_ARM64_REG_SP, UC_ARM64_REG_LR, UC_ARM64_REG_PC, UC_ARM64_REG_X0

STAGE = Path("out/stage0/mk-stage0")
BASE = 0x52000000
CAPACITY = 32 << 20
DWC3 = 0x07000000
STOP = 0x100000
symbols = {}
for line in subprocess.check_output(["llvm-nm", STAGE.with_suffix(".elf")], text=True).splitlines():
    fields = line.split()
    if len(fields) == 3:
        symbols[fields[2]] = int(fields[0], 16)

cpu = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
cpu.mem_map(0, STOP)
cpu.mem_write(0, STAGE.with_suffix(".bin").read_bytes())
cpu.mem_map(BASE, CAPACITY)
cpu.mem_map(DWC3, 0x10000)
# Skip hardware-specific console and watchdog writes.
for name in ("uart_puts_all", "uart_put_hex64", "uart_puthex64_all",
             "qcom_fb_set_quiet", "pet_wdt"):
    cpu.mem_write(symbols[name], struct.pack("<I", 0xD65F03C0))  # ret

replies = []


def descriptor(ep):
    return struct.unpack("<QII", cpu.mem_read(symbols[f"g_ep{ep}_trb"], 16))


def command_read(cpu, access, addr, size, value, data):
    # Complete endpoint commands. Consume IN replies immediately.
    command = int.from_bytes(cpu.mem_read(addr, 4), "little")
    if command & (1 << 10):
        if addr == DWC3 + 0xC83C and command & 0xf == 6:
            ptr, length, flags = descriptor(3)
            replies.append(bytes(cpu.mem_read(ptr, length)))
            cpu.mem_write(symbols["g_ep3_trb"] + 12, struct.pack("<I", flags & ~1))
        cpu.mem_write(addr, struct.pack("<I", 1 << 16))


cpu.hook_add(UC_HOOK_MEM_READ, command_read, begin=DWC3 + 0xC80C, end=DWC3 + 0xC83C)


def call(name, arg=0):
    cpu.reg_write(UC_ARM64_REG_SP, symbols["__mk_stack_top"])
    cpu.reg_write(UC_ARM64_REG_LR, STOP)
    cpu.reg_write(UC_ARM64_REG_X0, arg)
    cpu.emu_start(symbols[name], STOP, count=100000000)
    assert cpu.reg_read(UC_ARM64_REG_PC) == STOP, name


def receive(data, status=0, residual=None):
    ptr, size, flags = descriptor(2)
    assert flags & 1 and size % 512 == 0 and len(data) <= size
    assert (ptr == symbols["g_bulk_out_buf"] and size == 512) or (
        BASE <= ptr and ptr + size <= BASE + CAPACITY)
    cpu.mem_write(ptr, data)
    if residual is None:
        residual = size - len(data)
    cpu.mem_write(symbols["g_ep2_trb"] + 8, struct.pack("<II", residual, flags & ~1))
    call("qcom_usb_handle_event", (2 << 1) | (1 << 6) | (status << 12))


def begin(length):
    replies.clear()
    receive(f"download:{length:08x}".encode())
    assert replies.pop(0) == f"DATA{length:08x}".encode()


def check(image):
    length = len(image)
    begin(length)
    for offset in range(0, length, 65536):
        ptr, size, _ = descriptor(2)
        assert ptr == BASE + offset
        assert size == min(65536, (length - offset + 511) & ~511)
        receive(image[offset:offset + size])
    assert replies == [b"OKAY"]
    assert cpu.mem_read(BASE, length) == image
    assert descriptor(2)[:2] == (symbols["g_bulk_out_buf"], 512)
    if length and length % 512 == 0:
        receive(b"")
        assert replies == [b"OKAY"]
    print(f"{length} bytes verified in {(length + 65535) // 65536} data requests")


cpu.mem_write(symbols["g_bulk_ready"], b"\1")
call("bulk_out_arm")
for length in (0, 1, 511, 512, 513, 65535, 65536, 65537, CAPACITY - 1, CAPACITY):
    check((bytes(range(251)) * (length // 251 + 1))[:length])

begin(1024)
receive(b"a" * 13)
receive(b"b" * 499)
receive(b"c" * 512)
assert replies == [b"OKAY"]
assert cpu.mem_read(BASE, 1024) == b"a" * 13 + b"b" * 499 + b"c" * 512

for fault in (dict(data=b"xx"), dict(data=b"", status=1), dict(data=b"", residual=513)):
    begin(1)
    receive(**fault)
    assert replies[0].startswith(b"FAIL")
    assert cpu.mem_read(symbols["g_fb_download_staged"], 4) == bytes(4)

# A reset in the middle of a transfer must discard its state. Emulate
# reconfiguration and confirm we can start a new download afterwards.
begin(65537)
receive(b"x" * 65536)
call("qcom_usb_handle_event", (1 << 8) | 1)
assert cpu.mem_read(symbols["g_fb_download_active"], 1) == b"\0"
cpu.mem_write(symbols["g_bulk_ready"], b"\1")
call("bulk_out_arm")
check(b"after reset")

replies.clear()
receive(b"download:02000001")
assert replies == [b"FAILdata too large"]
if len(sys.argv) == 2:
    check(Path(sys.argv[1]).read_bytes())
print("Daisy USB download tests passed")

# Model eMMC separately from DRAM. Only the exact boot image may be written.

image = Path("out/bootimg/mk-daisy-boot.img").read_bytes()
version = image[2120:2136].split(b"\0")[0]
boot = 0x12400
writes = []
disk = bytearray(len(image))
fault = None


def storage(cpu, address, length, name):
    a, b, n = (cpu.reg_read(reg) for reg in
               (UC_ARM64_REG_X0, UC_ARM64_REG_X1, UC_ARM64_REG_X2))
    if name == "mk_find_top_partition":
        assert cpu.mem_read(a, 7) == b"boot_a\0"
        cpu.mem_write(b, struct.pack("<Q", boot))
        cpu.mem_write(n, struct.pack("<Q", 1 if fault == "short" else 131072))
    elif name != "mk_stage0_storage_flush":
        start = (a - boot) * 512
        end = start + n * 512
        assert 0 <= start < end <= len(image) <= 8 << 20
        if name == "mk_stage0_storage_write_sectors":
            writes.append((a, n))
            disk[start:end] = cpu.mem_read(b, n * 512)
        else:
            cpu.mem_write(b, bytes(disk[start:end]))
            if fault == "corrupt":
                cpu.mem_write(b, b"!")
    cpu.reg_write(UC_ARM64_REG_X0, int(fault != name))
    cpu.reg_write(UC_ARM64_REG_PC, cpu.reg_read(UC_ARM64_REG_LR))


for fn in ("mk_find_top_partition", "mk_stage0_storage_write_sectors",
           "mk_stage0_storage_read_sectors", "mk_stage0_storage_flush"):
    cpu.hook_add(UC_HOOK_CODE, storage, fn, begin=symbols[fn], end=symbols[fn])


def command(cmd, expect):
    replies.clear()
    receive(cmd)
    assert len(replies) == 1 and replies[0].startswith(expect), (cmd, replies)


flash = b"flash:minkernel"
command(b"getvar:version", b"OKAY0.4")
command(b"getvar:minkernel-version", b"OKAY" + version)
command(b"getvar:partition-size:minkernel", b"OKAY0x00800000")
command(flash, b"FAIL")
for invalid in (image[:4096], image[:-512], image[:-1] + b"!", bytes(8389120)):
    check(invalid)
    command(flash, b"FAIL")
wrong = bytearray(image)
wrong[2112:2120] = b"NOTDAISY"
wrong[2044:2048] = bytes(4)
struct.pack_into("<I", wrong, 2044, zlib.crc32(wrong))
check(bytes(wrong))
command(flash, b"FAIL")
check(image)
command(b"download:02000001", b"FAIL")
command(flash, b"FAIL")
check(image)
command(b"flash:boot_a", b"FAIL")
command(flash + b"_a", b"FAIL")
fault = "short"
command(flash, b"FAIL")
assert not writes
for fault in ("mk_stage0_storage_write_sectors", "mk_stage0_storage_flush",
              "mk_stage0_storage_read_sectors", "corrupt"):
    check(image)
    command(flash, b"FAIL")
fault = None
updated = bytearray(image)
updated[2120:2136] = b"1.2.345".ljust(16, b"\0")
updated[2044:2048] = bytes(4)
struct.pack_into("<I", updated, 2044, zlib.crc32(updated))
check(bytes(updated))
command(flash, b"OKAY")
assert disk == updated
command(flash, b"FAIL")
command(b"getvar:minkernel-version", b"OKAY1.2.345")
command(b"getvar:version-bootloader", b"OKAY" + version)
print("Daisy self-update and readback tests passed")
