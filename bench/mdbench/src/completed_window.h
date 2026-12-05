// SPDX-License-Identifier: MIT
#ifndef MDB_COMPLETED_WINDOW_H
#define MDB_COMPLETED_WINDOW_H

#include <math.h>
#include <stdbool.h>
#include <stdint.h>

typedef double (*MbCompletionClock)(void *);
typedef bool (*MbCompletionDrain)(void *);

typedef struct {
   uint64_t expected, submitted;
   double start_ms, duration_ms;
   bool started, ready;
} MbCompletedWindow;

static inline bool
mb_completed_supported(bool requested, bool headless, bool auto_scale, long frames)
{
   return requested && headless && !auto_scale && frames > 0;
}

static inline bool
mb_completed_begin(MbCompletedWindow *w, uint64_t expected, bool warmup_pending,
                   MbCompletionClock clock, MbCompletionDrain drain, void *ctx)
{
   if (w->started || !expected || (warmup_pending && !drain(ctx)))
      return false;
   double start = clock(ctx);
   if (!isfinite(start))
      return false;
   *w = (MbCompletedWindow){.expected = expected, .start_ms = start, .started = true};
   return true;
}

static inline bool
mb_completed_submitted(MbCompletedWindow *w)
{
   if (!w->started || w->ready || w->submitted >= w->expected)
      return false;
   w->submitted++;
   return true;
}

static inline bool
mb_completed_finish(MbCompletedWindow *w, MbCompletionClock clock, MbCompletionDrain drain, void *ctx)
{
   if (!w->started || w->ready || w->submitted != w->expected || !drain(ctx))
      return false;
   double duration = clock(ctx) - w->start_ms;
   if (!isfinite(duration) || duration <= 0.0 ||
       !isfinite((double)w->submitted * 1000.0 / duration))
      return false;
   w->duration_ms = duration;
   w->ready = true;
   return true;
}

#endif
