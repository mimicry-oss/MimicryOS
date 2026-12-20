"""从 PE 提取 .text(+合并 .rdata) 为平坦二进制，并导出装载布局。
用法: python extract_text.py mfs.exe mfs.bin
产出: mfs.bin（.text 内容）、layout.bin（24B: entry_va, data_va, data_size）"
"""
import struct, sys

src, dst = sys.argv[1], sys.argv[2]
data = open(src, "rb").read()
if data[:2] != b"MZ":
    raise SystemExit("not a PE: missing MZ")
e = struct.unpack_from("<I", data, 0x3C)[0]
if data[e:e+4] != b"PE\0\0":
    raise SystemExit("not a PE: missing PE signature")
nsec = struct.unpack_from("<H", data, e + 6)[0]
opt_size = struct.unpack_from("<H", data, e + 20)[0]
opt = e + 24
magic = struct.unpack_from("<H", data, opt)[0]
if magic == 0x20b:
    image_base = struct.unpack_from("<Q", data, opt + 24)[0]
else:
    image_base = struct.unpack_from("<I", data, opt + 28)[0]
entry_rva = struct.unpack_from("<I", data, opt + 16)[0]
sec_table = opt + opt_size
body = None; text_rva = 0; data_va = 0; data_size = 0
for i in range(nsec):
    off = sec_table + i * 40
    name = data[off:off+8].split(b"\0")[0].decode("ascii", "replace")
    vsize, vaddr, rsize, roff = struct.unpack_from("<IIII", data, off + 8)
    print("  section %-8s rva=0x%x vsize=%d raw=%d" % (name, vaddr, vsize, rsize))
    if name == ".text":
        text_rva = vaddr; body = data[roff:roff+rsize]
    if name in (".data", ".bss") and rsize == 0 and vsize > 0:
        data_va = image_base + vaddr; data_size = vsize
if body is None:
    raise SystemExit("no .text section")
open(dst, "wb").write(body)
entry_va = image_base + entry_rva
open("layout.bin", "wb").write(struct.pack("<QQQ", entry_va, data_va, data_size))
print("extracted .text: rva=0x%x filesz=%d" % (text_rva, len(body)))
print("entry_va=0x%x data_va=0x%x data_size=%d" % (entry_va, data_va, data_size))
print("load blob at VA 0x%x" % (image_base + text_rva))
