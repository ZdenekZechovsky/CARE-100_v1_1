#!/usr/bin/env python3
import sys
import struct
import zlib
import subprocess
from datetime import datetime

if len(sys.argv) < 2:
    print("Pouziti: python3 inject_crc.py <soubor.elf>")
    sys.exit(1)

elf_file  = sys.argv[1]
bin_file  = elf_file.replace(".elf", ".bin")
srec_file = elf_file.replace(".elf", ".srec")

APP_START = 0x08020000
FLASH_END = 0x08100000
HDR_SIZE  = 32
MAGIC     = 0x424C5443  # "BLTC"

with open(elf_file, "rb") as f:
    elf = bytearray(f.read())

(e_type, e_machine, e_version, e_entry, e_phoff, e_shoff,
 e_flags, e_ehsize, e_phentsize, e_phnum,
 e_shentsize, e_shnum, e_shstrndx) = struct.unpack_from("<HHIIIIIHHHHHH", elf, 16)

str_sh_off = e_shoff + (e_shstrndx * e_shentsize)
_, _, _, _, strtab_off, strtab_size, *_ = struct.unpack_from("<10I", elf, str_sh_off)
shstrtab = bytes(elf[strtab_off:strtab_off + strtab_size])

def get_sec_name(off):
    return shstrtab[off:shstrtab.find(b"\x00", off)].decode("ascii", errors="replace")

hdr_addr = None
hdr_elf_off = None
for i in range(e_shnum):
    sh_name, sh_type, sh_flags, sh_addr, sh_offset, sh_size, *_ = struct.unpack_from(
        "<10I", elf, e_shoff + i * e_shentsize
    )
    if get_sec_name(sh_name) == ".app_header":
        hdr_addr = sh_addr
        hdr_elf_off = sh_offset
        break

if hdr_addr is None:
    print("[CRC32-ERR] Sekce .app_header v ELF nenalezena!")
    sys.exit(1)

hdr_offset = hdr_addr - APP_START

flash_segs = []
for i in range(e_phnum):
    p_type, p_offset, p_vaddr, p_paddr, p_filesz, *_ = struct.unpack_from(
        "<8I", elf, e_phoff + i * e_phentsize
    )
    if p_type == 1 and p_filesz > 0 and APP_START <= p_paddr and (p_paddr + p_filesz) <= FLASH_END:
        flash_segs.append((p_paddr, p_offset, p_filesz))

max_lma = max(s[0] + s[2] for s in flash_segs)
data = bytearray(b"\xFF" * (max_lma - APP_START))
for p_paddr, p_offset, p_filesz in flash_segs:
    rel = p_paddr - APP_START
    data[rel:rel + p_filesz] = elf[p_offset:p_offset + p_filesz]

if len(data) % 32 != 0:
    data.extend(b"\xFF" * (32 - (len(data) % 32)))

end_addr = APP_START + len(data)

# Vypocet CRC32 s vynechanim 32B hlavicky
crc_input = bytes(data[:hdr_offset]) + bytes(data[hdr_offset + HDR_SIZE:])
crc32_val = zlib.crc32(crc_input) & 0xFFFFFFFF

header = struct.pack(
    "<III5I", MAGIC, end_addr, crc32_val,
    0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF
)

data[hdr_offset:hdr_offset + HDR_SIZE] = header
with open(bin_file, "wb") as f:
    f.write(data)

elf[hdr_elf_off:hdr_elf_off + HDR_SIZE] = header
with open(elf_file, "wb") as f:
    f.write(elf)

subprocess.run([
    "arm-none-eabi-objcopy", "-I", "binary", "-O", "srec",
    "--change-addresses", hex(APP_START), bin_file, srec_file
], check=True)

msg = (f"[CRC32-GEN] {datetime.now().strftime('%Y-%m-%d %H:%M:%S')} | "
       f"Hdr: 0x{hdr_addr:08X} | Rozsah: 0x{APP_START:08X}-0x{end_addr:08X} "
       f"({len(data)} B) | CRC32: 0x{crc32_val:08X}")
print("=" * len(msg))
print(msg)
print("=" * len(msg))