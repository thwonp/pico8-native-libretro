/* SPDX-License-Identifier: MIT
 * Stands in for PICO-8: the same SDL calls in the same order, and a picture that says what it knows.
 * X takes more memory, O writes cartdata.
 * FAKE: 60, 30, menu (redraws without limit), hang, stubborn (ignores SDL_QUIT), exit, sh. */
#include <SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static Uint32 calls, level;
static struct block { struct block *next; Uint32 n, v[]; } *blocks;

static void sound(void *u, Uint8 *b, int len)
{
	(void)u;
	calls++;
	for (int i = 0; i < len / 2; i++) ((Sint16 *)b)[i] = (Sint16)(++level & 0x7fff);
}

/* X: as a cart that takes more memory, in large and small pieces. */
static void grow(Uint32 seed)
{
	for (int i = 0; i < 300; i++) {
		Uint32 n = i % 100 ? 50 : 500000;
		struct block *b = malloc(sizeof *b + n * 4);

		if (!b) exit(1);
		for (Uint32 k = 0; k < n; k++) b->v[k] = seed + k;
		b->n = n;
		b->next = blocks;
		blocks = b;
	}
}

static Uint32 check(void)
{
	Uint32 good = 0;

	for (struct block *b = blocks; b; b = b->next, good++)
		for (Uint32 k = 1; k < b->n; k++) if (b->v[k] != b->v[0] + k) return 0xffffff;
	return good;
}

int main(int argc, char **argv)
{
	const char *how = getenv("FAKE") ? getenv("FAKE") : "60", *home = argc > 2 ? argv[2] : ".";
	SDL_AudioSpec want = { .freq = 22050, .format = AUDIO_S16SYS, .channels = 1, .samples = 1024, .callback = sound };
	Uint32 px[128 * 128] = { 0 }, loops = 0, frames = 0, text = 0, last, step, downs = 0;
	SDL_Window *win;
	SDL_Renderer *ren;
	SDL_Texture *tex;
	char path[4096];
	FILE *f;

	snprintf(path, sizeof path, "%s/args", home);
	if ((f = fopen(path, "w"))) {
		for (int i = 0; i < argc; i++) fprintf(f, "%s\n", argv[i]);
		fclose(f);
	}
	snprintf(path, sizeof path, "%s/cdata", home);
	mkdir(path, 0755);
	snprintf(path, sizeof path, "%s/log", home);
	if (!fopen(path, "w")) return 1;   /* stays open, as PICO-8's */
	if (!strcmp(how, "exit")) return 0;
	if (SDL_Init(0xf231)) return 1;
	win = SDL_CreateWindow("fake", 0, 0, 512, 512, SDL_WINDOW_FULLSCREEN_DESKTOP);
	ren = SDL_CreateRenderer(win, -1, 0);
	tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_RGB888, SDL_TEXTUREACCESS_STREAMING, 128, 128);
	if (!tex || SDL_OpenAudio(&want, NULL)) return 1;
	SDL_PauseAudio(0);
	step = strcmp(how, "30") ? 16803 : 33607;   /* as measured in PICO-8 0.2.7 */
	last = SDL_GetTicks();
	for (;;) {
		SDL_Event e;
		const Uint8 *k = SDL_GetKeyboardState(NULL);
		int x, y;
		Uint32 b = SDL_GetMouseState(&x, &y);

		loops++;
		while (SDL_PollEvent(&e)) {
			if (e.type == SDL_TEXTINPUT) text = (Uint8)e.text.text[0];
			if (e.type == SDL_KEYDOWN && e.key.keysym.scancode == SDL_SCANCODE_X) grow(frames);
			if (e.type == SDL_KEYDOWN && e.key.keysym.scancode == SDL_SCANCODE_Z) {   /* cartdata */
				snprintf(path, sizeof path, "%s/cdata/a.p8d.txt", home);
				if ((f = fopen(path, "w"))) { fprintf(f, "%u\n", frames); fclose(f); }
			}
			if (e.type == SDL_KEYDOWN) downs = downs * 256 + e.key.keysym.scancode;
			if (e.type == SDL_QUIT && strcmp(how, "stubborn")) {
				snprintf(path, sizeof path, "%s/saved", home);
				if ((f = fopen(path, "w"))) fclose(f);
				return 0;
			}
		}
		if (!strcmp(how, "hang") && frames == 120) for (;;) sleep(1);
		if (!strcmp(how, "sh") && frames == 1) {
			snprintf(path, sizeof path, "env >%s/env; wget >%s/wget; ls -l /proc/self/fd >%s/fds", home, home, home);
			if (system(path)) return 1;
		}
		if (strcmp(how, "menu")) {
			/* PICO-8's own loop: the time in ms, frames counted in fractions. */
			if ((Uint64)(SDL_GetTicks() - last) * 1000 < (Uint64)frames * step) {
				SDL_Delay(1);
				continue;
			}
		}
		px[0] = ++frames;
		px[1] = loops & 0xffffff;
		px[2] = calls;
		px[3] = k[SDL_SCANCODE_LEFT] | k[SDL_SCANCODE_RIGHT] << 1 | k[SDL_SCANCODE_UP] << 2 | k[SDL_SCANCODE_DOWN] << 3 |
		        k[SDL_SCANCODE_Z] << 4 | k[SDL_SCANCODE_X] << 5 | k[SDL_SCANCODE_RETURN] << 6;
		px[4] = text;
		px[5] = (Uint32)x << 16 | (Uint32)y << 8 | b;
		px[6] = downs & 0xffffff;
		px[7] = blocks ? check() : 0;
		SDL_UpdateTexture(tex, NULL, px, 128 * 4);
		SDL_RenderCopy(ren, tex, NULL, NULL);
		SDL_RenderPresent(ren);
	}
}
