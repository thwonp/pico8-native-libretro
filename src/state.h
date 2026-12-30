/* SPDX-License-Identifier: MIT */
#include "p8n_shm.h"

/* The cart's cartdata file when a state was saved. */
struct cdata {
	char path[1024];   /* "": the cart has none */
	int64_t time;
	uint32_t sum, spare;
};

void state_init(struct p8n_shm *m);
/* PICO-8 has read n bytes of pico8.dat, from offset at, to p. */
void state_from_dat(const char *path, const void *p, size_t n, long at);
/* Does what is asked (P8N_SAVE...) and puts the answer in m->answer. True after a load; *since: ticks since the state. */
int state_do(struct p8n_shm *m, uint32_t ask, const struct cdata *now, uint32_t *since);
/* In shim.c: the last question before a load. Anything but P8N_OK refuses it. */
uint32_t cdata_before_load(const struct cdata *then);
