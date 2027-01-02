# pico8-native-libretro

A libretro core that runs your own copy of PICO-8, for Linux handhelds and Android.

The core starts `pico8_64` (PICO-8's Raspberry Pi build) as a program of its own. A small library loaded into it, the
shim, hands its 128x128 picture and its sound to the core, and the buttons to PICO-8. The frontend does the rest:
scaling, shaders, menu. PICO-8's clock runs on the frontend's frames, so when the frontend pauses, PICO-8 stands still.

- PICO-8 is not included. You need `pico8_64` and `pico8.dat` from your own download.
- Not made or endorsed by Lexaloffle Games. PICO-8 is theirs.

## Using it
Put `pico8_64` and `pico8.dat` in the frontend's system folder, and the core and `pico8_native_shim64.so` together in
its core folder. Load a `.p8` or `.p8.png` cart, or start the core without content for Splore. A content path named
`Splore` (any extension, the file need not exist) means Splore too.

D-pad, B = O, A = X, Start = pause. A finger or the mouse is PICO-8's mouse. A keyboard types.

Two functions are not libretro's. `unsigned retro_has_states(void)`, 1 if a state can be saved now:
`retro_serialize_size()` has to look through all of PICO-8's memory for that, 40 to 60 ms on a slow device. And for a
frontend with an on-screen keyboard `unsigned retro_text_box(void)`, whether Splore's search box is open. 0 unknown (this build of PICO-8 does not say),
1 closed, 2 open. Text, Return and Escape go through the core's keyboard callback. Send Escape only while the box is
open: elsewhere in Splore it opens the exit menu. The box holds 22 characters and always opens empty.

PICO-8 needs an SDL2 that can run without a screen (the "dummy" video driver). Some handhelds' own SDL2 cannot; the
log says so. Put one that can in a folder and name it in `P8N_LIBS`.

## Settings
Environment variables, all optional, read when a game is loaded.

| Variable | Meaning | Default |
|---|---|---|
| `P8N_BIN` | the PICO-8 program | `pico8_64`, else `pico8_dyn`, in the system folder |
| `P8N_EXE` | where PICO-8 should think it is; it looks for `pico8.dat` there | `P8N_BIN` |
| `P8N_SHIM` | the shim | beside the core: `pico8_native_shim64.so`, or `32` for a 32-bit PICO-8 |
| `P8N_HOME` | PICO-8's own folder: settings, saves, favorites | `pico8-native` in the save folder |
| `P8N_ROOT` | the folder a cart sees as its root | the cart's folder |
| `P8N_PATH` | a folder put first on PICO-8's `PATH`, for a `wget` (Splore downloads with it) | |
| `P8N_LIBS` | PICO-8's `LD_LIBRARY_PATH`, for an SDL2; `wget` gets the frontend's instead | |
| `P8N_START` | words to put before the program, separated by tabs, the first a full path | |

With `P8N_START` the core leaves the shim to you: it ignores `P8N_SHIM` and sets no `LD_PRELOAD`. For example glibc's
own loader: `/path/ld-linux-aarch64.so.1`, `--library-path`, `/path/lib`, `--preload`, `/path/pico8_native_shim64.so`.
It must exec PICO-8, not start it as a child.

## Save states
A state is a copy of PICO-8's memory, taken between two frames, only when the frontend asks. It works in the same
session and after a restart, but only with the same `pico8_64`, SDL2, shim, firmware and kind of device; any other is
refused and the running game goes on. 10 to 20 MB, or 1 to 2 MB compressed: the part of PICO-8's memory that is a copy of
`pico8.dat` is read from that file again. None in Splore.

- The size changes with the cart's memory (`RETRO_SERIALIZATION_QUIRK_CORE_VARIABLE_SIZE`).
- Rewind would take a whole state every few frames: too slow, leave it off for this core.
- A state brings its cartdata along. If the card has newer cartdata, a load before the first `retro_run` (a resume) is
  refused, and the cart starts from the newer one. A later load, the player's own choice, is done, and the card's file is
  kept as `cdata/NAME.p8d.txt.kept`, once per cart until the frontend closes it.
- PICO-8 may write a cart's last change only when it ends, after the state. If the game has not gone on since, the shim
  gives that file a date between 1981 and 2014, made from the state and the contents, so a resume still works. Leave
  the date alone.
- A state can only be loaded after a restart if the system lets the core switch off address randomization
  (`personality`); Linux and Android do, some containers do not.

## Building
`make` builds core and shim for the machine you are on, `make check` tests them against a stand-in for PICO-8.
Needs a C compiler and SDL2's headers (only headers: neither links SDL2).

    make core CC=aarch64-linux-gnu-gcc                        # or the Android NDK's clang
    make shim64 CC=aarch64-linux-gnu-gcc SDL_CFLAGS=-I/path/to/SDL2/include
    make shim32 CC32=arm-linux-gnueabihf-gcc SDL_CFLAGS=...   # for pico8_dyn

The shim runs inside PICO-8, so it is always built for glibc, also on Android; use one no newer than the device's.

## Limits
- No rewind. Save states only fit the setup they were made on.
- One player.
- Picture and sound can stand still for a moment while Splore downloads.
- A cart's last save can be lost if the frontend is killed instead of closed.

## Credits
- **[Lexaloffle Games](https://www.lexaloffle.com/pico-8.php)** for PICO-8.
- **[UnmatchedBracket](https://github.com/UnmatchedBracket)** and **[Macs75](https://github.com/Macs75)**, whose
  [pico8-android](https://github.com/Macs75/pico8-android) ran PICO-8 on Android first. This core uses none of its code.

MIT, see [LICENSE](LICENSE).
