/* SPDX-License-Identifier: MIT
 * What the core and the shim share. The core may be 64-bit and the shim 32-bit: fixed sizes only.
 * Counters only grow, and wrap. Write the data, then the counter. */
#ifndef P8N_SHM_H
#define P8N_SHM_H

#include <linux/futex.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/syscall.h>
#include <unistd.h>

#define P8N_MAGIC 0x364e3850u   /* "P8N6"; change it with any layout change, here or in the states */
#define P8N_KEY   0x80000000u   /* in text[]: an SDL scancode, not a character */
#define P8N_RATE  22050
#define P8N_CHUNK 368           /* samples per call of PICO-8's audio callback: one tick, rounded up */
#define P8N_PCM   8192
#define P8N_TEXT  64
#define P8N_CHILD_FD 200        /* the shared memory in PICO-8: always the same number, for the states */

/* The mapping: struct p8n_shm, the shim's work space for states, a state. The last two have no memory
 * behind them until a state is asked for. */
#define P8N_WORK      (256u << 10)
#define P8N_STATE     (1u << 20)
#define P8N_MAP       (64u << 20)
#define P8N_STATE_MAX (P8N_MAP - P8N_STATE)

enum { P8N_SAVE = 1, P8N_LOAD, P8N_SIZE, P8N_TAKEN };                     /* ask */
enum { P8N_NONE, P8N_OK, P8N_BUSY, P8N_FULL, P8N_DAMAGED, P8N_OTHER, P8N_FILES, P8N_DAT,
       P8N_NEWER, P8N_KEEP };   /* answer */
enum { P8N_LOADED = 1, P8N_PICTURE, P8N_NO_VIDEO };
enum { P8N_BOX_UNKNOWN, P8N_BOX_CLOSED, P8N_BOX_OPEN };                   /* text_box; unknown: not a PICO-8 it can be seen in */

struct p8n_shm {
	uint32_t magic, size;       /* set before the start; the shim exits if they differ */
	/* the core writes */
	uint32_t tick;              /* +1 per retro_run; the shim waits on it */
	uint32_t quit;              /* 1: SDL_QUIT, and the clock runs free */
	uint32_t buttons;           /* bit 0-5 left right up down O X, 6 pause */
	uint32_t buttons2;          /* player 2, reserved: 0 */
	int32_t  mouse_x, mouse_y;  /* 0-127 */
	uint32_t mouse_buttons;     /* bit 0 left, 1 right, 2 middle */
	uint32_t text_w;            /* entries written */
	uint32_t text[P8N_TEXT];    /* a Unicode character, or P8N_KEY | SDL scancode: one tap */
	uint32_t pcm_r;             /* samples taken */
	/* the shim writes */
	uint32_t up;                /* 1 shim loaded, 2 first picture, 3 SDL has no dummy video driver */
	uint32_t done;              /* last tick PICO-8 is finished with; the core waits on it */
	uint32_t frame;             /* pictures shown; the newest is px[frame & 1] */
	uint32_t text_r;
	uint32_t pcm_w;             /* samples made */
	uint32_t ask;               /* the core: a state, please; the shim: P8N_TAKEN, then 0 with the answer */
	uint32_t answer;
	uint32_t kept;              /* a load has put this cartdata file aside already (hash of its path) */
	uint32_t resume;            /* the core, with a request: no retro_run yet, so a load is a resume */
	uint32_t text_box;          /* Splore's search box, see below */
	uint32_t spare;
	uint32_t px[2][128 * 128];  /* XRGB8888 */
	int16_t  pcm[P8N_PCM];      /* mono; index & (P8N_PCM - 1) */
};
_Static_assert(offsetof(struct p8n_shm, up) == 300, "layout");
_Static_assert(offsetof(struct p8n_shm, px) == 344, "layout");
_Static_assert(sizeof(struct p8n_shm) == 147800, "layout");

#define p8n_get(p)    __atomic_load_n(p, __ATOMIC_ACQUIRE)
#define p8n_set(p, v) __atomic_store_n(p, v, __ATOMIC_RELEASE)

/* Not FUTEX_PRIVATE_FLAG: two processes share these. The kernel wants two longs here, whatever time_t is. */
static inline void p8n_wait(uint32_t *a, uint32_t seen, long us)
{
	long ts[2] = { us / 1000000, us % 1000000 * 1000 };

	syscall(SYS_futex, a, FUTEX_WAIT, seen, ts, NULL, 0);
}

static inline void p8n_wake(uint32_t *a)
{
	syscall(SYS_futex, a, FUTEX_WAKE, 1, NULL, NULL, 0);
}

#endif
