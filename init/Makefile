# init 的 Ring3 平坦二进制（Rust no_std）
RUSTC ?= rustc
LD = ld.lld
OBJCOPY ?= x86_64-linux-gnu-objcopy

all: init.bin

rs/ring3.o: rs/ring3.rs
	$(RUSTC) --crate-type bin --target x86_64-unknown-none --edition 2021 \
	    -C panic=abort -C relocation-model=static --emit=obj -o $@ $<

init.elf: rs/ring3.o link.ld
	$(LD) -T link.ld -nostdlib --no-pie -o $@ $<

init.bin: init.elf
	$(OBJCOPY) -O binary $< $@

clean:
	rm -f rs/ring3.o init.elf init.bin

.PHONY: all clean
