# netdrv/Makefile — 用户态网卡驱动服务（平坦二进制）
#
# 网络规范 §8: 平坦二进制装载到 0x400000, 代码位置无关, 入口结束调 SYS_EXIT(60)。
# 本文件用 GAS / AT&T 语法。

AS      ?= x86_64-linux-gnu-as
LD      ?= ld
OBJCOPY ?= objcopy

all: netdrv.bin

netdrv.o: netdrv.S
	$(AS) -o $@ $<

netdrv.elf: netdrv.o link.ld
	$(LD) -T link.ld -nostdlib -z noexecstack --no-pie -o $@ netdrv.o

netdrv.bin: netdrv.elf
	$(OBJCOPY) -O binary $< $@
	@ls -l $@

clean:
	rm -f netdrv.o netdrv.elf netdrv.bin

.PHONY: all clean
