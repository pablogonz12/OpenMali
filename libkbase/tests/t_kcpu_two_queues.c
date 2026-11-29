/* SPDX-License-Identifier: MIT */
#define _POSIX_C_SOURCE 200809L
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include "../src/internal.h"
#include "kbase_uapi.h"

static int create(struct kb_ctx *c, int *id)
{
	struct kbase_ioctl_kcpu_queue_new q = {0};
	int r = kb_ioctl(c, KBASE_IOCTL_KCPU_QUEUE_CREATE, &q);
	if (!r) *id = q.id;
	return r;
}
static void destroy(struct kb_ctx *c, int id)
{
	struct kbase_ioctl_kcpu_queue_delete q = { .id = (uint8_t)id };
	int r = kb_ioctl(c, KBASE_IOCTL_KCPU_QUEUE_DELETE, &q);
	if (r) fprintf(stderr, "queue delete %d: %d\n", id, r);
}
static int enqueue(struct kb_ctx *c, int id, uint64_t addr, int wait)
{
	struct base_cqs_wait_operation_info w = { .addr = addr, .val = 0,
		.operation = BASEP_CQS_WAIT_OPERATION_GT, .data_type = BASEP_CQS_DATA_TYPE_U64 };
	struct base_cqs_set_operation_info s = { .addr = addr, .val = 1,
		.operation = BASEP_CQS_SET_OPERATION_SET, .data_type = BASEP_CQS_DATA_TYPE_U64 };
	struct base_kcpu_command cmd = {0};
	cmd.type = wait ? BASE_KCPU_COMMAND_TYPE_CQS_WAIT_OPERATION : BASE_KCPU_COMMAND_TYPE_CQS_SET_OPERATION;
	if (wait) {
		cmd.info.cqs_wait_operation.objs = (uint64_t)(uintptr_t)&w;
		cmd.info.cqs_wait_operation.nr_objs = 1;
	} else {
		cmd.info.cqs_set_operation.objs = (uint64_t)(uintptr_t)&s;
		cmd.info.cqs_set_operation.nr_objs = 1;
	}
	struct kbase_ioctl_kcpu_queue_enqueue e = {
		.addr = (uint64_t)(uintptr_t)&cmd, .nr_commands = 1, .id = (uint8_t)id
	};
	return kb_ioctl(c, KBASE_IOCTL_KCPU_QUEUE_ENQUEUE, &e);
}
static int run(struct kb_ctx *c, struct kb_bo *bo, int a, int b, int reverse)
{
	uint64_t *v = bo->cpu;
	uint64_t *done = (uint64_t *)((char *)bo->cpu + KB_CQS_STRIDE);
	__atomic_store_n(v, 0, __ATOMIC_RELEASE);
	__atomic_store_n(done, 0, __ATOMIC_RELEASE);
	int r;
	if (reverse && (r = enqueue(c, b, bo->gpu_va, 0))) return r;
	if ((r = enqueue(c, a, bo->gpu_va, 1)) ||
	    (r = enqueue(c, a, bo->gpu_va + KB_CQS_STRIDE, 0))) return r;
	if (!reverse && (r = enqueue(c, b, bo->gpu_va, 0))) return r;
	struct timespec start, now, nap = {0, 1000000};
	clock_gettime(CLOCK_MONOTONIC, &start);
	do {
		if (__atomic_load_n(done, __ATOMIC_ACQUIRE) == 1) return 0;
		nanosleep(&nap, NULL);
		clock_gettime(CLOCK_MONOTONIC, &now);
	} while (now.tv_sec - start.tv_sec < 5);
	return -1;
}
int main(void)
{
	struct kb_ctx *c = NULL;
	struct kb_bo bo = {0};
	int ids[64], count = 0, failed = 0, r;
	if ((r = kb_open(&c, NULL))) { printf("FAIL open %d\n", r); return 1; }
	if ((r = kb_bo_alloc(c, 4096, KB_BO_CSF_EVENT | KB_BO_GPU_RD | KB_BO_GPU_WR, &bo))) {
		printf("FAIL alloc %d\n", r); kb_close(c); return 1;
	}
	while (count < 64 && !(r = create(c, &ids[count]))) count++;
	printf("max_queues=%d%s create_result=%d\n", count, count == 64 ? "+" : "", count == 64 ? 0 : r);
	if (count < 2) { puts("FAIL two queues"); failed = 1; goto out; }
	r = run(c, &bo, ids[0], ids[1], 0);
	printf("%s wait-before-set result=%d\n", r ? "FAIL" : "PASS", r);
	if (r) { failed = 1; goto out; }
	r = run(c, &bo, ids[0], ids[1], 1);
	printf("%s set-before-wait result=%d\n", r ? "FAIL" : "PASS", r);
	if (r) failed = 1;
out:
	while (count) destroy(c, ids[--count]);
	kb_bo_free(&bo);
	kb_close(c);
	return failed;
}
