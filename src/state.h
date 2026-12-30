/* SPDX-License-Identifier: MIT */
#include "p8n_shm.h"

void state_init(struct p8n_shm *m);
/* Does what m->ask says and puts the answer in m->answer. True after a load; *since: ticks since the state. */
int state_do(struct p8n_shm *m, uint32_t *since);
