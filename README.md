# pico8-native-libretro

A libretro core that runs your own copy of PICO-8. Work in progress, nothing to use yet.

The core starts `pico8_64` (PICO-8's Raspberry Pi build) as a program of its own. A small library loaded into it
hands its 128x128 picture and its sound to the core, and the buttons to PICO-8. The frontend does the rest: scaling,
shaders, menu.

- PICO-8 is not included. You need `pico8_64` and `pico8.dat` from your own download.
- Not made or endorsed by Lexaloffle Games. PICO-8 is theirs.
- No save states, rewind or fast-forward.

MIT, see [LICENSE](LICENSE).
