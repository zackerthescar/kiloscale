# KiloScale R600 GOP driver (gnu-efi).  make GNUEFI=<gnu-efi prefix> [OUT=dir]
GNUEFI ?= $(shell nix build --no-link --print-out-paths nixpkgs\#gnu-efi)
OUT ?= ../../.build/gop
CC ?= gcc
CFLAGS = -O2 -Wall -Wextra -Wno-unused-parameter -fpic -fshort-wchar -mno-red-zone \
  -ffreestanding -fno-stack-protector -fno-stack-check -fno-strict-aliasing \
  -fno-builtin -fvisibility=hidden -mno-sse -mno-mmx -fno-asynchronous-unwind-tables -DHAVE_USE_MS_ABI \
  -I$(GNUEFI)/include/efi -I$(GNUEFI)/include/efi/x86_64

all: $(OUT)/r600gop.efi

$(OUT)/r600gop.so: r600gop.c
	mkdir -p $(OUT)
	$(CC) $(CFLAGS) $(XCFLAGS) -c r600gop.c -o $(OUT)/r600gop.o
	ld -nostdlib -shared -Bsymbolic -znocombreloc -T $(GNUEFI)/lib/elf_x86_64_efi.lds \
	  $(GNUEFI)/lib/crt0-efi-x86_64.o $(OUT)/r600gop.o -L$(GNUEFI)/lib -lgnuefi \
	  -o $@

$(OUT)/r600gop.efi: $(OUT)/r600gop.so
	objcopy -j .text -j .sdata -j .data -j .rodata -j .dynamic -j .dynsym \
	  -j .rel -j .rela -j '.rel.*' -j '.rela.*' -j .reloc \
	  -O efi-bsdrv-x86_64 $< $@
	python3 fixpe.py $@
