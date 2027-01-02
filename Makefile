# make            core and shim for this machine
# make check      both, against a stand-in for PICO-8
# make shim32     the shim for a 32-bit PICO-8 (pico8_dyn), with CC32
#
# Cross: make core CC=...  (glibc or the Android NDK);  make shim64 CC=... SDL_CFLAGS=-I...  (glibc only)
B ?= build
CC32 ?= $(CC) -m32
SDL_CFLAGS ?= $(shell sdl2-config --cflags)
SDL_LIBS ?= -lSDL2
CFLAGS ?= -O2
ALL := -D_GNU_SOURCE=1 -std=gnu11 -Wall -Wextra -fPIC $(CFLAGS)
SO := $(LDFLAGS) -shared -Wl,--no-undefined
H := src/p8n_shm.h
SHIM := src/shim.c src/state.c
# While a state is loaded there is no moment for the loader to look up a function, or for a changing stack guard.
SHIM_FLAGS := -fno-stack-protector

.PHONY: all core shim64 shim32 check clean
all: core shim64
core: $(B)/pico8_native_libretro.so
shim64: $(B)/pico8_native_shim64.so
shim32: $(B)/pico8_native_shim32.so

$(B)/pico8_native_libretro.so: src/core.c src/libretro.h $(H) | $(B)
	$(CC) $(ALL) -fvisibility=hidden -o $@ $< $(SO) -ldl
$(B)/pico8_native_shim64.so: $(SHIM) src/state.h $(H) | $(B)
	$(CC) $(ALL) $(SHIM_FLAGS) $(SDL_CFLAGS) -o $@ $(SHIM) $(SO) -Wl,-z,now -ldl
$(B)/pico8_native_shim32.so: $(SHIM) src/state.h $(H) | $(B)
	$(CC32) $(ALL) $(SHIM_FLAGS) $(SDL_CFLAGS) -o $@ $(SHIM) $(SO) -Wl,-z,now -ldl

# For the checks that count pictures: it waits for PICO-8 however busy this machine is, so a missing one is a fault.
$(B)/patient_libretro.so: src/core.c src/libretro.h $(H) | $(B)
	$(CC) $(ALL) -DRUN_US=2000000 -fvisibility=hidden -o $@ $< $(SO) -ldl
$(B)/host: test/host.c src/libretro.h | $(B)
	$(CC) $(ALL) -o $@ $< $(LDFLAGS) -ldl
$(B)/fake64: test/fake_child.c | $(B)
	$(CC) $(ALL) $(SDL_CFLAGS) -o $@ $< $(SDL_LIBS)
$(B)/fake32: test/fake_child.c | $(B)
	$(CC32) $(ALL) $(SDL_CFLAGS) -o $@ $< $(SDL_LIBS)
$(B):
	mkdir -p $@

check: all $(B)/patient_libretro.so $(B)/host $(B)/fake64
	B=$(B) CC="$(CC)" CC32="$(CC32)" MAKE="$(MAKE)" sh test/run.sh
clean:
	rm -rf $(B)
