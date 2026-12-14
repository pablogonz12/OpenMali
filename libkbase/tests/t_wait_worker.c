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
/* eventfd value 1 means success, 2 means a signalled fence with an error. */
static int fake_status(void *data, int fd, int *status)
{
	(void)data;
	uint64_t value;
	if (read(fd, &value, sizeof(value)) != sizeof(value)) return -1;
	*status = value == 1 ? 1 : -EIO;
	return 0;
}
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
	if (kb_wait_worker_create_with_status(&w, release, lost, &s, fake_status)) return 1;
	a = eventfd(0, EFD_CLOEXEC);
	if (a < 0 || pipe(p) || kb_wait_worker_submit(w, a, 7) ||
	    kb_wait_worker_submit(w, p[0], 8)) return 1;
	if (kb_wait_worker_wait_published(w, 7, 10) != -ETIMEDOUT) return 1;
	if (kb_wait_worker_wait_started(w, 7, 1000)) return 1;
	close(p[1]); p[1] = -1;
	if (atomic_load(&s.releases) || atomic_load(&s.lost)) return 1;
	if (write(a, &one, sizeof(one)) != sizeof(one) ||
	    until(&s.lost, 1) || atomic_load(&s.releases) != 1 ||
	    atomic_load(&s.target) != 7 ||
	    kb_wait_worker_wait_published(w, 8, 0) != -EIO) return 1;
	kb_wait_worker_destroy(w);
	close(a); close(p[0]);
	atomic_store(&s.lost, 0);
	if (kb_wait_worker_create_with_status(&w, release, lost, &s, fake_status)) return 1;
	a = eventfd(0, EFD_CLOEXEC);
	if (a < 0 || kb_wait_worker_submit(w, a, 9)) return 1;
	close(a);
	kb_wait_worker_destroy(w);
	atomic_store(&s.releases, 0);
	atomic_store(&s.lost, 0);
	if (kb_wait_worker_create_with_status(&w, release, lost, &s, fake_status)) return 1;
	a = eventfd(1, EFD_CLOEXEC);
	if (a < 0 || kb_wait_worker_submit(w, a, 11)) return 1;
	close(a); /* worker owns its own reference */
	if (until(&s.releases, 1) || atomic_load(&s.target) != 11 ||
	    atomic_load(&s.lost) || kb_wait_worker_wait_published(w, 11, 1000)) return 1;
	kb_wait_worker_destroy(w);
	atomic_store(&s.lost, 0);
	if (kb_wait_worker_create_with_status(&w, release_failure, lost, &s, fake_status)) return 1;
	a = eventfd(1, EFD_CLOEXEC);
	if (a < 0 || kb_wait_worker_submit(w, a, 12)) return 1;
	close(a);
	if (until(&s.lost, 1)) return 1;
	kb_wait_worker_destroy(w);
	/* Successful and errored fences both publish in order; count the error. */
	atomic_store(&s.releases, 0);
	atomic_store(&s.lost, 0);
	if (kb_wait_worker_create_with_status(&w, release, lost, &s, fake_status)) return 1;
	a = eventfd(1, EFD_CLOEXEC);
	int b = eventfd(1, EFD_CLOEXEC);
	if (a < 0 || b < 0 || kb_wait_worker_submit(w, a, 13) ||
	    kb_wait_worker_wait_published(w, 13, 1000) || atomic_load(&s.target) != 13 ||
	    kb_wait_worker_submit(w, b, 14) || kb_wait_worker_wait_published(w, 14, 1000) ||
	    atomic_load(&s.target) != 14 || atomic_load(&s.releases) != 2) return 1;
	close(a); close(b);
	a = eventfd(2, EFD_CLOEXEC);
	if (a < 0 || kb_wait_worker_submit(w, a, 15) ||
	    kb_wait_worker_wait_published(w, 15, 1000) || atomic_load(&s.lost) ||
	    atomic_load(&s.releases) != 3 || atomic_load(&s.target) != 15 ||
	    kb_wait_worker_error_count(w) != 1) return 1;
	kb_wait_worker_destroy(w);
	close(a);
	/* Real ioctl on a readable pipe fails: retain poll-readiness semantics. */
	atomic_store(&s.releases, 0);
	atomic_store(&s.lost, 0);
	if (kb_wait_worker_create(&w, release, lost, &s) || pipe(p)) return 1;
	if (write(p[1], "x", 1) != 1 || kb_wait_worker_submit(w, p[0], 16) ||
	    kb_wait_worker_wait_published(w, 16, 1000) || atomic_load(&s.lost) ||
	    atomic_load(&s.releases) != 1 || kb_wait_worker_error_count(w)) return 1;
	kb_wait_worker_destroy(w);
	close(p[0]); close(p[1]);
	/* A pipe write end with no reader reports POLLERR and must lose. */
	atomic_store(&s.releases, 0);
	atomic_store(&s.lost, 0);
	if (kb_wait_worker_create(&w, release, lost, &s) || pipe(p)) return 1;
	close(p[0]);
	if (kb_wait_worker_submit(w, p[1], 17) || until(&s.lost, 1) ||
	    atomic_load(&s.releases) || kb_wait_worker_wait_published(w, 17, 0) != -EIO) return 1;
	kb_wait_worker_destroy(w);
	close(p[1]);
	puts("ordered wait worker: ready and delayed success, ordered error, release failure and cancellation passed");
	return 0;
}
