/* SPDX-License-Identifier: MIT
 * Diagnostic only: tests an already-signalled fence, not pending-fence error
 * propagation, cancellation, GPU execution, or CPU-cache coherency.
 */
#define _POSIX_C_SOURCE 200809L
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>
#include "kbase.h"

static uint64_t now_ns(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * UINT64_C(1000000000) + (uint64_t)t.tv_nsec;
}

int main(void)
{
	struct kb_ctx *ctx = NULL;
	struct kb_bo cqs = {0};
	int fd = -1, rc = 1, r;
	if ((r = kb_open(&ctx, NULL))) {
		fprintf(stderr, "kb_open: %d %s\n", r, kb_last_error());
		return 1;
	}
	if ((r = kb_bo_alloc(ctx, KB_CQS_STRIDE, KB_BO_CSF_EVENT | KB_BO_GPU_RD | KB_BO_GPU_WR, &cqs))) {
		fprintf(stderr, "CQS allocation: %d %s\n", r, kb_last_error());
		goto done;
	}
	__atomic_store_n((uint64_t *)cqs.cpu, 0, __ATOMIC_RELEASE);
	kb_wmb();
	if ((r = kb_kcpu_fence_signal(ctx, &fd)) || (r = kb_fence_wait(ctx, fd, 100))) {
		fprintf(stderr, "create/signalled-fence wait: %d %s\n", r, kb_last_error());
		goto done;
	}
	r = kb_kcpu_fence_wait(ctx, fd);
	printf("FENCE_WAIT accepted=%s result=%d\n", r ? "no" : "yes", r);
	if (r) goto done;
	r = kb_kcpu_cqs_set64(ctx, cqs.gpu_va, 1, false);
	printf("CQS_SET accepted=%s result=%d\n", r ? "no" : "yes", r);
	if (r) goto done;
	uint64_t deadline = now_ns() + UINT64_C(100000000);
	uint64_t value;
	do {
		value = __atomic_load_n((uint64_t *)cqs.cpu, __ATOMIC_ACQUIRE);
		if (value == 1) break;
		struct timespec sleep = { 0, 1000000 };
		nanosleep(&sleep, NULL);
	} while (now_ns() < deadline);
	uint32_t error = __atomic_load_n((uint32_t *)((char *)cqs.cpu + 8), __ATOMIC_ACQUIRE);
	printf("CQS value=%" PRIu64 " error=%" PRIu32 " within_100ms=%s\n", value, error, value == 1 ? "yes" : "no");
	rc = value == 1 && !error ? 0 : 1;
done:
	if (fd >= 0) close(fd);
	/* If the set timed out, the kernel may still have a queued reference to
	 * this CQS: destroy the KCPU queue before freeing its backing memory. */
	if (cqs.cpu) {
		/* kb_close tears the KCPU queue down; do not free the BO first. */
		if (rc) { kb_close(ctx); return rc; }
		kb_bo_free(&cqs);
	}
	kb_close(ctx);
	return rc;
}
