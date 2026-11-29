/* SPDX-License-Identifier: MIT */
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <poll.h>
#include <stdint.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>
#include "kbase.h"
#include "kbase_wait_worker.h"

static int signal_fd(int fd)
{
	uint64_t one = 1;
	return write(fd, &one, sizeof one) == sizeof one ? 0 : -1;
}

static int wait_value(uint64_t *addr, uint64_t value)
{
	for (int i = 0; i < 1000; i++) {
		if (__atomic_load_n(addr, __ATOMIC_ACQUIRE) == value) return 0;
		struct timespec ts = { 0, 1000000 };
		nanosleep(&ts, NULL);
	}
	return -1;
}

static int run_order(int reverse)
{
	struct kb_ctx *ctx = NULL;
	struct kb_bo bo = {0};
	int a = -1, b = -1, writer = -1, completion = -1, rc = 1;
	if (kb_open(&ctx, NULL) || kb_bo_alloc(ctx, 2 * KB_CQS_STRIDE,
		KB_BO_CSF_EVENT | KB_BO_GPU_RD | KB_BO_GPU_WR, &bo)) goto done;
	a = eventfd(0, EFD_CLOEXEC);
	b = eventfd(0, EFD_CLOEXEC);
	if (a < 0 || b < 0 || (writer = dup(a)) < 0) goto done;
	if (kb_kcpu_fence_wait(ctx, a) ||
	    kb_kcpu_cqs_set64(ctx, bo.gpu_va, 1, false) ||
	    kb_kcpu_fence_wait(ctx, b) ||
	    kb_kcpu_cqs_set64(ctx, bo.gpu_va + KB_CQS_STRIDE, 2, false) ||
	    kb_kcpu_fence_signal(ctx, &completion)) goto done;
	/* The fake must own its reference after the enqueue ioctl returns. */
	close(a); a = -1;
	uint64_t *v1 = bo.cpu, *v2 = (uint64_t *)((char *)bo.cpu + KB_CQS_STRIDE);
	struct pollfd p = { completion, POLLIN, 0 };
	if (poll(&p, 1, 50) != 0 || __atomic_load_n(v1, __ATOMIC_ACQUIRE) ||
	    __atomic_load_n(v2, __ATOMIC_ACQUIRE)) goto done;
	if (reverse) {
		if (signal_fd(b) || poll(&p, 1, 50) != 0 ||
		    __atomic_load_n(v1, __ATOMIC_ACQUIRE) || __atomic_load_n(v2, __ATOMIC_ACQUIRE) ||
		    signal_fd(writer)) goto done;
	} else {
		if (signal_fd(writer) || wait_value(v1, 1) || poll(&p, 1, 50) != 0 ||
		    __atomic_load_n(v2, __ATOMIC_ACQUIRE) || signal_fd(b)) goto done;
	}
	if (poll(&p, 1, 1000) != 1 || !(p.revents & POLLIN) ||
	    __atomic_load_n(v1, __ATOMIC_ACQUIRE) != 1 || __atomic_load_n(v2, __ATOMIC_ACQUIRE) != 2)
		goto done;
	rc = 0;
done:
	if (a >= 0) close(a);
	if (b >= 0) close(b);
	if (writer >= 0) close(writer);
	if (completion >= 0) close(completion);
	/* On error, wake a pending wait before cleanup; never free an in-use CQS. */
	if (rc && ctx) {
		if (bo.cpu) fprintf(stderr, "async fake test failed: queue may still hold CQS\n");
		kb_close(ctx);
		return rc;
	}
	if (bo.cpu) kb_bo_free(&bo);
	if (ctx) kb_close(ctx);
	return rc;
}

static int run_error_model(void)
{
	struct kb_ctx *ctx = NULL;
	struct kb_bo bo = {0};
	int fds[2], completion = -1, rc = 1;
	if (pipe(fds) || kb_open(&ctx, NULL) ||
	    kb_bo_alloc(ctx, KB_CQS_STRIDE, KB_BO_CSF_EVENT | KB_BO_GPU_RD | KB_BO_GPU_WR, &bo))
		return 1;
	/* A closed pipe writer is the fake's POLLHUP error-fence stand-in. */
	close(fds[1]);
	if (kb_kcpu_fence_wait(ctx, fds[0]) || kb_kcpu_cqs_set64(ctx, bo.gpu_va, 1, true) ||
	    kb_kcpu_fence_signal(ctx, &completion)) goto done;
	struct pollfd p = { completion, POLLIN, 0 };
	if (poll(&p, 1, 1000) != 1 || !(p.revents & POLLIN) ||
	    __atomic_load_n((uint64_t *)bo.cpu, __ATOMIC_ACQUIRE) != 1 ||
	    __atomic_load_n((uint32_t *)((char *)bo.cpu + 8), __ATOMIC_ACQUIRE) != 1) goto done;
	rc = 0;
done:
	close(fds[0]);
	if (completion >= 0) close(completion);
	if (rc) { kb_close(ctx); return 1; }
	kb_bo_free(&bo);
	kb_close(ctx);
	return 0;
}

/* A blocked completion queue must not hold up a release on another queue. */
static int run_independent_release(void)
{
	struct kb_ctx *ctx = NULL;
	struct kb_bo bo = {0};
	struct kb_kcpu_release_queue release = {0};
	int fd = -1, completion = -1, rc = 1;
	if (kb_open(&ctx, NULL) ||
	    kb_bo_alloc(ctx, KB_CQS_STRIDE, KB_BO_CSF_EVENT | KB_BO_GPU_RD | KB_BO_GPU_WR, &bo))
		goto done;
	fd = eventfd(0, EFD_CLOEXEC);
	if (fd < 0 || kb_kcpu_fence_wait(ctx, fd) ||
	    kb_kcpu_fence_signal(ctx, &completion) ||
	    kb_kcpu_release_create(ctx, &release) ||
	    kb_kcpu_release_set64(&release, bo.gpu_va, 1, false))
		goto done;
	struct pollfd p = { completion, POLLIN, 0 };
	if (wait_value(bo.cpu, 1) || poll(&p, 1, 0) != 0 ||
	    signal_fd(fd) || poll(&p, 1, 1000) != 1 || !(p.revents & POLLIN))
		goto done;
	rc = 0;
done:
	/* Wake a blocked default queue before deleting it or freeing its BO. */
	if (fd >= 0) signal_fd(fd);
	kb_kcpu_release_destroy(&release);
	if (completion >= 0) close(completion);
	if (fd >= 0) close(fd);
	if (ctx) {
		if (rc) {
			kb_close(ctx);
			return rc;
		}
		if (bo.cpu) kb_bo_free(&bo);
		kb_close(ctx);
	}
	return rc;
}

struct gate_test {
	struct kb_kcpu_release_queue queue;
	uint64_t va;
	atomic_int lost;
};
static int gate_release(void *data, uint64_t target)
{
	struct gate_test *g = data;
	return kb_kcpu_release_set64(&g->queue, g->va, target, false);
}
static void gate_loss(void *data)
{
	struct gate_test *g = data;
	atomic_store(&g->lost, 1);
}
static int gate_fake_status(void *data, int fd, int *status)
{
	(void)data;
	uint64_t value;
	if (read(fd, &value, sizeof(value)) != sizeof(value)) return -1;
	*status = value == 1 ? 1 : -1;
	return 0;
}
/* This fake models asynchronous KCPU SET execution, not GPU CS execution.
 * Publication and the observed gate value are intentionally distinct. */
static int run_gate_worker(void)
{
	struct kb_ctx *ctx = NULL;
	struct kb_bo bo = {0};
	struct kb_wait_worker *w = NULL;
	struct gate_test g = {0};
	int fd = -1, p[2] = {-1, -1}, rc = 1;
	if (kb_open(&ctx, NULL) ||
	    kb_bo_alloc(ctx, KB_CQS_STRIDE, KB_BO_CSF_EVENT | KB_BO_GPU_RD | KB_BO_GPU_WR, &bo) ||
	    kb_kcpu_release_create(ctx, &g.queue)) goto done;
	g.va = bo.gpu_va;
	if (kb_wait_worker_create_with_status(&w, gate_release, gate_loss, &g, gate_fake_status)) goto done;
	fd = eventfd(0, EFD_CLOEXEC);
	if (fd < 0 || pipe(p) || kb_wait_worker_submit(w, fd, 1) ||
	    kb_wait_worker_submit(w, p[0], 2)) goto done;
	close(p[1]); p[1] = -1;
	if (kb_wait_worker_wait_published(w, 1, 10) != -ETIMEDOUT ||
	    __atomic_load_n((uint64_t *)bo.cpu, __ATOMIC_ACQUIRE) != 0 ||
	    signal_fd(fd) || wait_value(bo.cpu, 1)) goto done;
	for (int i = 0; i < 1000 && !atomic_load(&g.lost); i++) {
		struct timespec ts = {0, 1000000};
		nanosleep(&ts, NULL);
	}
	if (!atomic_load(&g.lost) || kb_wait_worker_wait_published(w, 2, 0) != -EIO ||
	    __atomic_load_n((uint64_t *)bo.cpu, __ATOMIC_ACQUIRE) != 1) goto done;
	rc = 0;
done:
	kb_wait_worker_destroy(w);
	kb_kcpu_release_destroy(&g.queue);
	if (fd >= 0) close(fd);
	if (p[0] >= 0) close(p[0]);
	if (p[1] >= 0) close(p[1]);
	if (bo.cpu) kb_bo_free(&bo);
	if (ctx) kb_close(ctx);
	return rc;
}

int main(void)
{
	if (run_order(0) || run_order(1) || run_error_model() || run_independent_release() || run_gate_worker()) return 1;
	struct kb_ctx *ctx = NULL;
	int fd = eventfd(0, EFD_CLOEXEC);
	if (fd < 0 || kb_open(&ctx, NULL) || kb_kcpu_fence_wait(ctx, fd)) return 1;
	/* Destruction must cancel an unsignalled wait, not hang. */
	kb_close(ctx);
	close(fd);
	if (setenv("KB_FAKE_KCPU_REJECT_WAIT", "1", 1)) return 1;
	fd = eventfd(0, EFD_CLOEXEC);
	if (fd < 0 || kb_open(&ctx, NULL) || kb_kcpu_fence_wait(ctx, fd) != -ENOTSUP) return 1;
	kb_close(ctx);
	close(fd);
	puts("async fake: FIFO, two signal orders, fd lifetime, cancellation, reject and UNVERIFIED error model passed");
	return 0;
}
