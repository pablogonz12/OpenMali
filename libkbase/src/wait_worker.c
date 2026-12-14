/* SPDX-License-Identifier: MIT */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "kbase_wait_worker.h"
#include <errno.h>
#include <fcntl.h>
#include <linux/sync_file.h>
#include <poll.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdlib.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

enum { MAX_JOBS = 64 };
struct job { int fd; uint64_t target; };
struct kb_wait_worker {
	pthread_mutex_t lock;
	pthread_cond_t cv;
	pthread_t thread;
	int cancel;
	bool stop, failed;
	uint64_t published, started, error_count;
	struct job jobs[MAX_JOBS];
	unsigned head, count;
	kb_wait_release_fn release;
	kb_wait_lost_fn lost;
	kb_wait_status_fn status;
	void *data;
};

static int sync_file_status(void *data, int fd, int *status)
{
	(void)data;
	struct sync_file_info info = {0};
	if (ioctl(fd, SYNC_IOC_FILE_INFO, &info)) return -1;
	*status = info.status;
	return 0;
}

static void *worker_main(void *arg)
{
	struct kb_wait_worker *w = arg;
	for (;;) {
		pthread_mutex_lock(&w->lock);
		while (!w->stop && !w->count)
			pthread_cond_wait(&w->cv, &w->lock);
		if (w->stop) { pthread_mutex_unlock(&w->lock); break; }
		struct job j = w->jobs[w->head];
		w->head = (w->head + 1) % MAX_JOBS;
		w->count--;
		w->started = j.target;
		pthread_cond_broadcast(&w->cv);
		pthread_mutex_unlock(&w->lock);
		struct pollfd pf[2] = {{j.fd, POLLIN, 0}, {w->cancel, POLLIN, 0}};
		int r;
		do { r = poll(pf, 2, -1); } while (r < 0 && errno == EINTR);
		if (pf[1].revents) { close(j.fd); break; }
		bool failed = r <= 0 || (pf[0].revents & (POLLERR | POLLHUP | POLLNVAL)) ||
			      !(pf[0].revents & POLLIN);
		int status;
		if (!failed && !w->status(w->data, j.fd, &status) && status < 0) {
			pthread_mutex_lock(&w->lock);
			w->error_count++;
			pthread_mutex_unlock(&w->lock);
		}
		close(j.fd);
		if (!failed) failed = w->release(w->data, j.target) != 0;
		if (failed) {
			pthread_mutex_lock(&w->lock);
			w->failed = true;
			pthread_cond_broadcast(&w->cv);
			pthread_mutex_unlock(&w->lock);
			w->lost(w->data);
			break;
		}
		pthread_mutex_lock(&w->lock);
		w->published = j.target;
		pthread_cond_broadcast(&w->cv);
		pthread_mutex_unlock(&w->lock);
	}
	return NULL;
}

int kb_wait_worker_create(struct kb_wait_worker **out, kb_wait_release_fn release,
			  kb_wait_lost_fn lost, void *data)
{
	return kb_wait_worker_create_with_status(out, release, lost, data, sync_file_status);
}

int kb_wait_worker_create_with_status(struct kb_wait_worker **out, kb_wait_release_fn release,
				      kb_wait_lost_fn lost, void *data, kb_wait_status_fn status)
{
	if (!out || !release || !lost || !status) return -EINVAL;
	*out = NULL;
	struct kb_wait_worker *w = calloc(1, sizeof(*w));
	if (!w) return -ENOMEM;
	w->cancel = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
	if (w->cancel < 0) { int e = errno; free(w); return -e; }
	int e = pthread_mutex_init(&w->lock, NULL);
	if (e) { close(w->cancel); free(w); return -e; }
	e = pthread_cond_init(&w->cv, NULL);
	if (e) { pthread_mutex_destroy(&w->lock); close(w->cancel); free(w); return -e; }
	w->release = release; w->lost = lost; w->data = data; w->status = status;
	e = pthread_create(&w->thread, NULL, worker_main, w);
	if (e) {
		pthread_cond_destroy(&w->cv); pthread_mutex_destroy(&w->lock);
		close(w->cancel); free(w); return -e;
	}
	*out = w;
	return 0;
}

int kb_wait_worker_submit(struct kb_wait_worker *w, int fd, uint64_t target)
{
	if (!w || fd < 0) return -EINVAL;
	int dupfd = fcntl(fd, F_DUPFD_CLOEXEC, 3);
	if (dupfd < 0) return -errno;
	pthread_mutex_lock(&w->lock);
	int r = w->stop || w->failed ? -EIO : w->count == MAX_JOBS ? -ENOSPC : 0;
	if (!r) {
		w->jobs[(w->head + w->count) % MAX_JOBS] = (struct job){dupfd, target};
		w->count++;
		pthread_cond_broadcast(&w->cv);
	}
	pthread_mutex_unlock(&w->lock);
	if (r) close(dupfd);
	return r;
}

static int wait_sequence(struct kb_wait_worker *w, uint64_t target, int timeout_ms, bool started)
{
	if (!w) return -EINVAL;
	struct timespec until;
	if (timeout_ms >= 0) {
		clock_gettime(CLOCK_REALTIME, &until);
		until.tv_sec += timeout_ms / 1000;
		until.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
		if (until.tv_nsec >= 1000000000L) {
			until.tv_sec++;
			until.tv_nsec -= 1000000000L;
		}
	}
	pthread_mutex_lock(&w->lock);
	int r = 0;
	while ((started ? w->started : w->published) < target && !w->failed && !w->stop) {
		int e = timeout_ms < 0 ? pthread_cond_wait(&w->cv, &w->lock) :
			pthread_cond_timedwait(&w->cv, &w->lock, &until);
		if (e) { r = -e; break; }
	}
	if (w->failed || w->stop) r = -EIO;
	pthread_mutex_unlock(&w->lock);
	return r;
}

int kb_wait_worker_wait_published(struct kb_wait_worker *w, uint64_t target, int timeout_ms)
{
	return wait_sequence(w, target, timeout_ms, false);
}

int kb_wait_worker_wait_started(struct kb_wait_worker *w, uint64_t target, int timeout_ms)
{
	return wait_sequence(w, target, timeout_ms, true);
}

uint64_t kb_wait_worker_error_count(struct kb_wait_worker *w)
{
	if (!w) return 0;
	pthread_mutex_lock(&w->lock);
	uint64_t count = w->error_count;
	pthread_mutex_unlock(&w->lock);
	return count;
}

void kb_wait_worker_destroy(struct kb_wait_worker *w)
{
	if (!w) return;
	pthread_mutex_lock(&w->lock);
	w->stop = true;
	pthread_cond_broadcast(&w->cv);
	pthread_mutex_unlock(&w->lock);
	uint64_t one = 1;
	ssize_t ignored = write(w->cancel, &one, sizeof(one));
	(void)ignored;
	pthread_join(w->thread, NULL);
	for (unsigned i = 0; i < w->count; i++)
		close(w->jobs[(w->head + i) % MAX_JOBS].fd);
	close(w->cancel);
	pthread_cond_destroy(&w->cv);
	pthread_mutex_destroy(&w->lock);
	free(w);
}
