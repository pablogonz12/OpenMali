/* SPDX-License-Identifier: MIT */
#ifndef KBASE_WAIT_WORKER_H
#define KBASE_WAIT_WORKER_H
#include <stdint.h>

struct kb_wait_worker;
/* Called in FIFO order, only after a successful fence signal. Return nonzero
 * to stop the worker and report loss. Callbacks must not destroy the worker. */
typedef int (*kb_wait_release_fn)(void *data, uint64_t target);
typedef void (*kb_wait_lost_fn)(void *data);
int kb_wait_worker_create(struct kb_wait_worker **out, kb_wait_release_fn release,
			  kb_wait_lost_fn lost, void *data);
/* Takes its own CLOEXEC duplicate. -ENOSPC means no job was admitted. */
int kb_wait_worker_submit(struct kb_wait_worker *worker, int fd, uint64_t target);
/* Wait for all release callbacks through target to return successfully.
 * This is publication, not proof that an asynchronously enqueued CQS SET
 * has executed: callers must separately observe the actual gate value.
 * timeout_ms < 0 waits indefinitely. The caller must keep worker alive. */
int kb_wait_worker_wait_published(struct kb_wait_worker *worker, uint64_t target, int timeout_ms);
/* Cancels pending waits, joins the thread and closes all owned descriptors. */
void kb_wait_worker_destroy(struct kb_wait_worker *worker);
#endif
