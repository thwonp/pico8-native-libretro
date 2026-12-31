/* SPDX-License-Identifier: MIT
 * Save states of the whole process. PICO-8 has one thread, and while it waits for a tick that thread is in the
 * shim. So a state is all private memory that can differ, and the CPU registers. The work is done on a stack
 * in the shared memory, which is not part of a state.
 *
 * A state from another process fits only if that one had the same program and libraries at the same
 * addresses: the core turns address randomization off, and anything that differs is found and refused
 * before the running game is touched. Heap and mappings are brought to the state's shape.
 *
 * PICO-8 keeps 11 MB of pico8.dat in memory, as it is in the file. Those pages are not stored but read from
 * the file again, if it still says the same. */
#include <fcntl.h>
#include <link.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <ucontext.h>
#include "state.h"

#define PAGE    4096u         /* unit of copying; the system's pages may be larger */
#define REGIONS 256
#define SPANS   8             /* PICO-8 0.2.7 has 5 */
#define PAGES   (32768u * 8)  /* 1 GB of address space */

enum { DATA, RELRO, STACK };

struct region { uint64_t start, end, kind; };
struct span { uint64_t start, end, at; };   /* memory that was read from pico8.dat, from offset at */

struct state {
	uint32_t magic, size;     /* size: of all of it, set last */
	uint64_t sum;             /* of everything from brk on */
	uint64_t ident, files;    /* what has to be the same */
	uint64_t brk;
	uint32_t tick, n;
	_Alignas(16) uint8_t cpu[8192];
	struct region r[REGIONS];
	struct span from[SPANS];
	uint64_t from_sum;           /* of the pages that are not stored for being in pico8.dat */
	struct cdata cdata;
	uint8_t stored[PAGES / 8];   /* a bit for each page of the regions, in order; the others are as in pico8.dat,
	                              * or zero where no span is */
	_Alignas(16) uint8_t page[];
};
_Static_assert(sizeof(ucontext_t) <= 8192, "cpu");
_Static_assert(offsetof(struct state, page) == sizeof(struct state), "no gap: sizes are counted from the end of it");

/* In the shared memory too: it must survive a load. */
struct work {
	ucontext_t here, there;
	uint32_t ask, answer;
	uint32_t n;
	struct region r[REGIONS];     /* this process now */
	uint64_t ident, files, code;  /* code: hash of all program code, once per process */
	uint32_t n_relro;
	struct region relro[64];
	struct span from[SPANS];
	int dat;                      /* pico8.dat, open */
	char dat_path[4096];          /* this process's, not the state's */
	int full;
	uint64_t brk;                 /* before grow() */
	_Alignas(16) uint8_t page[PAGE];
	char text[128 << 10];
	_Alignas(16) char stack[64 << 10];
};
_Static_assert(sizeof(struct work) <= P8N_STATE - P8N_WORK, "work");

static struct work *w;
static struct state *st;
static nlink_t threads;

/* glibc from 2.35 on: a few bytes in the thread block that belong to the kernel (rseq). It may kill a
 * process that changes them, so a load leaves them alone. */
extern const ptrdiff_t __rseq_offset __attribute__((weak));
static size_t rseq_size, sys_page;
static struct span from[SPANS];
static char dat[4096];

static uint64_t hash(uint64_t h, const void *p, size_t n)
{
	const uint8_t *b = p;
	uint64_t v;

	for (; n >= 8; n -= 8, b += 8) {
		memcpy(&v, b, 8);
		h = (h ^ v) * 0x9e3779b97f4a7c15u;
		h ^= h >> 32;
	}
	for (; n; n--) h = (h ^ *b++) * 0x100000001b3u;
	return h;
}

static nlink_t count_threads(void)
{
	struct stat s;

	return stat("/proc/self/task", &s) ? 0 : s.st_nlink;
}

static uint64_t hex(char **p)
{
	uint64_t v = 0;

	for (;; ++*p) {
		int c = **p;

		if (c >= '0' && c <= '9') v = v * 16 + (uint64_t)(c - '0');
		else if (c >= 'a' && c <= 'f') v = v * 16 + (uint64_t)(c - 'a' + 10);
		else return v;
	}
}

static int add_relro(struct dl_phdr_info *i, size_t n, void *u)
{
	(void)n; (void)u;
	for (int k = 0; k < i->dlpi_phnum; k++)
		if (i->dlpi_phdr[k].p_type == PT_GNU_RELRO && w->n_relro < 64) {
			uint64_t a = i->dlpi_addr + i->dlpi_phdr[k].p_vaddr;

			w->relro[w->n_relro++] = (struct region){ a & ~(uint64_t)(PAGE - 1), a + i->dlpi_phdr[k].p_memsz, 0 };
		}
	return 0;
}

static int in_relro(uint64_t a)
{
	for (uint32_t i = 0; i < w->n_relro; i++)
		if (a >= w->relro[i].start && a < w->relro[i].end) return 1;
	return 0;
}

/* The memory of this process into w->r, and into w->ident what a state cannot bring along. */
static int look(void)
{
	int fd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
	size_t n = 0;
	ssize_t k;
	uint64_t code = 0, h, v[3] = { (uintptr_t)w, (uintptr_t)__builtin_thread_pointer(), getauxval(AT_HWCAP) };

	if (fd < 0) return 0;
	while (n < sizeof w->text - 1 && (k = read(fd, w->text + n, sizeof w->text - 1 - n)) > 0) n += (size_t)k;
	close(fd);
	w->text[n] = 0;
	if (n == sizeof w->text - 1) return 0;
	w->n = w->n_relro = 0;
	dl_iterate_phdr(add_relro, NULL);
	h = hash(0, v, sizeof v);
	for (char *p = w->text, *eol; *p; p = eol + 1) {
		uint64_t m[3], inode;
		char *perm, *name;
		int kind = -1;

		if (!(eol = strchr(p, '\n'))) return 0;
		*eol = 0;
		m[0] = hex(&p); p++;
		m[1] = hex(&p); p++;
		perm = p; p += 5;
		m[2] = hex(&p); p++;
		hex(&p); p++; hex(&p); p++;           /* device */
		inode = strtoull(p, &name, 10);
		while (*name == ' ') name++;
		if (perm[3] == 's') continue;         /* the memory shared with the core */
		if (!strncmp(name, "[stack", 6)) kind = STACK;
		else if (perm[1] == 'w') kind = DATA;
		else if (inode && perm[0] == 'r' && perm[2] != 'x' && in_relro(m[0])) kind = RELRO;
		if (perm[2] == 'x' && kind >= 0 && kind != STACK) return 0;   /* code made at run time: not PICO-8 */
		if (kind >= 0) {
			if (w->n == REGIONS) return 0;
			w->r[w->n++] = (struct region){ m[0], m[1], (uint64_t)kind };
		}
		if (kind == STACK) h = hash(h, &m[1], 8);
		else if (inode || (*name == '[' && kind < 0)) {
			h = hash(hash(h, m, sizeof m), perm, 4);
			if (perm[0] == 'r' && perm[2] == 'x' && !w->code && strcmp(name, "[vsyscall]"))
				code = hash(code, (void *)(uintptr_t)m[0], m[1] - m[0]);
		}
	}
	if (!w->code) w->code = code | 1;
	w->ident = hash(h, &w->code, 8);

	/* Open files: PICO-8 keeps its log open. The same ones have to be open under the same numbers. */
	w->files = 0;
	for (int i = 3; i < 64; i++) {
		char *name, link[32] = "/proc/self/fd/";

		link[14] = (char)('0' + i / 10); link[15] = (char)('0' + i % 10); link[16] = 0;
		if (i < 10) { link[14] = link[15]; link[15] = 0; }
		if ((k = syscall(SYS_readlinkat, AT_FDCWD, link, w->text, 4096)) <= 0) continue;
		w->text[k] = 0;
		if ((name = strstr(w->text, ":["))) k = name - w->text;   /* socket:[a new number each time] */
		w->files = hash(hash(w->files, &i, sizeof i), w->text, (size_t)k);
	}
	return 1;
}

static int zero(const void *p)
{
	const uint64_t *a = p, *e = a + PAGE / 8;

	for (; a < e; a += 4)
		if (a[0] | a[1] | a[2] | a[3]) return 0;
	return 1;
}

static uint32_t all_pages(const struct region *r, uint32_t n)
{
	uint64_t k = 0;

	while (n--) k += (r[n].end - r[n].start) / PAGE;
	return k > PAGES ? PAGES + 1 : (uint32_t)k;
}

static uint64_t sum(void)
{
	return hash(0, &st->brk, st->size - offsetof(struct state, brk));
}

/* Where a page is in pico8.dat, or -1. */
static int64_t in_dat(const struct span *f, uint64_t p)
{
	for (int i = 0; i < SPANS; i++)
		if (p >= f[i].start && p + PAGE <= f[i].end) return (int64_t)(f[i].at + (p - f[i].start));
	return -1;
}

static int read_dat(int64_t at) { return pread(w->dat, w->page, PAGE, (off_t)at) == PAGE; }

static int has_to_be_stored(const uint8_t *p)
{
	int64_t at = in_dat(w->from, (uintptr_t)p);

	return at < 0 ? !zero(p) : !read_dat(at) || memcmp(p, w->page, PAGE);
}

/* Freed memory can stay mapped, and would make the size far too large: so not just all there is. */
static uint32_t used_pages(void)
{
	uint32_t k = 0;

	for (uint32_t i = 0; i < w->n; i++)
		for (uint64_t p = w->r[i].start; p < w->r[i].end; p += PAGE) k += (uint32_t)has_to_be_stored((void *)(uintptr_t)p);
	return k;
}

static uint32_t save(void)
{
	uint32_t i = 0;
	uint8_t *out = st->page, *top = (uint8_t *)st + P8N_STATE_MAX;

	if (all_pages(w->r, w->n) > PAGES) return P8N_FULL;
	st->magic = P8N_MAGIC;
	st->ident = w->ident;
	st->files = w->files;
	st->brk = (uint64_t)syscall(SYS_brk, 0);
	st->n = w->n;
	memcpy(st->cpu, &w->here, sizeof w->here);
	memcpy(st->r, w->r, sizeof w->r);
	memcpy(st->from, w->from, sizeof w->from);
	st->from_sum = 0;
	memset(st->stored, 0, sizeof st->stored);
	for (uint32_t k = 0; k < w->n; k++)
		for (uint8_t *p = (uint8_t *)(uintptr_t)w->r[k].start; p < (uint8_t *)(uintptr_t)w->r[k].end; p += PAGE, i++) {
			if (!has_to_be_stored(p)) {
				if (in_dat(w->from, (uintptr_t)p) >= 0) st->from_sum = hash(st->from_sum, p, PAGE);
				continue;
			}
			if (top - out < (long)PAGE) return P8N_FULL;
			memcpy(out, p, PAGE);
			out += PAGE;
			st->stored[i / 8] |= (uint8_t)(1u << i % 8);
		}
	st->size = (uint32_t)(out - (uint8_t *)st);
	st->sum = sum();
	return P8N_OK;
}

static uint32_t fits(void)
{
	uint32_t pages = 0, all;
	uint64_t h = 0;

	if (st->magic != P8N_MAGIC || st->n > REGIONS) return P8N_DAMAGED;
	if ((all = all_pages(st->r, st->n)) > PAGES) return P8N_DAMAGED;
	for (uint32_t i = 0; i < all; i++) pages += st->stored[i / 8] >> i % 8 & 1;
	if (st->size != sizeof *st + (uint64_t)pages * PAGE || st->size > P8N_STATE_MAX) return P8N_DAMAGED;
	if (st->sum != sum()) return P8N_DAMAGED;
	if (st->ident != w->ident) return P8N_OTHER;
	if (st->files != w->files) return P8N_FILES;
	all = 0;
	for (uint32_t k = 0; k < st->n; k++)
		for (uint64_t p = st->r[k].start; p < st->r[k].end; p += PAGE, all++) {
			int64_t at = st->stored[all / 8] >> all % 8 & 1 ? -1 : in_dat(st->from, p);

			if (at < 0) continue;
			if (!read_dat(at)) return P8N_DAT;
			h = hash(h, w->page, PAGE);
		}
	return h == st->from_sum ? P8N_OK : P8N_DAT;
}

/* A page of a state into its place; in NULL: zeros. */
static void put(uint8_t *p, const uint8_t *in)
{
	uintptr_t hole = &__rseq_offset ? (uintptr_t)__builtin_thread_pointer() + (uintptr_t)__rseq_offset : 0;
	size_t n = PAGE;

	if (hole - (uintptr_t)p < PAGE) {
		size_t at = hole - (uintptr_t)p, next = at + rseq_size;

		if (next < PAGE) {
			if (in) memcpy(p + next, in + next, PAGE - next);
			else memset(p + next, 0, PAGE - next);
		}
		n = at;
	}
	if (in) memcpy(p, in, n);
	else memset(p, 0, n);
}

/* Calls act for each piece of a that is not in b. Both are sorted. */
static void minus(const struct region *a, uint32_t na, const struct region *b, uint32_t nb,
                  void (*act)(const struct region *whole, uint64_t start, uint64_t end))
{
	for (const struct region *x = a; x < a + na; x++) {
		uint64_t at = x->start;

		for (const struct region *y = b; y < b + nb && y->start < x->end; y++) {
			if (y->end <= at) continue;
			if (y->start > at) act(x, at, y->start);
			at = y->end;
		}
		if (at < x->end) act(x, at, x->end);
	}
}

static void add(const struct region *r, uint64_t start, uint64_t end)
{
	void *p = (void *)(uintptr_t)start;

	if (r->kind == STACK) *(volatile char *)p = 0;   /* it grows */
	else if (mmap(p, end - start, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) != p) w->full = 1;
}

static void drop(const struct region *r, uint64_t start, uint64_t end)
{
	if (r->kind != STACK) munmap((void *)(uintptr_t)start, end - start);
}

static void ungrow(void)
{
	minus(st->r, st->n, w->r, w->n, drop);
	syscall(SYS_brk, (void *)(uintptr_t)w->brk);
}

/* Gets the memory that the state has and this process has not, or changes nothing. */
static uint32_t grow(void)
{
	uint64_t now = w->brk = (uint64_t)syscall(SYS_brk, 0);

	/* The kernel keeps the heap's end itself; the rest are mappings like any other. */
	if (st->brk > now && ((uint64_t)syscall(SYS_brk, (void *)(uintptr_t)st->brk) != st->brk || !look())) {
		syscall(SYS_brk, (void *)(uintptr_t)now);   /* not ungrow: w->r may be half a list */
		return P8N_FULL;
	}
	w->full = 0;
	minus(st->r, st->n, w->r, w->n, add);
	if (!w->full) return P8N_OK;
	ungrow();
	return P8N_FULL;
}

/* From here on there is no way back, and nothing may use this process's own data. */
static void load(void)
{
	const uint8_t *in = st->page;
	uint32_t i = 0;

	if ((uint64_t)syscall(SYS_brk, 0) != st->brk &&   /* larger than the state's */
	    ((uint64_t)syscall(SYS_brk, (void *)(uintptr_t)st->brk) != st->brk || !look())) _exit(1);
	minus(st->r, st->n, w->r, w->n, add);   /* what lies where the larger heap was; else grow() has done it */
	if (w->full) _exit(1);
	minus(w->r, w->n, st->r, st->n, drop);
	for (uint32_t k = 0; k < st->n; k++)
		for (uint8_t *p = (uint8_t *)(uintptr_t)st->r[k].start; p < (uint8_t *)(uintptr_t)st->r[k].end; p += PAGE, i++) {
			int has = st->stored[i / 8] >> i % 8 & 1;
			int64_t at = has ? -1 : in_dat(st->from, (uintptr_t)p);

			if (st->r[k].kind == RELRO) {
				/* The same but for the stack and pointer guards, which are new in every process. */
				uintptr_t a = (uintptr_t)p & ~(uintptr_t)(sys_page - 1);

				if (has && memcmp(p, in, PAGE)) {
					if (mprotect((void *)a, sys_page, PROT_READ | PROT_WRITE)) _exit(1);
					memcpy(p, in, PAGE);
					mprotect((void *)a, sys_page, PROT_READ);
				}
			} else if (has) put(p, in);
			else if (at >= 0) {
				if (!read_dat(at)) _exit(1);
				put(p, w->page);
			}
			else if (!zero(p)) put(p, NULL);
			if (has) in += PAGE;
		}
}

static void work(void)
{
	ucontext_t *back = &w->here;

	w->answer = P8N_BUSY;
	memcpy(w->from, from, sizeof from);
	if (count_threads() == threads && look()) {
		/* After look, which lists the open files. Without it everything is stored. */
		if ((w->dat = open(w->dat_path, O_RDONLY | O_CLOEXEC)) < 0) memset(w->from, 0, sizeof w->from);
		if (w->ask == P8N_SAVE) w->answer = save();
		else if (w->ask == P8N_SIZE) {
			w->answer = P8N_OK;
			st->size = (uint32_t)sizeof *st + used_pages() * PAGE;
		} else if (w->ask == P8N_LOAD && (w->answer = fits()) == P8N_OK && (w->answer = grow()) == P8N_OK) {
			if ((w->answer = cdata_before_load(&st->cdata)) == P8N_OK) {
				load();
				back = (ucontext_t *)st->cpu;
			} else ungrow();
		}
		if (w->dat >= 0) close(w->dat);
	}
	setcontext(back);
}

void state_from_dat(const char *path, const void *p, size_t n, long at)
{
	static int k;

	if (k == SPANS || at < 0 || strlen(path) >= sizeof dat) return;
	strcpy(dat, path);
	if (w) strcpy(w->dat_path, dat);
	from[k++] = (struct span){ (uintptr_t)p, (uintptr_t)p + n, (uint64_t)at };
}

void state_init(struct p8n_shm *m)
{
	w = (struct work *)((char *)m + P8N_WORK);
	st = (struct state *)((char *)m + P8N_STATE);
	strcpy(w->dat_path, dat);
	threads = count_threads();
	/* Not getauxval(AT_PAGESZ): 0 where glibc before 2.36 is started as a program and the kernel is an old one (glibc bug 23293). */
	sys_page = (size_t)getpagesize();
	rseq_size = getauxval(27 /* AT_RSEQ_FEATURE_SIZE */);
	if (rseq_size < 32) rseq_size = 32;
}

/* After a load this returns where the state was saved, with that time's memory: only what is shared is new. */
int state_do(struct p8n_shm *m, uint32_t ask, const struct cdata *now, uint32_t *since)
{
	w->ask = ask;
	if (w->ask == P8N_SAVE) {
		st->tick = m->tick;
		st->cdata = *now;
	}
	getcontext(&w->there);
	w->there.uc_stack.ss_sp = w->stack;
	w->there.uc_stack.ss_size = sizeof w->stack;
	w->there.uc_link = NULL;
	makecontext(&w->there, work, 0);
	swapcontext(&w->here, &w->there);
	m->answer = w->answer;
	*since = m->tick - st->tick;
	return w->ask == P8N_LOAD && w->answer == P8N_OK;
}
