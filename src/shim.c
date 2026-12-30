/* SPDX-License-Identifier: MIT
 * Preloaded into PICO-8. Its picture, sound, input and clock go through memory shared with the core.
 * PICO-8 has one thread and so has this: sound is made inside the SDL calls PICO-8 makes anyway. */
#include <SDL.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <link.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/personality.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>
#include "state.h"

#define REAL(f) ((__typeof__(f) *)dlsym(RTLD_NEXT, #f))
#define TICK_US 16667
#define SUBSYSTEMS (SDL_INIT_AUDIO | SDL_INIT_VIDEO | SDL_INIT_EVENTS)   /* TIMER starts a thread, for a call PICO-8 never makes */

static struct {
	struct p8n_shm *m;
	pid_t parent;
	SDL_Window *win;
	int64_t now, end;          /* PICO-8's time, us, and how far this tick lets it go */
	uint32_t seen;             /* the tick end belongs to */
	uint32_t shown;            /* tick of the last picture */
	SDL_AudioCallback cb;
	void *cb_user;
	int paused, locked;
	int64_t made;              /* sound, in half samples as due() */
	uint32_t held;             /* buttons PICO-8 has been told of */
	uint32_t text_tick;        /* one text entry a tick */
	int tap;                   /* scancode to let go of */
	int quit_sent;
	char cdata[1024];          /* the cart's cartdata file, once it has asked for it */
	uint32_t saved, sum, mark; /* the last state saved or loaded: today's tick then, and as in struct cdata */
	FILE *dat;                 /* pico8.dat, while PICO-8 reads it */
	char dat_path[1024];
	int (*entering)(void);     /* PICO-8's own: is Splore's search box open? NULL: not found */
	Uint8 keys[SDL_NUM_SCANCODES];
} s;

/* Splore runs wget through sh: neither may get the shim or the core's libraries. */
static void clean_env(void)
{
	const char *rest = getenv("P8N_REST");

	unsetenv("LD_PRELOAD");
	if (!rest) return;
	if (*rest) setenv("LD_LIBRARY_PATH", rest, 1);
	else unsetenv("LD_LIBRARY_PATH");
	unsetenv("P8N_REST");
}

/* ---- Splore's search box ---- */

struct look_for { const char *name; const uint8_t *file; size_t size; void *found; };

/* The main program comes first. Its addresses are taken from here, as a loader may have started it. */
static int in_program(struct dl_phdr_info *i, size_t n, void *user)
{
	struct look_for *l = user;
	const ElfW(Ehdr) *e = (const void *)l->file;
	const ElfW(Shdr) *h = (const void *)(l->file + e->e_shoff);
	size_t len = strlen(l->name) + 1;

	(void)n;
#define INSIDE(at, len) ((at) <= l->size && (len) <= l->size - (at))
	if (l->size < sizeof *e || memcmp(e->e_ident, ELFMAG, SELFMAG) || e->e_ident[EI_CLASS] != (sizeof(void *) == 8 ? ELFCLASS64 : ELFCLASS32) ||
	    !INSIDE(e->e_shoff, e->e_shnum * sizeof *h)) return 1;
	for (int k = 0; k < e->e_shnum; k++) {
		const ElfW(Sym) *y = (const void *)(l->file + h[k].sh_offset);
		const ElfW(Shdr) *names = h + h[k].sh_link;

		if (h[k].sh_type != SHT_SYMTAB || h[k].sh_link >= e->e_shnum || !INSIDE(h[k].sh_offset, h[k].sh_size) ||
		    !INSIDE(names->sh_offset, names->sh_size)) continue;
		for (size_t left = h[k].sh_size / sizeof *y; left; left--, y++) {
			if (y->st_name >= names->sh_size || names->sh_size - y->st_name < len || !y->st_size || y->st_size > 64 ||
			    memcmp(l->file + names->sh_offset + y->st_name, l->name, len)) continue;
			/* Is that file what runs? The same code has to be there. */
			for (int p = 0; p < i->dlpi_phnum; p++) {
				const ElfW(Phdr) *seg = &i->dlpi_phdr[p];
				size_t at = y->st_value - seg->p_vaddr;
				void *code = (void *)(i->dlpi_addr + y->st_value);

				if (seg->p_type == PT_LOAD && seg->p_flags & PF_X && seg->p_flags & PF_R && y->st_value >= seg->p_vaddr &&
				    at < seg->p_filesz && y->st_size <= seg->p_filesz - at && INSIDE(seg->p_offset + at, y->st_size) &&
				    !memcmp(code, l->file + seg->p_offset + at, y->st_size)) l->found = code;
			}
		}
	}
#undef INSIDE
	return 1;
}

/* PICO-8 has a function for it, named only in its file's .symtab, where dlsym() does not look. */
static void find_entering(void)
{
	struct look_for l = { .name = "splore_entering_text" };
	int fd = open(program_invocation_name, O_RDONLY | O_CLOEXEC);
	struct stat64 t;
	void *f = MAP_FAILED;

	if (fd < 0) return;
	if (!fstat64(fd, &t) && t.st_size > 0) f = mmap(NULL, l.size = (size_t)t.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
	close(fd);
	if (f == MAP_FAILED) return;
	l.file = f;
	dl_iterate_phdr(in_program, &l);
	munmap(f, l.size);
	s.entering = (int (*)(void))l.found;
}

__attribute__((constructor)) static void load(void)
{
	const char *v = getenv("P8N_FD");
	int fd = v ? atoi(v) : -1;

	s.m = mmap(NULL, P8N_MAP, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (s.m == MAP_FAILED || s.m->magic != P8N_MAGIC || s.m->size != sizeof *s.m) {
		fprintf(stderr, "pico8-native shim: not started by a core of the same version\n");
		_exit(1);
	}
	syscall(SYS_fcntl, fd, F_SETFD, FD_CLOEXEC);   /* Android refuses ioctl(FIOCLEX) here; fcntl() asks for glibc 2.28 on 32-bit */
	s.parent = getppid();
	prctl(PR_SET_PDEATHSIG, SIGKILL);
	clean_env();
	personality((unsigned long)personality(0xffffffff) & ~(unsigned long)ADDR_NO_RANDOMIZE);   /* for wget */
	state_init(s.m);
	find_entering();
	p8n_set(&s.m->up, P8N_LOADED);
}

/* ---- clock and sound ---- */

/* A tick is 367.5 samples: count halves, so that the callbacks come in the same ticks again after a load. */
#define HALVES (2 * P8N_RATE / 60)
static int64_t due(void) { return (int64_t)p8n_get(&s.m->tick) * HALVES; }

static void pump(void)
{
	int64_t want = due();
	int16_t buf[P8N_CHUNK];

	if (!s.cb || s.locked) return;
	/* After a long stall (a download) go on from here, don't make up for it. */
	if (want - s.made > 8 * P8N_CHUNK) s.made = want - 8 * P8N_CHUNK;
	while (s.made < want) {
		uint32_t w = s.m->pcm_w;

		memset(buf, 0, sizeof buf);
		s.locked++;
		if (!s.paused) s.cb(s.cb_user, (Uint8 *)buf, sizeof buf);
		s.locked--;
		for (int i = 0; i < P8N_CHUNK; i++) s.m->pcm[(w + i) & (P8N_PCM - 1)] = buf[i];
		p8n_set(&s.m->pcm_w, w + P8N_CHUNK);
		s.made += 2 * P8N_CHUNK;
	}
}

static void show(void);

/* ---- states (state.c) ---- */

/* PICO-8 reads a cart's cartdata when the cart asks for it, and writes it all after each change. */
static FILE *note(const char *path, FILE *f)
{
	size_t len = strlen(path);

	if (strstr(path, "/cdata/") && len < sizeof s.cdata) strcpy(s.cdata, path);
	if (f && f == s.dat) s.dat = NULL;       /* closed, and this is a new one */
	if (f && len >= 10 && len < sizeof s.dat_path && !strcmp(path + len - 10, "/pico8.dat")) {
		s.dat = f;
		strcpy(s.dat_path, path);
	}
	return f;
}

FILE *fopen(const char *path, const char *how)   { return note(path, REAL(fopen)(path, how)); }
FILE *fopen64(const char *path, const char *how) { return note(path, REAL(fopen64)(path, how)); }

/* PICO-8 reads the large parts of pico8.dat straight to where they stay. */
size_t fread(void *p, size_t size, size_t n, FILE *f)
{
	static __typeof__(fread) *real;
	long at = -1;
	size_t k;

	if (!real) real = REAL(fread);
	if (f != s.dat || size * n < 65536) return real(p, size, n, f);
	at = ftell(f);
	if ((k = real(p, size, n, f)) == n) state_from_dat(s.dat_path, p, size * n, at);
	return k;
}

static uint32_t sum(const char *b, long n)
{
	uint32_t h = 2166136261u;

	while (n-- > 0) h = (h ^ (uint8_t)*b++) * 16777619u;
	return h;
}

/* -1: there is a file, but it cannot be read. */
static long read_cdata(const char *path, char *b, size_t n, int64_t *time)
{
	int fd = path[0] ? open(path, O_RDONLY | O_CLOEXEC) : -1;
	struct stat64 t;   /* 32-bit: a card's inode numbers may be larger */
	long k;

	if (fd < 0) return path[0] && errno != ENOENT ? -1 : 0;
	k = fstat64(fd, &t) ? -1 : read(fd, b, n);
	*time = t.st_mtime;
	close(fd);
	return k;
}

/* The date: 1981 to 2014. Even: vfat counts in steps of two seconds. */
static uint32_t marked(uint32_t mark, uint32_t sum) { return 347155200u + (mark ^ sum) % (1u << 29) * 2; }

/* A state brings its own cartdata, as it does everywhere, and the cart's next change writes that to the
 * card. So if the card's is another one by now, a resume (a load before the first run) is refused: the cart
 * starts from its newest cartdata. A state the player picks is loaded, and the card's file kept as FILE.kept:
 * the one from before the first such load of this session.
 *
 * PICO-8 writes up to a second late, and once more when it ends. If the game has not gone on since the state,
 * that is the state's own: last_write() gives such a file a date made from the state's mark and what is in it.
 * No other date says anything: a cart can save a moment after a state, clocks are set back, and Android may give
 * a file that is renamed over another one the old one's date. */
uint32_t cdata_before_load(const struct cdata *then)
{
	char b[8192], to[sizeof then->path + 8], tmp[sizeof then->path + 8];   /* the file has 64 numbers: under 1 KB */
	int64_t time = 0;
	long n = read_cdata(then->path, b, sizeof b, &time);
	uint32_t is = sum(b, n), who = sum(then->path, (long)strlen(then->path)) | 1;
	int fd, ok;

	if (n < 0) return P8N_KEEP;
	if (!n || is == then->sum || time == marked(then->mark, is)) return P8N_OK;
	if (s.m->resume) return P8N_NEWER;
	if (s.m->kept == who) return P8N_OK;
	snprintf(to, sizeof to, "%s.kept", then->path);
	snprintf(tmp, sizeof tmp, "%s.new", then->path);   /* the last one stays until this one is safe */
	if ((fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644)) < 0) return P8N_KEEP;
	ok = write(fd, b, (size_t)n) == n && !fsync(fd);
	if (close(fd) || !ok || rename(tmp, to)) return P8N_KEEP;
	s.m->kept = who;
	return P8N_OK;
}

/* A number only this state has. */
static uint32_t new_mark(void)
{
	struct timeval t;

	gettimeofday(&t, NULL);
	return sum((char *)&t, sizeof t) | 1;
}

/* The core wants a state saved or loaded. After a load everything here is as it was at the save,
 * so move it along to the core's tick of today. */
static void state(uint32_t ask)
{
	struct cdata now = { 0 };
	uint32_t since;

	if (ask == P8N_SAVE) {
		char b[8192];
		int64_t time;

		strcpy(now.path, s.cdata);
		now.sum = s.sum = sum(b, read_cdata(now.path, b, sizeof b, &time));
		if (!s.mark || s.saved != s.m->tick) s.mark = new_mark();   /* else two states of one moment: one mark */
		now.mark = s.mark;
		s.saved = s.m->tick;
	}
	if (state_do(s.m, ask, &now, &since)) {
		s.parent = getppid();
		s.saved = s.m->tick;
		s.seen += since;
		s.shown += since;
		s.text_tick += since;
		s.made += (int64_t)(int32_t)since * HALVES;
		show();
	}
	p8n_set(&s.m->ask, 0);
	p8n_wake(&s.m->ask);
}

/* PICO-8 has written its last. If the game has not gone on since a state was saved or loaded, as when the
 * frontend saves and quits, that belongs to the state, and its date says so. Where a date cannot be set,
 * or PICO-8 is killed before this, the resume is refused: that costs the place, not the save. */
__attribute__((destructor)) static void last_write(void)
{
	struct timespec t[2] = { { .tv_nsec = UTIME_OMIT } };
	char b[8192];
	int64_t time;
	uint32_t is;
	long n;

	if (!s.m || !s.mark || s.m->tick - s.saved > p8n_get(&s.m->quit)) return;   /* quitting takes a tick */
	if ((n = read_cdata(s.cdata, b, sizeof b, &time)) <= 0 || (is = sum(b, n)) == s.sum) return;
	t[1].tv_sec = marked(s.mark, is);
	utimensat(AT_FDCWD, s.cdata, t, 0);
}

/* PICO-8 is finished with tick t: sleep until the core gives another. */
static void wait_tick(uint32_t t)
{
	if (s.entering) s.m->text_box = s.entering() ? P8N_BOX_OPEN : P8N_BOX_CLOSED;
	p8n_set(&s.m->done, t);
	p8n_wake(&s.m->done);
	while (p8n_get(&s.m->tick) == t && !p8n_get(&s.m->quit)) {
		uint32_t ask = p8n_get(&s.m->ask);

		/* Unless the core has just given up waiting and taken it back. */
		if (ask && __atomic_compare_exchange_n(&s.m->ask, &ask, P8N_TAKEN, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
			state(ask);
			t = s.seen;
			continue;
		}
		p8n_wait(&s.m->tick, t, 1000000);
		if (getppid() != s.parent) _exit(1);
	}
	pump();
}

static uint32_t look(void)
{
	uint32_t t = p8n_get(&s.m->tick);

	s.end += (int64_t)(uint32_t)(t - s.seen) * TICK_US;
	s.seen = t;
	if (s.now < s.end - TICK_US) s.now = s.end - TICK_US;   /* too slow for this cart: time passes anyway */
	return t;
}

/* Time goes in the steps PICO-8 asks for: whole ticks at once halve a 60 fps cart. */
void SDL_Delay(Uint32 ms)
{
	pump();
	look();
	s.now += (int64_t)ms * 1000;
	while (!p8n_get(&s.m->quit) && s.now > s.end) {
		wait_tick(s.seen);
		look();
	}
	if (p8n_get(&s.m->quit)) REAL(SDL_Delay)(ms);
}

Uint32 SDL_GetTicks(void)
{
	pump();
	look();
	return (Uint32)(s.now / 1000);
}

int SDL_OpenAudio(SDL_AudioSpec *want, SDL_AudioSpec *got)
{
	if (want->freq != P8N_RATE || want->format != AUDIO_S16SYS || want->channels != 1) return -1;
	want->silence = 0;
	want->size = want->samples * 2u;
	if (got) *got = *want;
	s.cb_user = want->userdata;
	s.paused = 1;
	s.made = due();
	s.cb = want->callback;
	return 0;
}

void SDL_PauseAudio(int on) { s.paused = on; }
void SDL_LockAudio(void)    { s.locked++; }
void SDL_UnlockAudio(void)  { s.locked--; }

/* ---- picture ---- */

int SDL_Init(Uint32 flags)
{
	int n = REAL(SDL_GetNumVideoDrivers)(), i;

	for (i = 0; i < n && strcmp(REAL(SDL_GetVideoDriver)(i), "dummy"); i++);
	if (i == n) {
		p8n_set(&s.m->up, P8N_NO_VIDEO);
		_exit(1);
	}
	return REAL(SDL_Init)(flags & SUBSYSTEMS);
}

int SDL_InitSubSystem(Uint32 flags) { return REAL(SDL_InitSubSystem)(flags & SUBSYSTEMS); }

SDL_Window *SDL_CreateWindow(const char *title, int x, int y, int w, int h, Uint32 flags)
{
	(void)w; (void)h; (void)flags;
	return s.win = REAL(SDL_CreateWindow)(title, x, y, 128, 128, 0);
}

static int mode(int r, SDL_DisplayMode *m)
{
	if (r == 0) m->w = m->h = 128;
	return r;
}

int SDL_GetDesktopDisplayMode(int i, SDL_DisplayMode *m) { return mode(REAL(SDL_GetDesktopDisplayMode)(i, m), m); }
int SDL_GetCurrentDisplayMode(int i, SDL_DisplayMode *m) { return mode(REAL(SDL_GetCurrentDisplayMode)(i, m), m); }
int SDL_GetDisplayMode(int i, int k, SDL_DisplayMode *m) { return mode(REAL(SDL_GetDisplayMode)(i, k, m), m); }

int SDL_GetDisplayBounds(int i, SDL_Rect *r)
{
	(void)i;
	*r = (SDL_Rect){ 0, 0, 128, 128 };
	return 0;
}

/* One picture a tick: it holds the pause menu, which redraws without limit, and the core can
 * read the newest picture while the next is drawn. */
static void before_show(void)
{
	int64_t off;

	if (s.m->frame && look() == s.shown) wait_tick(s.shown);
	s.shown = look();
	/* PICO-8's 60 fps are 59.5 by its own clock, which would leave out a picture every two seconds.
	 * So pull the clock along until pictures fall in the middle of a tick, a little at a time:
	 * on a device too slow for the cart PICO-8 must still see that time is lost. */
	off = s.now + TICK_US / 2 - s.end;
	s.end += off > 500 ? 500 : off < -500 ? -500 : off;
}

static void show(void)
{
	SDL_Surface *f = REAL(SDL_GetWindowSurface)(s.win);
	uint32_t n = s.m->frame + 1;

	if (!f || f->w < 128 || f->h < 128) return;
	REAL(SDL_ConvertPixels)(128, 128, f->format->format, f->pixels, f->pitch,
	                        SDL_PIXELFORMAT_RGB888, s.m->px[n & 1], 128 * 4);
	p8n_set(&s.m->frame, n);
	p8n_set(&s.m->up, P8N_PICTURE);
}

void SDL_RenderPresent(SDL_Renderer *r)
{
	before_show();
	REAL(SDL_RenderPresent)(r);
	show();
}

int SDL_UpdateWindowSurface(SDL_Window *w)
{
	int r;

	before_show();
	r = REAL(SDL_UpdateWindowSurface)(w);
	show();
	return r;
}

/* ---- input ---- */

static int key(SDL_Event *e, int code, int down)
{
	s.keys[code] = (Uint8)down;
	e->type = down ? SDL_KEYDOWN : SDL_KEYUP;
	e->key.state = (Uint8)down;
	e->key.windowID = REAL(SDL_GetWindowID)(s.win);
	e->key.keysym.scancode = code;
	e->key.keysym.sym = REAL(SDL_GetKeyFromScancode)(code);
	return 1;
}

static void utf8(char *o, uint32_t c)
{
	if (c < 0x80) *o++ = (char)c;
	else if (c < 0x800) { *o++ = (char)(0xc0 | c >> 6); *o++ = (char)(0x80 | (c & 63)); }
	else if (c < 0x10000) {
		*o++ = (char)(0xe0 | c >> 12);
		*o++ = (char)(0x80 | (c >> 6 & 63));
		*o++ = (char)(0x80 | (c & 63));
	}
	*o = 0;
}

int SDL_PollEvent(SDL_Event *e)
{
	static const Uint8 code[] = { SDL_SCANCODE_LEFT, SDL_SCANCODE_RIGHT, SDL_SCANCODE_UP, SDL_SCANCODE_DOWN,
	                              SDL_SCANCODE_Z, SDL_SCANCODE_X, SDL_SCANCODE_RETURN };
	uint32_t t = p8n_get(&s.m->tick), b = p8n_get(&s.m->buttons), diff = b ^ s.held, r = s.m->text_r;

	pump();
	if (!e) return REAL(SDL_PollEvent)(e);
	memset(e, 0, sizeof *e);
	if (p8n_get(&s.m->quit) && !s.quit_sent) {
		s.quit_sent = 1;
		e->type = SDL_QUIT;
		return 1;
	}
	for (int i = 0; i < (int)sizeof code; i++)
		if (diff >> i & 1) {
			s.held ^= 1u << i;
			return key(e, code[i], b >> i & 1);
		}
	if (t != s.text_tick && s.tap) {
		int k = s.tap;

		s.tap = 0;
		s.text_tick = t;
		return key(e, k, 0);
	}
	if (t != s.text_tick && r != p8n_get(&s.m->text_w)) {
		uint32_t c = s.m->text[r % P8N_TEXT];

		s.text_tick = t;
		p8n_set(&s.m->text_r, r + 1);
		if (!(c & P8N_KEY)) {
			e->type = SDL_TEXTINPUT;
			e->text.windowID = REAL(SDL_GetWindowID)(s.win);
			utf8(e->text.text, c);
			return 1;
		}
		c = (c & ~P8N_KEY) % SDL_NUM_SCANCODES;
		if (!s.keys[c]) return key(e, s.tap = (int)c, 1);   /* else a button holds it already */
	}
	return REAL(SDL_PollEvent)(e);
}

const Uint8 *SDL_GetKeyboardState(int *n)
{
	if (n) *n = SDL_NUM_SCANCODES;
	return s.keys;
}

/* The dummy window never gets focus, and PICO-8 reads no keys without it. */
SDL_Window *SDL_GetKeyboardFocus(void) { return s.win; }

Uint32 SDL_GetMouseState(int *x, int *y)
{
	uint32_t b = s.m->mouse_buttons;

	if (x) *x = s.m->mouse_x;
	if (y) *y = s.m->mouse_y;
	return (b & 1 ? SDL_BUTTON_LMASK : 0) | (b & 2 ? SDL_BUTTON_RMASK : 0) | (b & 4 ? SDL_BUTTON_MMASK : 0);
}

int SDL_NumJoysticks(void) { return 0; }

/* ---- rest ---- */

/* PICO-8 looks for pico8.dat beside its program, which may have been started by a loader. */
ssize_t readlink(const char *path, char *buf, size_t n)
{
	const char *exe = getenv("P8N_EXE");
	size_t len;

	if (!exe || strcmp(path, "/proc/self/exe")) return REAL(readlink)(path, buf, n);
	len = strlen(exe);
	if (len > n) len = n;
	memcpy(buf, exe, len);
	return (ssize_t)len;
}
