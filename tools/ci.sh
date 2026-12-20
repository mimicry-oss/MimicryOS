#!/usr/bin/env bash
# MimicryOS test 分支迷你 CI
# 在装有 rustup + nasm + clang/gcc + qemu-system-x86_64 + mkbootimg 的
# Linux 上运行：  bash tools/ci.sh
# 流水线：宿主单测 → 内核构建 → 打包镜像 → QEMU 启动 → 屏幕点亮检查
set -u
cd "$(dirname "$0")/.."
export PATH="$HOME/.cargo/bin:$PATH"
MKBOOTIMG="${MKBOOTIMG:-}"
if [ -z "$MKBOOTIMG" ]; then
    for c in "$HOME/bootboot-master/mkbootimg/mkbootimg" /tmp/bootboot/mkbootimg/mkbootimg; do
        [ -x "$c" ] && MKBOOTIMG="$c" && break
    done
fi
[ -n "$MKBOOTIMG" ] || MKBOOTIMG="$(command -v mkbootimg || true)"
SHOT=/tmp/mimicry_ci_shot.ppm
FAIL=0

echo "== MimicryOS test 分支 CI =="

echo "-- [1/5] 宿主单测 --"
if rustc --edition 2021 --test tools/test_root.rs -o /tmp/mim_test 2>&1 | grep -E '^error' ; then
    FAIL=1
fi
if [ "$FAIL" -eq 0 ]; then
    /tmp/mim_test >/tmp/mim_test.log 2>&1 || FAIL=1
    tail -3 /tmp/mim_test.log
    grep -E 'test result' /tmp/mim_test.log | tail -1
fi

if [ "$FAIL" -eq 0 ]; then
    echo "-- [2/5] 内核混合构建 (C+asm+Rust) --"
    # 支持在非 x86_64 主机（如 aarch64）上通过环境变量指定交叉工具链；
    # x86_64 上不设置时行为与原来完全相同。
    make ${CC:+CC="$CC"} ${LD:+LD="$LD"} ${OBJCOPY:+OBJCOPY="$OBJCOPY"} \
        >/tmp/mim_make.log 2>&1 || FAIL=1
    tail -2 /tmp/mim_make.log
    [ -f kernel.elf ] || FAIL=1
fi

if [ "$FAIL" -eq 0 ]; then
    echo "-- [3/5] 打包启动镜像 --"
    mkdir -p boot/sys
    cp kernel.elf boot/kernel.elf
    printf 'kernel=kernel.elf\n' > boot/sys/config
    "$MKBOOTIMG" iso_build/myos.json iso_build/myos.img >/tmp/mim_img.log 2>&1 || FAIL=1
    tail -1 /tmp/mim_img.log
fi

if [ "$FAIL" -eq 0 ]; then
    echo "-- [4/5] QEMU 无头启动 (轮询等 MFS 行21 出现) --"
    # Actions runner 比本机慢, MFS 的格式化+写盘+校验 (ATA PIO) 可能要 20s+;
    # 轮询截屏, 一旦行21 有内容 (MFS RING3 OK 或任何 Ring3 输出) 就收工
    rm -f "$SHOT"
    (
        # [89 轮] GCC 构建 mfs.bin 自检略慢; [92 轮] Actions TCG runner
        # 慢 5-10x, 轮询窗放宽到 306s (本地检测到目标行即提前退出, 不变慢)
        for i in $(seq 1 51); do
            sleep 5
            echo "screendump $SHOT"
            sleep 1
            if [ -f "$SHOT" ] && python3 - "$SHOT" >/dev/null 2>&1 <<'PYEOF_BOOT'
import sys
d = open(sys.argv[1], 'rb').read()
p = d.split(b'\n', 3)
w, h = map(int, p[1].split())
raw = p[3]
# 行21 (MFS RING3 OK) 的亮像素
n = 0
for y in range(21 * 17, 21 * 17 + 17):
    for x in range(0, 120):
        i = (y * w + x) * 3
        if raw[i] + raw[i + 1] + raw[i + 2] > 180:
            n += 1
sys.exit(0 if n > 100 else 1)
PYEOF_BOOT
            then
                break
            fi
        done
        echo quit
    ) | timeout 330 qemu-system-x86_64 -hda iso_build/myos.img -m 1024M \
        -netdev user,id=n0 -device rtl8139,netdev=n0 \
        -display none -monitor stdio >/dev/null 2>&1
    [ -f "$SHOT" ] || { echo "!! 未捕获到屏幕截图"; FAIL=1; }
fi

if [ "$FAIL" -eq 0 ]; then
    echo "-- [5/5] 屏幕点亮检查 --"
    python3 - "$SHOT" <<'PYEOF' || FAIL=1
import sys
d = open(sys.argv[1], 'rb').read()
p = d.split(b'\n', 3)
w, h = map(int, p[1].split())
raw = p[3]
bright = 0
for y in range(min(300, h)):
    row = raw[y * w * 3:(y + 1) * w * 3]
    for x in range(w):
        if row[3 * x] + row[3 * x + 1] + row[3 * x + 2] > 180:
            bright += 1
print('前 300 行亮像素数:', bright)
sys.exit(0 if bright > 300 else 1)
PYEOF
fi

if [ "$FAIL" -eq 0 ]; then
    echo "-- [extra] Ring3 用户载荷绘制检查 --"
    python3 - "$SHOT" <<'PYEOF' || FAIL=1
import sys
d = open(sys.argv[1], 'rb').read()
p = d.split(b'\n', 3)
w, h = map(int, p[1].split())
raw = p[3]
n = 0
for y in range(155, 185):
    for x in range(27, 126):
        i = (y * w + x) * 3
        if raw[i] + raw[i+1] + raw[i+2] > 200:
            n += 1
print('RING3 文本区亮像素:', n)
# 引导器文字会造成假阳性, 真载荷文本 >450 (实测 558), 引导残留 ~370
sys.exit(0 if n > 450 else 1)
PYEOF
fi

if [ "$FAIL" -eq 0 ]; then
    echo "-- [extra] MFS Ring3 闭环检查 (行21) --"
    python3 - "$SHOT" <<'PYEOF' || FAIL=1
import sys
d = open(sys.argv[1], 'rb').read()
p = d.split(b'\n', 3)
w, h = map(int, p[1].split())
raw = p[3]
n = 0
for y in range(359, 368):
    for x in range(0, 300):
        i = (y * w + x) * 3
        if raw[i] + raw[i+1] + raw[i+2] > 180:
            n += 1
print('MFS 行21 亮像素:', n)
sys.exit(0 if n > 150 else 1)
PYEOF
fi

if [ "$FAIL" -eq 0 ]; then
    echo "-- [extra] init Ring3 心跳检查 (行23) --"
    python3 - "$SHOT" <<'PYEOF' || FAIL=1
import sys
d = open(sys.argv[1], 'rb').read()
p = d.split(b'\n', 3)
w, h = map(int, p[1].split())
raw = p[3]
n = 0
for y in range(391, 408):
    for x in range(0, 60):
        i = (y * w + x) * 3
        if raw[i] + raw[i+1] + raw[i+2] > 180:
            n += 1
print('init 行23 亮像素:', n)
# fd6→行23, 4 字符 INIT 约 128 亮像素; 无输出时接近 0
sys.exit(0 if n > 60 else 1)
PYEOF
fi

# 快照 IPC 闭环: 客户端最终输出 SNAP IPC OK (行31, fd14)
# 需要 MFS 服务带 IPC 层 —— CI 里由 Actions 的 MSVC 产物提供
if [ "$FAIL" -eq 0 ]; then
    echo "-- [extra] 快照 IPC 闭环检查 (行31) --"
    python3 tools/decode_row.py "$SHOT" font.psf 30 31 || true
    python3 - "$SHOT" <<'PYEOF_SNAP' || FAIL=1
import struct
import sys

d = open(sys.argv[1], 'rb').read()
p = d.split(b'\n', 3)
w, h = map(int, p[1].split())
raw = p[3]

fd = open('font.psf', 'rb').read()
_ver, hsize, _f, nglyph, charsize = struct.unpack('<IIIII', fd[4:24])
height, width = struct.unpack('<II', fd[24:32])
bpl = (width + 7) // 8
table = {}
for g in range(nglyph):
    base = hsize + g * charsize
    blob = bytes(fd[base + y * bpl] for y in range(height))
    table.setdefault(blob, g)

def lit(x, y):
    if x < 0 or y < 0 or x >= w or y >= h:
        return False
    i = (y * w + x) * 3
    return raw[i] + raw[i + 1] + raw[i + 2] > 180

def cell(row, col):
    y0 = row * 17
    return bytes(
        sum((1 << (width - 1 - x)) for x in range(width)
            if lit(col * (width + 1) + x, y0 + y))
        for y in range(height)
    )

# 行31 的最终态是 "SNAP IPC OK"
row = 31
text = ''
for col in range(14):
    g = table.get(cell(row, col))
    text += chr(g) if g and 32 <= g < 127 else ('?' if g is None else ' ')
text = text.rstrip()
print('快照行31 文本: %r' % text)
# 成功时形如 "SNAP IPC OK"; 字形匹配可能有偏差, 因此只要求含 OK
sys.exit(0 if ('OK' in text and 'SNAP' in text) else 1)
PYEOF_SNAP
fi

# 网卡场景: 帧通道 + init 闭环必须在有 NIC 时同样成立
# (两条单向帧通道占通道 3/4, 动态端点必须避开, 否则 READY 会被帧流量吞掉)
if [ "$FAIL" -eq 0 ] && qemu-system-x86_64 -device help 2>/dev/null | grep -q rtl8139; then
    echo "-- [extra] 网卡场景检查 (RTL8139) --"
    NSHOT=/tmp/mimicry_ci_nic.ppm
    rm -f "$NSHOT"
    ( sleep 60; echo "screendump $NSHOT"; sleep 2; echo quit ) | \
        timeout 130 qemu-system-x86_64 -hda iso_build/myos.img -m 1024M \
        -device rtl8139,netdev=n1 -netdev user,id=n1 \
        -display none -monitor stdio >/dev/null 2>&1
    if [ -f "$NSHOT" ]; then
        python3 tools/decode_row.py "$NSHOT" font.psf 21 22 23 32 || FAIL=1
        python3 - "$NSHOT" <<'PYEOF2' || FAIL=1
import sys
d = open(sys.argv[1], 'rb').read()
p = d.split(b'\n', 3)
w, h = map(int, p[1].split())
raw = p[3]

def bright(row):
    n = 0
    for y in range(row * 17, row * 17 + 17):
        for x in range(0, 120):
            i = (y * w + x) * 3
            if raw[i] + raw[i + 1] + raw[i + 2] > 180:
                n += 1
    return n

r21, r22, r23, r32 = bright(21), bright(22), bright(23), bright(32)
print('网卡场景 行21=%d 行22=%d 行23=%d 行32=%d' % (r21, r22, r23, r32))
ok = r21 > 200 and r22 > 200 and r23 > 60 and r32 > 200
sys.exit(0 if ok else 1)
PYEOF2
    else
        echo "!! 网卡场景未捕获截图"
        FAIL=1
    fi
fi

rm -rf boot
echo
if [ "$FAIL" -eq 0 ]; then
    echo "✅ CI PASS"
else
    echo "❌ CI FAIL"
fi
exit "$FAIL"
