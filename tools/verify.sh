#!/usr/bin/env bash
# verify.sh — 一次跑完: 交叉构建 → 重新打包镜像 → QEMU 启动 → 截图 → 按真实行解码
#
# 关键点: 每次都**重新 mkbootimg**, 避免 QEMU 跑到旧镜像 (曾多次因此误判)。
# 用法:
#   bash tools/verify.sh                 # 默认查 20..27 行 (MFS/NETDRV/init/E6)
#   bash tools/verify.sh 23              # 只查第 23 行
#   bash tools/verify.sh all             # 扫全屏
set -u
cd "$(dirname "$0")/.."
export PATH="$HOME/.cargo/bin:$PATH"

CROSS_CC=${CROSS_CC:-x86_64-linux-gnu-gcc}
CROSS_LD=${CROSS_LD:-x86_64-linux-gnu-ld}
CROSS_OBJCOPY=${CROSS_OBJCOPY:-x86_64-linux-gnu-objcopy}
MKBOOTIMG=${MKBOOTIMG:-/tmp/bootboot/mkbootimg/mkbootimg}
SHOT=${SHOT:-/tmp/mim_verify.ppm}
WAIT=${WAIT:-12}

echo "== 1/4 交叉构建 =="
make CC="$CROSS_CC" LD="$CROSS_LD" OBJCOPY="$CROSS_OBJCOPY" >/tmp/mim_verify_make.log 2>&1 || {
    echo "构建失败:"; tail -20 /tmp/mim_verify_make.log; exit 1; }
echo "   kernel.elf: $(stat -c%s kernel.elf) bytes"

echo "== 2/4 重新打包镜像 =="
mkdir -p boot/sys
cp kernel.elf boot/kernel.elf
printf 'kernel=kernel.elf\n' > boot/sys/config
"$MKBOOTIMG" iso_build/myos.json iso_build/myos.img >/tmp/mim_verify_img.log 2>&1 || {
    echo "打包失败:"; tail -5 /tmp/mim_verify_img.log; exit 1; }
echo "   myos.img: $(stat -c%s iso_build/myos.img) bytes"

echo "== 3/4 QEMU 启动截图 (轮询等 MFS 行21) =="
rm -f "$SHOT"
# MFS 的格式化+写盘+校验是 ATA PIO 逐扇区, 大镜像要 20-40s;
# 轮询截屏, 行21 一有内容就收工, 最多等 75s
(
    for i in $(seq 1 15); do
        sleep 5
        echo "screendump $SHOT"
        sleep 1
        if [ -f "$SHOT" ] && python3 - "$SHOT" >/dev/null 2>&1 <<'PYEOF_BOOT'
import sys
d = open(sys.argv[1], 'rb').read()
p = d.split(b'\n', 3)
w, h = map(int, p[1].split())
raw = p[3]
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
) | timeout 100 qemu-system-x86_64 -hda iso_build/myos.img -m 1024M \
    -display none -monitor stdio >/dev/null 2>&1
[ -f "$SHOT" ] || { echo "未拿到截图"; exit 1; }

echo "== 4/4 按真实屏幕行解码 =="
if [ "$#" -ge 1 ]; then
    python3 tools/decode_row.py "$SHOT" font.psf "$@"
else
    python3 tools/decode_row.py "$SHOT" font.psf 20 21 22 23 24 25 26 27
fi
