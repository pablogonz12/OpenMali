// SPDX-License-Identifier: MIT
#include <assert.h>
#include <stdio.h>
#include "../src/completed_window.h"

typedef struct {
   double now_ms, next_drain_ms;
   unsigned calls, pending_warmup, pending_frames, warmup_done, frames_done;
   bool fail_drain;
} Mock;

static double fake_now(void *ctx) { return ((Mock *)ctx)->now_ms; }

static bool fake_drain(void *ctx)
{
   Mock *m = ctx;
   m->calls++;
   m->now_ms += m->next_drain_ms;
   if (m->fail_drain)
      return false;
   m->warmup_done += m->pending_warmup;
   m->pending_warmup = 0;
   m->frames_done += m->pending_frames;
   m->pending_frames = 0;
   return true;
}

static void test_count_only_completed_measured_work(void)
{
   MbCompletedWindow w = {0};
   Mock m = {.now_ms = 100, .next_drain_ms = 40, .pending_warmup = 3};
   assert(mb_completed_begin(&w, 1, true, fake_now, fake_drain, &m));
   assert(m.calls == 1 && m.warmup_done == 3 && w.start_ms == 140);
   assert(w.submitted == 0 && !w.ready);

   m.now_ms += 1;                   /* 1ms submit, still not completed. */
   m.pending_frames++;
   assert(mb_completed_submitted(&w));
   assert(m.frames_done == 0 && !w.ready);

   m.next_drain_ms = 8;             /* No completed rate until this succeeds. */
   assert(mb_completed_finish(&w, fake_now, fake_drain, &m));
   assert(m.calls == 2 && m.frames_done == 1 && w.ready && w.submitted == 1);
   assert(w.duration_ms == 9);      /* Excludes 40ms warmup; includes the 8ms drain. */
   assert((double)w.submitted * 1000 / w.duration_ms > 111.0);
   assert((double)w.submitted * 1000 / w.duration_ms < 112.0);
   m.now_ms += 25;                  /* Final readback is outside this frozen window. */
   assert(w.duration_ms == 9);
}

static void test_failed_warmup_and_final_drains_produce_no_sample(void)
{
   MbCompletedWindow warm = {0}, final = {0};
   Mock m = {.fail_drain = true, .pending_warmup = 1};
   assert(!mb_completed_begin(&warm, 1, true, fake_now, fake_drain, &m));
   assert(!warm.started && !warm.ready && m.calls == 1);

   m = (Mock){0};
   assert(mb_completed_begin(&final, 1, false, fake_now, fake_drain, &m));
   assert(m.calls == 0);
   m.now_ms = 1;
   m.pending_frames = 1;
   assert(mb_completed_submitted(&final));
   m.fail_drain = true;
   assert(!mb_completed_finish(&final, fake_now, fake_drain, &m));
   assert(!final.ready && m.calls == 1 && m.frames_done == 0);
}

static void test_inconsistent_counts_or_clock_do_not_publish(void)
{
   MbCompletedWindow empty = {0}, clock = {0};
   Mock m = {0};
   assert(!mb_completed_submitted(&empty));
   assert(mb_completed_begin(&empty, 1, false, fake_now, fake_drain, &m));
   assert(!mb_completed_finish(&empty, fake_now, fake_drain, &m));
   assert(!empty.ready);

   assert(mb_completed_begin(&clock, 1, false, fake_now, fake_drain, &m));
   assert(mb_completed_submitted(&clock));
   assert(!mb_completed_submitted(&clock));
   assert(!mb_completed_finish(&clock, fake_now, fake_drain, &m)); /* No clock advance. */
   assert(!clock.ready);
}

int main(void)
{
   assert(mb_completed_supported(true, true, false, 1));
   assert(!mb_completed_supported(false, true, false, 1));
   assert(!mb_completed_supported(true, false, false, 1));
   assert(!mb_completed_supported(true, true, true, 1));
   assert(!mb_completed_supported(true, true, false, 0));
   test_count_only_completed_measured_work();
   test_failed_warmup_and_final_drains_produce_no_sample();
   test_inconsistent_counts_or_clock_do_not_publish();
   puts("mdbench completed-window clock and drain controls: OK");
   return 0;
}
