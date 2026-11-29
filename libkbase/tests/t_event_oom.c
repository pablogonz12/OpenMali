/* SPDX-License-Identifier: MIT */
#include <stdio.h>
#include <unistd.h>
#include "internal.h"
#include "kbase_uapi.h"

int main(void)
{
	int fds[2];
	if (pipe(fds)) return 1;
	struct kb_ctx ctx = { .fd = fds[0] };
	struct base_csf_notification n = { .type = BASE_CSF_NOTIFICATION_GPU_QUEUE_GROUP_ERROR };
	n.payload.csg_error.handle = 7;
	n.payload.csg_error.error.error_type = BASE_GPU_QUEUE_GROUP_ERROR_TILER_HEAP_OOM;
	struct kb_event ev;
	int ok = write(fds[1], &n, sizeof n) == sizeof n &&
		 kb_event_read(&ctx, &ev, 0) == 1 && ev.group == 7 &&
		 ev.error_type == BASE_GPU_QUEUE_GROUP_ERROR_TILER_HEAP_OOM;
	close(fds[0]);
	close(fds[1]);
	if (!ok) return 1;
	puts("tiler heap OOM notification retains group and error type");
	return 0;
}
