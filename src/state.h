/* SPDX-License-Identifier: MIT */
#include "p8n_shm.h"

void state_init(struct p8n_shm *m);
/* PICO-8 has read n bytes of pico8.dat, from offset at, to p. */
void state_from_dat(const char *path, const void *p, size_t n, long at);
/* Does what is asked (P8N_SAVE...) and puts the answer in m->answer. True after a load; *since: ticks since the state. */
int state_do(struct p8n_shm *m, uint32_t ask, uint32_t *since);
