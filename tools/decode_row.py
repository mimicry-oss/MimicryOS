#!/usr/bin/env python3
"""decode_row.py — 按**真实屏幕行**反解 QEMU 帧缓冲截图的文本。

与 screendump.py 的区别: screendump.py 输出的是"跳过空行后重新编号"的
行号, 与真实屏幕行号不一致, 容易误判。本脚本直接按真实行号取像素:

    真实屏幕行 = fd 映射行 (见 rust_kernel.rs 的 SYS_WRITE 分支)
    字符格 9x17, 字形 8x16, 字形左上角在格内 +1/+2

用法:
    python3 tools/decode_row.py <shot.ppm> [font.psf] [行号...]
    python3 tools/decode_row.py <shot.ppm> font.psf 23
    python3 tools/decode_row.py <shot.ppm> font.psf all      # 扫全屏

字体格式: 本仓库 font.psf 是 PSF2 变体 (magic 72 b5 4a 86, height/width
用 32 位), 解析方式必须与 tools/screendump.py 的 load_font 一致。
"""
import struct
import sys


def read_ppm(path):
    d = open(path, 'rb').read()
    parts = []
    i = 0
    while len(parts) < 4:
        while i < len(d) and d[i:i + 1].isspace():
            i += 1
        if d[i:i + 1] == b'#':
            while i < len(d) and d[i:i + 1] != b'\n':
                i += 1
            continue
        j = i
        while j < len(d) and d[j:j + 1] not in b' \t\r\n':
            j += 1
        parts.append(d[i:j])
        i = j
    i += 1
    w, h = int(parts[1]), int(parts[2])
    return w, h, d[i:i + w * h * 3]


def load_font(path):
    d = open(path, 'rb').read()
    if d[:4] != b'\x72\xb5\x4a\x86':
        raise SystemExit('not a PSF2 font: %s' % path)
    _ver, hsize, _flags, nglyph, charsize = struct.unpack('<IIIII', d[4:24])
    height, width = struct.unpack('<II', d[24:32])
    bpl = (width + 7) // 8
    table = {}
    for g in range(nglyph):
        base = hsize + g * charsize
        blob = bytes(d[base + y * bpl] for y in range(height))
        table.setdefault(blob, g)
    return table, width, height


def main():
    if len(sys.argv) < 2:
        raise SystemExit(__doc__)
    ppm = sys.argv[1]
    font_path = sys.argv[2] if len(sys.argv) > 2 else 'font.psf'
    rows = [int(a) for a in sys.argv[3:]] if len(sys.argv) > 3 else None
    table, fw, fh = load_font(font_path)
    w, h, raw = read_ppm(ppm)

    def lit(x, y):
        if x < 0 or y < 0 or x >= w or y >= h:
            return False
        i = (y * w + x) * 3
        return raw[i] + raw[i + 1] + raw[i + 2] > 180

    def decode(row):
        y0 = row * 17
        out = []
        for col in range(w // (fw + 1)):
            blob = bytes(
                sum((1 << (fw - 1 - x)) for x in range(fw) if lit(col * (fw + 1) + x, y0 + y))
                for y in range(fh)
            )
            g = table.get(blob)
            if g is None:
                out.append('?')
            elif g == 0:
                out.append(' ')
            else:
                out.append(chr(g) if 32 <= g < 127 else '.')
        return ''.join(out).rstrip()

    if rows is None:
        rows = range(h // 17)
    for row in rows:
        if row == 'all':
            for r in range(h // 17):
                t = decode(r)
                if t.strip():
                    print('行%-3d %r' % (r, t))
            continue
        t = decode(row)
        n = sum(1 for y in range(row * 17, row * 17 + 17) for x in range(w) if lit(x, y))
        print('行%-3d 亮像素=%-5d %r' % (row, n, t))


if __name__ == '__main__':
    main()
