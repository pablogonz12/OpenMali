/* SPDX-License-Identifier: MIT */
#define _POSIX_C_SOURCE 200809L
#include "kbase_wait_worker.h"
#include <errno.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>

struct state { atomic_int releases, lost; atomic_ulong target; };
static int release(void *data, uint64_t target)
{
	struct state *s = data;
	atomic_store(&s->target, target);
	atomic_fetch_add(&s->releases, 1);
	return 0;
}
static void lost(void *data) { struct state *s = data; atomic_store(&s->lost, 1); }
static int release_failure(void *data, uint64_t target)
{
	(void)data; (void)target;
	return -1;
}
static int until(atomic_int *value, int expected)
{
	struct timespec nap = {0, 1000000};
	for (int i = 0; i < 2000; i++) {
		if (atomic_load(value) == expected) return 0;
		nanosleep(&nap, NULL);
	}
	return -1;
}
int main(void)
{
	struct state s = {0};
	struct kb_wait_worker *w = NULL;
	int a = -1, p[2] = {-1, -1};
	uint64_t one = 1;
	if (kb_wait_worker_create(&w, release, lost, &s)) return 1;
	a = eventfd(0, EFD_CLOEXEC);
	if (a < 0 || pipe(p) || kb_wait_worker_submit(w, a, 7) ||
	    kb_wait_worker_submit(w, p[0], 8)) return 1;
	if (kb_wait_worker_wait_published(w, 7, 10) != -ETIMEDOUT) return 1;
	close(p[1]); p[1] = -1;
	struct timespec nap = {0, 20000000};
	nanosleep(&nap, NULL);
	if (atomic_load(&s.releases) || atomic_load(&s.lost)) return 1;
	if (write(a, &one, sizeof(one)) != sizeof(one) ||
	    until(&s.lost, 1) || atomic_load(&s.releases) != 1 ||
	    atomic_load(&s.target) != 7 ||
	    kb_wait_worker_wait_published(w, 8, 0) != -EIO) return 1;
	kb_wait_worker_destroy(w);
	close(a); close(p[0]);
	atomic_store(&s.lost, 0);
	if (kb_wait_worker_create(&w, release, lost, &s)) return 1;
	a = eventfd(0, EFD_CLOEXEC);
	if (a < 0 || kb_wait_worker_submit(w, a, 9)) return 1;
	close(a);
	kb_wait_worker_destroy(w);
	atomic_store(&s.releases, 0);
	atomic_store(&s.lost, 0);
	if (kb_wait_worker_create(&w, release, lost, &s)) return 1;
	a = eventfd(1, EFD_CLOEXEC);
	if (a < 0 || kb_wait_worker_submit(w, a, 11)) return 1;
	close(a); /* worker owns its own reference */
	if (until(&s.releases, 1) || atomic_load(&s.target) != 11 ||
	    atomic_load(&s.lost) || kb_wait_worker_wait_published(w, 11, 1000)) return 1;
	kb_wait_worker_destroy(w);
	atomic_store(&s.lost, 0);
	if (kb_wait_worker_create(&w, release_failure, lost, &s)) return 1;
	a = eventfd(1, EFD_CLOEXEC);
	if (a < 0 || kb_wait_worker_submit(w, a, 12)) return 1;
	close(a);
	if (until(&s.lost, 1)) return 1;
	kb_wait_worker_destroy(w);
	puts("ordered wait worker: ready and delayed success, ordered error, release failure and cancellation passed");
	return 0;
}
