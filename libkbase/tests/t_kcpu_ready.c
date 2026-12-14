/* SPDX-License-Identifier: MIT */
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/eventfd.h>
#include <unistd.h>
#include "kbase.h"

int main(void)
{
	struct kb_ctx *ctx = NULL;
	struct kb_bo bo = {0};
	int fd = -1, rc = 1;
	if (kb_open(&ctx, NULL) || kb_bo_alloc(ctx, KB_CQS_STRIDE, KB_BO_CSF_EVENT | KB_BO_GPU_RD | KB_BO_GPU_WR, &bo))
		goto done;
	fd = eventfd(0, EFD_CLOEXEC);
	if (fd < 0) goto done;
	/* This fake deliberately rejects pending waits; it must never report one
	 * as complete. A future async model needs its own ordering tests. */
	if (kb_kcpu_fence_wait(ctx, fd) != -EAGAIN || *(uint64_t *)bo.cpu != 0)
		goto done;
	uint64_t one = 1;
	if (write(fd, &one, sizeof one) != sizeof one ||
	    kb_kcpu_fence_wait(ctx, fd) ||
	    kb_kcpu_cqs_set64(ctx, bo.gpu_va, 17, false) ||
	    __atomic_load_n((uint64_t *)bo.cpu, __ATOMIC_ACQUIRE) != 17)
		goto done;
	puts("ready-only fake: pending rejected, ready wait and CQS_SET passed");
	rc = 0;
done:
	if (fd >= 0) close(fd);
	if (bo.cpu) kb_bo_free(&bo);
	if (ctx) kb_close(ctx);
	if (rc) fputs("ready-only fake test failed\n", stderr);
	return rc;
}
