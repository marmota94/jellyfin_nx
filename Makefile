.PHONY: all clean check jellyfin_nx.nro

all: jellyfin_nx.nro

jellyfin_nx.nro:
	cmake -S . -B build/aurore-switch -DAURORE_PLATFORM=SWITCH -DAURORE_GRAPHICS=DEKO3D -DCMAKE_BUILD_TYPE=Release
	cmake --build build/aurore-switch
	cp build/aurore-switch/$@ $@

check: jellyfin_nx.nro
	test "$$(dd if=$< bs=1 skip=16 count=4 2>/dev/null)" = NRO0
	asset_offset=$$(od -An -tu4 -j24 -N4 $< | tr -d ' '); \
	test "$$(dd if=$< bs=1 skip="$$asset_offset" count=4 2>/dev/null)" = ASET
	grep -aqF letsencrypt-roots.pem $<

clean:
	rm -rf build jellyfin_nx.elf jellyfin_nx.lst jellyfin_nx.nacp jellyfin_nx.nro
