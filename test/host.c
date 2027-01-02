/* SPDX-License-Identifier: MIT
 * A tiny libretro frontend without a screen: host CORE CONTENT COMMAND...   (CONTENT "" means none)
 *   run N        N runs at 60 a second, then a line of numbers
 *   hz N         runs a second from here on
 *   pad MASK     hold buttons: 1 left 2 right 4 up 8 down 16 O 32 X 64 pause
 *   touch X Y    hold a finger there (0-127); touch - lets go
 *   type TEXT    keys, \n is Return, ESC is Escape
 *   box          Splore's search box: 0 unknown, 1 closed, 2 open
 *   sleep MS     no runs, as a paused frontend
 *   shot FILE    the last picture, as PPM
 *   sound FILE   append sound from here on, 16-bit stereo 22050 Hz
 *   sh COMMAND   with $CHILD, the child's pid
 *   save FILE    a state, with its size and the time it took; load FILE; rounds N: save and load N times
 *   reset, unload
 * SYSTEM_DIR and SAVE_DIR are the folders it gives the core. */
#include <dlfcn.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "../src/libretro.h"

static unsigned pad, frames, samples, px[128 * 128];
static int touch, tx, ty, ended;
static retro_keyboard_event_t key;
static FILE *pcm;

static double ms(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

static bool environment(unsigned cmd, void *data)
{
	switch (cmd) {
	case RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY: *(const char **)data = getenv("SYSTEM_DIR"); return true;
	case RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY:   *(const char **)data = getenv("SAVE_DIR"); return true;
	case RETRO_ENVIRONMENT_SET_KEYBOARD_CALLBACK: key = ((struct retro_keyboard_callback *)data)->callback; return true;
	case RETRO_ENVIRONMENT_SET_PIXEL_FORMAT:
	case RETRO_ENVIRONMENT_SET_SUPPORT_NO_GAME: return true;
	case RETRO_ENVIRONMENT_SHUTDOWN: ended = 1; return true;
	}
	return false;
}

static void video(const void *p, unsigned w, unsigned h, size_t pitch)
{
	if (!p || w != 128 || h != 128 || pitch != 512) return;
	memcpy(px, p, sizeof px);
	frames++;
}

static size_t audio(const int16_t *d, size_t n)
{
	samples += (unsigned)n;
	if (pcm) fwrite(d, 4, n, pcm);
	return n;
}

static void poll(void) {}

static int16_t input(unsigned port, unsigned dev, unsigned idx, unsigned id)
{
	static const int bit[] = { [RETRO_DEVICE_ID_JOYPAD_LEFT] = 1, [RETRO_DEVICE_ID_JOYPAD_RIGHT] = 2,
		[RETRO_DEVICE_ID_JOYPAD_UP] = 4, [RETRO_DEVICE_ID_JOYPAD_DOWN] = 8, [RETRO_DEVICE_ID_JOYPAD_B] = 16,
		[RETRO_DEVICE_ID_JOYPAD_A] = 32, [RETRO_DEVICE_ID_JOYPAD_START] = 64 };

	if (port || idx) return 0;
	if (dev == RETRO_DEVICE_JOYPAD) return id < sizeof bit / sizeof *bit && (pad & bit[id]);
	if (dev != RETRO_DEVICE_POINTER || !touch) return 0;
	return (int16_t)(id == RETRO_DEVICE_ID_POINTER_X ? (tx * 2 + 1) * 0xffff / 256 - 0x7fff :
	                 id == RETRO_DEVICE_ID_POINTER_Y ? (ty * 2 + 1) * 0xffff / 256 - 0x7fff : 1);
}

static int child(void)
{
	char p[64];
	int pid = 0;
	FILE *f;

	snprintf(p, sizeof p, "/proc/self/task/%d/children", (int)getpid());
	if ((f = fopen(p, "r"))) {
		if (fscanf(f, "%d", &pid) != 1) pid = 0;
		fclose(f);
	}
	return pid;
}

int main(int argc, char **argv)
{
	void *so = argc > 2 ? dlopen(argv[1], RTLD_NOW) : NULL;
	struct retro_game_info game = { 0 };
	double t0 = ms(), t, hz = 60, next;
	bool ok;

#define F(name) __typeof__(name) *name##_ = (__typeof__(name) *)dlsym(so, #name)
	if (!so) { fprintf(stderr, "%s\n", argc > 2 ? dlerror() : "host CORE CONTENT COMMAND..."); return 2; }
	F(retro_set_environment); F(retro_init); F(retro_set_video_refresh); F(retro_set_audio_sample_batch);
	F(retro_set_input_poll); F(retro_set_input_state); F(retro_load_game); F(retro_run); F(retro_reset);
	F(retro_unload_game); F(retro_deinit); F(retro_serialize_size); F(retro_serialize); F(retro_unserialize);
	unsigned (*box)(void) = (unsigned (*)(void))dlsym(so, "retro_text_box");
	unsigned (*has)(void) = (unsigned (*)(void))dlsym(so, "retro_has_states");
	setvbuf(stdout, NULL, _IOLBF, 0);
	if (getenv("LEAK")) dup(open(getenv("LEAK"), O_RDONLY));   /* fds the child must not get */
	retro_set_environment_(environment);
	retro_init_();
	retro_set_video_refresh_(video);
	retro_set_audio_sample_batch_(audio);
	retro_set_input_poll_(poll);
	retro_set_input_state_(input);
	game.path = argv[2];
	ok = retro_load_game_(argv[2][0] ? &game : NULL);
	printf("load %s %.0f ms, states %zu\n", ok ? "ok" : "failed", ms() - t0, retro_serialize_size_());
	if (!ok) return 1;
	for (int i = 3; i < argc; i++) {
		const char *cmd = argv[i], *a = i + 1 < argc ? argv[i + 1] : "";

		if (!strcmp(cmd, "run")) {
			int n = atoi(a), r;
			double worst = 0, start = ms();

			frames = samples = 0;
			for (r = 0, next = ms(); r < n && !ended; r++) {
				t = ms();
				retro_run_();
				if (ms() - t > worst) worst = ms() - t;
				next += 1000 / hz;
				if ((t = next - ms()) > 0) usleep((useconds_t)(t * 1000));
				else next = ms();
			}
			printf("runs %d frames %u samples %u worst %.1f ms took %.0f ended %d px %u %u %u %u %u %06x %06x %u\n", r, frames, samples,
			       worst, ms() - start, ended, px[0], px[1], px[2], px[3], px[4], px[5], px[6], px[7]);
			i++;
		} else if (!strcmp(cmd, "hz")) { hz = atof(a); i++; }
		else if (!strcmp(cmd, "pad")) { pad = (unsigned)atoi(a); i++; }
		else if (!strcmp(cmd, "touch")) {
			i++;
			if ((touch = *a != '-')) { tx = atoi(a); ty = atoi(i + 1 < argc ? argv[++i] : "0"); }
		} else if (!strcmp(cmd, "type")) {
			for (; *a; a++) key(true, *a == '\n' ? RETROK_RETURN : (unsigned)*a, (uint32_t)*a, 0);
			i++;
		} else if (!strcmp(cmd, "box")) printf("box %u\n", box());
		else if (!strcmp(cmd, "has")) printf("has %u %d\n", has(), retro_serialize_size_() != 0);
		else if (!strcmp(cmd, "sleep")) { usleep((useconds_t)atoi(a) * 1000); i++; }
		else if (!strcmp(cmd, "shot")) {
			FILE *f = fopen(a, "wb");

			if (!f) return 2;
			fprintf(f, "P6\n128 128\n255\n");
			for (int p = 0; p < 128 * 128; p++) { fputc(px[p] >> 16 & 255, f); fputc(px[p] >> 8 & 255, f); fputc(px[p] & 255, f); }
			fclose(f);
			i++;
		} else if (!strcmp(cmd, "sound")) { pcm = fopen(a, "ab"); i++; }
		else if (!strcmp(cmd, "sh")) {
			char v[16];

			snprintf(v, sizeof v, "%d", child());
			setenv("CHILD", v, 1);
			if (system(a) < 0) return 2;
			i++;
		} else if (!strcmp(cmd, "save") || !strcmp(cmd, "rounds")) {
			int rounds = strcmp(cmd, "save") ? atoi(a) : 0;
			double t1, t2, worst = 0;
			size_t n;
			char *b;

			t = ms();
			n = retro_serialize_size_();
			t1 = ms();
			b = malloc(n);
			ok = n && retro_serialize_(b, n);
			t2 = ms();
			printf("save %s size %zu size_ms %.1f save_ms %.1f\n", ok ? "ok" : "failed", n, t1 - t, t2 - t1);
			for (int r = 0; r < rounds && ok; r++) {
				t = ms();
				if ((n = retro_serialize_size_())) b = realloc(b, n);   /* it may change */
				ok = n && retro_serialize_(b, n) && retro_unserialize_(b, n);
				if (ms() - t > worst) worst = ms() - t;
				retro_run_();
			}
			if (rounds) printf("rounds %s worst %.1f ms\n", ok ? "ok" : "failed", worst);
			else if (ok) { FILE *f = fopen(a, "wb"); if (!f || fwrite(b, 1, n, f) != n || fclose(f)) return 2; }
			free(b);
			i++;
		} else if (!strcmp(cmd, "load")) {
			static char b[64 << 20];
			FILE *f = fopen(a, "rb");
			size_t n = f ? fread(b, 1, sizeof b, f) : 0;

			if (f) fclose(f);
			t = ms();
			ok = retro_unserialize_(b, n);
			printf("load %s load_ms %.1f\n", ok ? "ok" : "failed", ms() - t);
			i++;
		} else if (!strcmp(cmd, "reset")) { t = ms(); retro_reset_(); printf("reset %.0f ms\n", ms() - t); }
		else if (!strcmp(cmd, "unload")) { t = ms(); retro_unload_game_(); printf("unload %.0f ms\n", ms() - t); }
		else { fprintf(stderr, "what is %s?\n", cmd); return 2; }
	}
	if (pcm) fclose(pcm);
	retro_unload_game_();
	retro_deinit_();
	return 0;
}
