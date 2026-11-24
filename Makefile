.DEFAULT_GOAL := all

APP_TITLE := Jellyfin NX
APP_AUTHOR := Jellyfin NX contributors
APP_VERSION := 0.1.0

include $(DEVKITPRO)/libnx/switch_rules

ARCH := -march=armv8-a+crc+crypto -mtune=cortex-a57 -mtp=soft -fPIE
CFLAGS := -O2 -g -Wall -Wextra $(ARCH)
CPPFLAGS := -I$(LIBNX)/include $(shell $(PORTLIBS)/bin/aarch64-none-elf-pkg-config --cflags libcurl)
LDFLAGS := -specs=$(LIBNX)/switch.specs $(ARCH) -Wl,-Map,build/jellyfin_nx.map
LIBS := -L$(LIBNX)/lib $(shell $(PORTLIBS)/bin/aarch64-none-elf-pkg-config --static --libs libcurl) -lnx
LD := $(CC)
OFILES := build/main.o build/jellyfin.o
NROFLAGS := --nacp=jellyfin_nx.nacp --icon=$(LIBNX)/default_icon.jpg

.PHONY: all clean check
all: jellyfin_nx.nro

jellyfin_nx.nro: jellyfin_nx.elf jellyfin_nx.nacp
jellyfin_nx.elf: $(OFILES)

build/%.o: source/%.c Makefile | build
	$(CC) $(CPPFLAGS) $(CFLAGS) -MMD -MP -c $< -o $@

build:
	mkdir -p $@

check: jellyfin_nx.nro
	test "$$(dd if=$< bs=1 skip=16 count=4 2>/dev/null)" = NRO0

clean:
	rm -rf build jellyfin_nx.elf jellyfin_nx.lst jellyfin_nx.nacp jellyfin_nx.nro

-include $(OFILES:.o=.d)
