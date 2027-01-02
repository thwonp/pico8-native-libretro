/* SPDX-License-Identifier: MIT
 * A libretro core that runs the user's own PICO-8 as a child process. A shim loaded into it (shim.c)
 * shares its picture and sound, and takes its clock from here: one tick per retro_run. */
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/personality.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "libretro.h"
#include "p8n_shm.h"

#define START_MS 10000   /* to the first picture */
#define STOP_MS  1500    /* from SDL_QUIT to the exit; PICO-8 saves in between */
#ifndef RUN_US           /* make check has a build with another */
#define RUN_US   10000   /* longest wait inside one retro_run */
#endif
#define STATE_MS 500     /* for PICO-8 to come to a tick's end when a state is wanted */

#define KEY_RETURN    40   /* SDL scancodes */
#define KEY_ESCAPE    41
#define KEY_BACKSPACE 42

extern char **environ;

static retro_environment_t env_cb;
static retro_video_refresh_t video_cb;
static retro_audio_sample_batch_t audio_cb;
static retro_input_poll_t poll_cb;
static retro_input_state_t input_cb;

static struct {
	struct p8n_shm *m;         /* NULL: nothing runs; mapped for P8N_MAP bytes */
	int shm;                   /* its memfd, as long as m is there */
	pid_t pid;
	uint32_t frame;            /* last one given to the frontend */
	bool splore;               /* no states there */
	int told;                  /* the frontend knows PICO-8 has ended */
	bool ran;                  /* a retro_run since the cart was loaded */
	char bin[PATH_MAX], shim[PATH_MAX], home[PATH_MAX], root[PATH_MAX], desktop[PATH_MAX], cart[PATH_MAX];
	char start[PATH_MAX];      /* P8N_START, cut into words */
	char *argv[64];
} c;

static void say(enum retro_log_level level, const char *fmt, ...)
{
	struct retro_log_callback log;
	char line[PATH_MAX + 256];
	va_list a;

	va_start(a, fmt);
	vsnprintf(line, sizeof line, fmt, a);
	va_end(a);
	if (env_cb(RETRO_ENVIRONMENT_GET_LOG_INTERFACE, &log) && log.log) log.log(level, "[PICO-8] %s\n", line);
	else fprintf(stderr, "[PICO-8] %s\n", line);
}

static int64_t now_us(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (int64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000;
}

/* ---- the child ---- */

static int child_ended(void)
{
	siginfo_t i = { 0 };

	if (!c.pid) return 1;
	if (waitid(P_PID, (id_t)c.pid, &i, WEXITED | WNOHANG | WNOWAIT) == 0) {
		if (!i.si_pid) return 0;
		kill(-c.pid, SIGKILL);   /* a download it has left behind; before the reaping, while the number is still its own */
		waitpid(c.pid, NULL, 0);
	}
	c.pid = 0;
	return 1;
}

/* One tick, and up to RUN_US for PICO-8 to finish with it. */
static void tick(void)
{
	int64_t end = now_us() + RUN_US, left;
	uint32_t t = c.m->tick + 1, d;

	p8n_set(&c.m->tick, t);
	p8n_wake(&c.m->tick);
	while ((d = p8n_get(&c.m->done)) != t && (left = end - now_us()) > 0) p8n_wait(&c.m->done, d, (long)left);
}

static void stop(void)
{
	int64_t end = now_us() + STOP_MS * 1000;

	if (!c.m) return;
	p8n_set(&c.m->quit, 1);
	p8n_set(&c.m->tick, c.m->tick + 1);
	p8n_wake(&c.m->tick);
	while (!child_ended()) {
		if (now_us() > end) {
			say(RETRO_LOG_WARN, "PICO-8 did not quit in time and was killed");
			kill(-c.pid, SIGKILL);
			while (waitpid(c.pid, NULL, 0) < 0 && errno == EINTR);
			c.pid = 0;
			break;
		}
		nanosleep(&(struct timespec){ 0, 2000000 }, NULL);
	}
	munmap(c.m, P8N_MAP);
	close(c.shm);
	c.m = NULL;
}

/* environ with some variables replaced; one malloc for the list, the strings stay the caller's. */
static char **child_env(char *const *add)
{
	size_t n = 0, k = 0;
	char **out;

	while (environ[n]) n++;
	for (size_t i = 0; add[i]; i++) n++;
	if (!(out = malloc((n + 1) * sizeof *out))) return NULL;
	for (size_t i = 0; environ[i]; i++) {
		size_t j = 0;

		while (add[j] && strncmp(environ[i], add[j], strcspn(add[j], "=") + 1)) j++;
		if (!add[j]) out[k++] = environ[i];
	}
	while (*add) out[k++] = *add++;
	out[k] = NULL;
	return out;
}

/* Or PICO-8 keeps the frontend's sockets, sound device and display open. Between fork and exec, so no
 * opendir; and Android's close() aborts on an fd that has another owner. */
static void close_fds(int keep, int keep2)
{
	_Alignas(8) char buf[2048];
	int dir = open("/proc/self/fd", O_RDONLY | O_DIRECTORY);
	long n;

	while ((n = syscall(SYS_getdents64, dir, buf, sizeof buf)) > 0)
		for (long i = 0; i < n; i += *(unsigned short *)(buf + i + 16)) {
			int fd = atoi(buf + i + 19);   /* struct linux_dirent64: d_reclen, d_name */

			if (fd > 2 && fd != keep && fd != keep2 && fd != dir) syscall(SYS_close, fd);
		}
	syscall(SYS_close, dir);
}

static void run_child(pid_t parent, int shm, int err, char **envp)
{
	sigset_t none;
	int null = open("/dev/null", O_RDWR), e;

	setpgid(0, 0);
	sigemptyset(&none);
	sigprocmask(SIG_SETMASK, &none, NULL);
	signal(SIGPIPE, SIG_DFL);
	signal(SIGCHLD, SIG_DFL);
	prctl(PR_SET_PDEATHSIG, SIGKILL);
	if (getppid() != parent) _exit(1);
	dup2(null, 0);
	dup2(null, 1);   /* carts' printh */
	if (err == P8N_CHILD_FD) err = fcntl(err, F_DUPFD_CLOEXEC, P8N_CHILD_FD + 1);
	if (shm != P8N_CHILD_FD) syscall(SYS_dup3, shm, P8N_CHILD_FD, 0);
	else fcntl(shm, F_SETFD, 0);
	close_fds(P8N_CHILD_FD, err);
	/* The same addresses every time, or a state fits only the process it was made in. If it fails: just that. */
	personality((unsigned long)personality(0xffffffff) | ADDR_NO_RANDOMIZE);
	execve(c.argv[0], c.argv, envp);
	e = errno;
	if (write(err, &e, sizeof e) < 0) _exit(126);
	_exit(127);
}

static bool start(void)
{
	static char fdv[32], exe[PATH_MAX + 16], preload[PATH_MAX + 16], path[2 * PATH_MAX], libs[PATH_MAX], rest[2 * PATH_MAX];
	char *add[10], **envp;
	const char *v, *old;
	int fd, p[2], e = 0, n = 0;
	pid_t self = getpid();
	int64_t end;

	c.frame = 0;
	c.told = 0;
	fd = (int)syscall(SYS_memfd_create, "pico8-native", 1u /* MFD_CLOEXEC */);
	if (fd < 0 || ftruncate(fd, P8N_MAP) || pipe2(p, O_CLOEXEC)) {
		say(RETRO_LOG_ERROR, "no shared memory: %s", strerror(errno));
		if (fd >= 0) close(fd);
		return false;
	}
	c.m = mmap(NULL, P8N_MAP, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (c.m == MAP_FAILED) {
		c.m = NULL;
		close(fd);
	}
	c.shm = fd;

	snprintf(fdv, sizeof fdv, "P8N_FD=%d", P8N_CHILD_FD);
	snprintf(exe, sizeof exe, "P8N_EXE=%s", (v = getenv("P8N_EXE")) && *v ? v : c.bin);
	add[n++] = fdv;
	add[n++] = exe;
	add[n++] = "SDL_VIDEODRIVER=dummy";
	add[n++] = "SDL_AUDIODRIVER=dummy";
	add[n++] = "SDL_RENDER_DRIVER=software";
	if (!c.start[0]) {
		snprintf(preload, sizeof preload, "LD_PRELOAD=%s", c.shim);
		add[n++] = preload;
	}
	if ((v = getenv("P8N_PATH")) && *v) {
		old = getenv("PATH");
		snprintf(path, sizeof path, "PATH=%s:%s", v, old ? old : "/usr/bin:/bin");
		add[n++] = path;
	}
	if ((v = getenv("P8N_LIBS")) && *v) {
		/* Only that folder: the list's length moves the loader's memory, and states fit only the same. */
		old = getenv("LD_LIBRARY_PATH");
		snprintf(libs, sizeof libs, "LD_LIBRARY_PATH=%s", v);
		snprintf(rest, sizeof rest, "P8N_REST=%s", old ? old : "");   /* for wget */
		add[n++] = libs;
		add[n++] = rest;
	}
	add[n] = NULL;

	envp = child_env(add);
	if (c.m && envp) {
		c.m->magic = P8N_MAGIC;
		c.m->size = sizeof *c.m;
		c.m->mouse_x = c.m->mouse_y = 64;
		c.pid = fork();
		if (c.pid == 0) run_child(self, fd, p[1], envp);
	}
	free(envp);
	close(p[1]);
	if (!c.m || c.pid <= 0) {
		say(RETRO_LOG_ERROR, "could not start a process: %s", strerror(errno));
		close(p[0]);
		c.pid = 0;
		stop();
		return false;
	}
	while ((n = (int)read(p[0], &e, sizeof e)) < 0 && errno == EINTR);
	close(p[0]);
	if (n > 0) say(RETRO_LOG_ERROR, "could not run %s: %s", c.argv[0], strerror(e));

	for (end = now_us() + START_MS * 1000; now_us() < end; tick()) {
		uint32_t up = p8n_get(&c.m->up);

		if (up == P8N_PICTURE) {
			p8n_set(&c.m->pcm_r, p8n_get(&c.m->pcm_w));
			return true;
		}
		if (!child_ended()) continue;
		if (up == P8N_NO_VIDEO)
			say(RETRO_LOG_ERROR, "This SDL2 cannot run without a screen (it has no \"dummy\" video driver). "
			    "Put an SDL2 that can in a folder and set P8N_LIBS to that folder.");
		else if (n == 0)
			say(RETRO_LOG_ERROR, "PICO-8 ended before its first picture%s",
			    up ? "" : ", and before the shim was loaded: wrong kind of shim, or a missing library");
		stop();
		return false;
	}
	say(RETRO_LOG_ERROR, "no picture from PICO-8 in %d s%s", START_MS / 1000,
	    c.m->up ? "" : ": the shim was not loaded");
	stop();
	return false;
}

/* ---- what to run ---- */

static const char *dir_of(unsigned cmd)
{
	const char *d = NULL;

	return env_cb(cmd, &d) && d && *d ? d : ".";
}

static void make_dirs(const char *dir)
{
	char p[PATH_MAX];

	snprintf(p, sizeof p, "%s", dir);
	for (char *s = p + 1; *s; s++)
		if (*s == '/') { *s = 0; mkdir(p, 0755); *s = '/'; }
	mkdir(p, 0755);
}

static bool is_splore(const char *path)
{
	const char *name = strrchr(path, '/'), *dot;

	name = name ? name + 1 : path;
	dot = strrchr(name, '.');
	return (dot ? dot - name : (long)strlen(name)) == 6 && !strncasecmp(name, "splore", 6);
}

static bool find_program(void)
{
	const char *v = getenv("P8N_BIN"), *sys = dir_of(RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY);

	snprintf(c.bin, sizeof c.bin, "%s", v ? v : "");
	if (!c.bin[0]) snprintf(c.bin, sizeof c.bin, "%s/pico8_64", sys);
	if (!(v && *v) && access(c.bin, R_OK)) snprintf(c.bin, sizeof c.bin, "%s/pico8_dyn", sys);
	if (!access(c.bin, R_OK)) return true;
	if (v && *v) say(RETRO_LOG_ERROR, "PICO-8 is not at %s (P8N_BIN)", c.bin);
	else say(RETRO_LOG_ERROR, "PICO-8 not found: put pico8_64 and pico8.dat from your own copy in %s", sys);
	return false;
}

static bool find_shim(void)
{
	const char *v = getenv("P8N_SHIM"), *slash;
	char head[5] = "";
	int fd = open(c.bin, O_RDONLY | O_CLOEXEC);
	Dl_info me;

	if (fd >= 0) {
		if (read(fd, head, sizeof head) < 0) head[4] = 0;
		close(fd);
	}
	if (v && *v) {
		snprintf(c.shim, sizeof c.shim, "%s", v);
	} else {
		if (!dladdr((void *)find_shim, &me) || !me.dli_fname) return false;
		slash = strrchr(me.dli_fname, '/');
		snprintf(c.shim, sizeof c.shim, "%.*spico8_native_shim%s.so",
		         slash ? (int)(slash + 1 - me.dli_fname) : 0, me.dli_fname, head[4] == 1 ? "32" : "64");
	}
	if (!access(c.shim, R_OK)) return true;
	say(RETRO_LOG_ERROR, "the shim is missing: %s", c.shim);
	return false;
}

static bool set_up(const char *content)
{
	const char *v, *slash;
	bool splore = c.splore = !content || is_splore(content);
	int n = 0;

	if (!splore && access(content, R_OK)) {
		say(RETRO_LOG_ERROR, "cannot read the cart %s: %s", content, strerror(errno));
		return false;
	}
	snprintf(c.start, sizeof c.start, "%s", (v = getenv("P8N_START")) ? v : "");
	if (!find_program() || (!c.start[0] && !find_shim())) return false;

	if ((v = getenv("P8N_HOME")) && *v) snprintf(c.home, sizeof c.home, "%s", v);
	else snprintf(c.home, sizeof c.home, "%s/pico8-native", dir_of(RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY));
	snprintf(c.desktop, sizeof c.desktop, "%.*s/desktop", PATH_MAX - 16, c.home);
	snprintf(c.root, sizeof c.root, "%.*s/carts", PATH_MAX - 16, c.home);
	make_dirs(c.desktop);
	make_dirs(c.root);
	if (!splore) {
		snprintf(c.cart, sizeof c.cart, "%s", content);
		if ((v = getenv("P8N_ROOT")) && *v) snprintf(c.root, sizeof c.root, "%s", v);
		else if ((slash = strrchr(content, '/')))
			snprintf(c.root, sizeof c.root, "%.*s", (int)(slash - content), content);
		else strcpy(c.root, ".");
	}

	for (char *w = strtok(c.start, "\t"); w && n < 40; w = strtok(NULL, "\t")) c.argv[n++] = w;
	c.argv[n++] = c.bin;
	c.argv[n++] = "-home";          c.argv[n++] = c.home;
	c.argv[n++] = "-root_path";     c.argv[n++] = c.root;
	c.argv[n++] = "-desktop";       c.argv[n++] = c.desktop;
	c.argv[n++] = "-joystick";      c.argv[n++] = "0";
	c.argv[n++] = "-pixel_perfect"; c.argv[n++] = "1";   /* 0 makes PICO-8 ask SDL for a Raspberry Pi driver */
	if (splore) c.argv[n++] = "-splore";
	else {
		c.argv[n++] = "-kiosk";   /* before -run: no Favourite in the pause menu, on which PICO-8 0.2.7 crashes after -run */
		c.argv[n++] = "-run"; c.argv[n++] = c.cart;
	}
	c.argv[n] = NULL;
	return true;
}

/* ---- states: PICO-8's whole memory, copied by the shim (state.c) ---- */

static uint8_t *state_mem(void) { return (uint8_t *)c.m + P8N_STATE; }

/* A state starts with a magic number and its size. */
static uint32_t state_size(const void *state)
{
	uint32_t v[2];

	memcpy(v, state, sizeof v);
	return v[1] <= P8N_STATE_MAX ? v[1] : 0;
}

/* Has the shim do it; PICO-8 stands still between two ticks meanwhile. */
static uint32_t ask(uint32_t what)
{
	int64_t end = now_us() + STATE_MS * 1000;
	uint32_t a, mine;

	if (!c.m || c.splore || child_ended()) return P8N_NONE;
	c.m->resume = !c.ran;
	p8n_set(&c.m->ask, what);
	while ((a = p8n_get(&c.m->ask))) {
		if (now_us() > end) {
			if (child_ended()) return P8N_NONE;
			mine = what;   /* take it back, if the shim has not begun */
			if (__atomic_compare_exchange_n(&c.m->ask, &mine, 0, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return P8N_BUSY;
		}
		p8n_wake(&c.m->tick);
		p8n_wait(&c.m->ask, a, 2000);
	}
	return c.m->answer;
}

/* Of the state's memory, from..to goes back to the system. */
static void give_back(size_t from, size_t to)
{
	if (madvise(state_mem() + from, to - from, MADV_REMOVE))   /* a small kernel may have no madvise */
		fallocate(c.shm, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, (off_t)(P8N_STATE + from), (off_t)(to - from));
}

static bool done(const char *what, uint32_t answer)
{
	static const char *const why[] = { "no PICO-8 running, or Splore", "", "PICO-8 is busy", "it does not fit", "the state is damaged",
		"the state is from another PICO-8, shim, firmware or device", "PICO-8 has other files open than in the state",
		"pico8.dat is another one", "the cartdata on the card is newer", "the newer cartdata could not be kept" };

	/* Give the memory back; it would do for the next one, but there may never be one. */
	if (c.m) give_back(0, P8N_STATE_MAX);
	if (answer == P8N_OK) return true;
	say(RETRO_LOG_WARN, "could not %s the state: %s", what, answer < sizeof why / sizeof *why ? why[answer] : "?");
	return false;
}

/* What it is now and 1 to 2 MB more, in whole MB: it seldom changes, and PICO-8 may still do a little before the save. */
RETRO_API size_t retro_serialize_size(void)
{
	if (ask(P8N_SIZE) != P8N_OK || !state_size(state_mem())) return 0;
	return (state_size(state_mem()) + 0x1fffffu) & ~(size_t)0xfffff;
}

RETRO_API bool retro_serialize(void *d, size_t n)
{
	uint32_t a = ask(P8N_SAVE), size, part;

	if (a == P8N_OK) {
		size = state_size(state_mem());
		if (size && size <= n) {
			/* Given back as it is copied: twice 16 MB is a lot where there are 100. */
			for (uint32_t i = 0; i < size; i += part) {
				part = size - i < 1u << 20 ? size - i : 1u << 20;
				memcpy((char *)d + i, state_mem() + i, part);
				if (part == 1u << 20) give_back(i, i + part);
			}
			memset((char *)d + size, 0, n - size);
		} else a = P8N_FULL;
	}
	return done("save", a);
}

RETRO_API bool retro_unserialize(const void *d, size_t n)
{
	uint32_t size = n >= 8 ? state_size(d) : 0, a = P8N_DAMAGED;

	if (!c.m) return false;
	if (size >= 8 && size <= n && size <= P8N_STATE_MAX) {
		memcpy(state_mem(), d, size);
		a = ask(P8N_LOAD);
	}
	if (a == P8N_OK) c.m->pcm_r = p8n_get(&c.m->pcm_w);
	if (a == P8N_NONE && !c.splore && !c.ran) {   /* a resume that PICO-8 did not survive: refused like any other, and the cart starts afresh */
		say(RETRO_LOG_WARN, "PICO-8 ended while loading the state: starting it again");
		stop();
		start();
	}
	return done("load", a);
}

/* ---- libretro ---- */

static void RETRO_CALLCONV keyboard(bool down, unsigned code, uint32_t ch, uint16_t mods)
{
	uint32_t v = code == RETROK_RETURN ? P8N_KEY | KEY_RETURN
	           : code == RETROK_BACKSPACE ? P8N_KEY | KEY_BACKSPACE
	           : code == RETROK_ESCAPE ? P8N_KEY | KEY_ESCAPE
	           : ch >= 32 && ch != 127 && ch < 0x10000 ? ch : 0;

	(void)mods;
	if (!down || !v || !c.m || c.m->text_w - p8n_get(&c.m->text_r) >= P8N_TEXT) return;
	c.m->text[c.m->text_w % P8N_TEXT] = v;
	p8n_set(&c.m->text_w, c.m->text_w + 1);
}

RETRO_API void retro_set_environment(retro_environment_t cb)
{
	bool yes = true;
	struct retro_keyboard_callback kb = { keyboard };

	env_cb = cb;
	cb(RETRO_ENVIRONMENT_SET_SUPPORT_NO_GAME, &yes);
	cb(RETRO_ENVIRONMENT_SET_KEYBOARD_CALLBACK, &kb);
}

RETRO_API bool retro_load_game(const struct retro_game_info *game)
{
	enum retro_pixel_format fmt = RETRO_PIXEL_FORMAT_XRGB8888;
	uint64_t quirks = RETRO_SERIALIZATION_QUIRK_CORE_VARIABLE_SIZE | RETRO_SERIALIZATION_QUIRK_PLATFORM_DEPENDENT;

	if (!env_cb(RETRO_ENVIRONMENT_SET_PIXEL_FORMAT, &fmt)) return false;
	env_cb(RETRO_ENVIRONMENT_SET_SERIALIZATION_QUIRKS, &quirks);
	stop();
	c.ran = false;
	return set_up(game ? game->path : NULL) && start();
}

static void read_input(void)
{
	static const uint8_t pad[] = { RETRO_DEVICE_ID_JOYPAD_LEFT, RETRO_DEVICE_ID_JOYPAD_RIGHT, RETRO_DEVICE_ID_JOYPAD_UP,
	                               RETRO_DEVICE_ID_JOYPAD_DOWN, RETRO_DEVICE_ID_JOYPAD_B, RETRO_DEVICE_ID_JOYPAD_A,
	                               RETRO_DEVICE_ID_JOYPAD_START };
	uint32_t b = 0;
	int x, y, down;

	poll_cb();
	for (unsigned i = 0; i < sizeof pad; i++)
		if (input_cb(0, RETRO_DEVICE_JOYPAD, 0, pad[i])) b |= 1u << i;
	x = input_cb(0, RETRO_DEVICE_POINTER, 0, RETRO_DEVICE_ID_POINTER_X);
	y = input_cb(0, RETRO_DEVICE_POINTER, 0, RETRO_DEVICE_ID_POINTER_Y);
	down = input_cb(0, RETRO_DEVICE_POINTER, 0, RETRO_DEVICE_ID_POINTER_PRESSED) != 0;
	if (down || x || y) {   /* a lifted finger reports 0,0: stay where it was */
		x = (x + 0x7fff) * 128 / 0xffff;
		y = (y + 0x7fff) * 128 / 0xffff;
		c.m->mouse_x = x < 0 ? 0 : x > 127 ? 127 : x;
		c.m->mouse_y = y < 0 ? 0 : y > 127 ? 127 : y;
	}
	c.m->mouse_buttons = (uint32_t)down;
	p8n_set(&c.m->buttons, b);
}

static void send_sound(void)
{
	static int16_t out[P8N_PCM][2];
	uint32_t r = c.m->pcm_r, have = p8n_get(&c.m->pcm_w) - r, n = P8N_RATE / 60 + (c.m->tick & 1);

	if (have > P8N_PCM) have = P8N_PCM;
	if (have > n + P8N_CHUNK) n = have - P8N_CHUNK;   /* behind after a slow run: catch up, or it stays late */
	if (n > have) n = have;
	for (uint32_t i = 0; i < n; i++) out[i][0] = out[i][1] = c.m->pcm[(r + i) & (P8N_PCM - 1)];
	c.m->pcm_r = r + n;
	if (n) audio_cb(out[0], n);
}

RETRO_API void retro_run(void)
{
	uint32_t f;

	c.ran = true;
	if (child_ended()) {
		poll_cb();
		video_cb(NULL, 128, 128, 0);
		if (!c.told) {
			c.told = 1;
			say(RETRO_LOG_INFO, "PICO-8 has ended");
			env_cb(RETRO_ENVIRONMENT_SHUTDOWN, NULL);
		}
		return;
	}
	read_input();
	tick();
	f = p8n_get(&c.m->frame);
	video_cb(f != c.frame ? c.m->px[f & 1] : NULL, 128, 128, 128 * 4);
	c.frame = f;
	send_sound();
}

RETRO_API void retro_reset(void)
{
	uint32_t kept = c.m ? c.m->kept : 0;

	stop();
	start();
	if (c.m) c.m->kept = kept;
}

RETRO_API void retro_get_system_info(struct retro_system_info *i)
{
	*i = (struct retro_system_info){ .library_name = "PICO-8 (native)", .library_version = "0.1",
	                                 .valid_extensions = "p8|png", .need_fullpath = true };
}

RETRO_API void retro_get_system_av_info(struct retro_system_av_info *i)
{
	*i = (struct retro_system_av_info){ .geometry = { 128, 128, 128, 128, 1.0f }, .timing = { 60.0, P8N_RATE } };
}

/* Not libretro's: whether Splore's search box is open, so that the frontend can bring up a keyboard.
 * 0 unknown (this PICO-8 does not say), 1 closed, 2 open. As of the last retro_run. */
RETRO_API unsigned retro_text_box(void);
RETRO_API unsigned retro_text_box(void) { return c.m ? p8n_get(&c.m->text_box) : P8N_BOX_UNKNOWN; }

/* Not libretro's: whether there are states now, without the 40 to 60 ms that retro_serialize_size() takes on a slow device. */
RETRO_API unsigned retro_has_states(void);
RETRO_API unsigned retro_has_states(void) { return c.m && !c.splore && !child_ended(); }

RETRO_API unsigned retro_api_version(void) { return RETRO_API_VERSION; }
RETRO_API unsigned retro_get_region(void) { return RETRO_REGION_NTSC; }
RETRO_API void retro_init(void) {}
RETRO_API void retro_deinit(void) { stop(); }
RETRO_API void retro_unload_game(void) { stop(); }
RETRO_API void retro_set_video_refresh(retro_video_refresh_t cb) { video_cb = cb; }
RETRO_API void retro_set_audio_sample(retro_audio_sample_t cb) { (void)cb; }
RETRO_API void retro_set_audio_sample_batch(retro_audio_sample_batch_t cb) { audio_cb = cb; }
RETRO_API void retro_set_input_poll(retro_input_poll_t cb) { poll_cb = cb; }
RETRO_API void retro_set_input_state(retro_input_state_t cb) { input_cb = cb; }
RETRO_API void retro_set_controller_port_device(unsigned port, unsigned device) { (void)port; (void)device; }
RETRO_API void retro_cheat_reset(void) {}
RETRO_API void retro_cheat_set(unsigned i, bool on, const char *code) { (void)i; (void)on; (void)code; }
RETRO_API bool retro_load_game_special(unsigned t, const struct retro_game_info *g, size_t n) { (void)t; (void)g; (void)n; return false; }
RETRO_API void *retro_get_memory_data(unsigned id) { (void)id; return NULL; }
RETRO_API size_t retro_get_memory_size(unsigned id) { (void)id; return 0; }
