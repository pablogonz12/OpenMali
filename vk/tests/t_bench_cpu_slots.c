// SPDX-License-Identifier: MIT
/* Callback-only regression: never opens a Vulkan loader or touches hardware. */
#include <assert.h>
#include <setjmp.h>
#include <stdlib.h>

static _Noreturn void capture_exit(int status);

#define _Exit capture_exit
#define main unused_bench_cpu_program
#include "t_bench_cpu.c"
#undef main
#undef _Exit

static jmp_buf jump_into_test;
static int expecting_exit;
static int received_exit;
static struct bench_slot test_slots[2];
static VkFence timeout_fence;
static bool completed_drain;
static unsigned waits, resets, submits;
static VkResult wait_result, reset_result, submit_result;
static const VkSubmitInfo info = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO};

static _Noreturn void
capture_exit(int status)
{
   if (!expecting_exit)
      abort();
   received_exit = status;
   longjmp(jump_into_test, 1);
}

static VKAPI_ATTR VkResult VKAPI_CALL
stub_wait(VkDevice device, uint32_t count, const VkFence *fences, VkBool32 all, uint64_t timeout)
{
   (void)device;
   assert(count == 1 && all == VK_TRUE && (*fences == test_slots[0].fence || *fences == test_slots[1].fence));
   assert(timeout == BENCH_WAIT_NS && timeout != UINT64_MAX);
   waits++;
   return *fences == timeout_fence ? VK_TIMEOUT : wait_result;
}

static VKAPI_ATTR VkResult VKAPI_CALL
stub_reset(VkDevice device, uint32_t count, const VkFence *fences)
{
   (void)device;
   assert(count == 1 && *fences == test_slots[0].fence);
   resets++;
   return reset_result;
}

static VKAPI_ATTR VkResult VKAPI_CALL
stub_submit(VkQueue q, uint32_t count, const VkSubmitInfo *incoming, VkFence fence)
{
   (void)q;
   assert(count == 1 && incoming == &info &&
          (fence == test_slots[0].fence || fence == test_slots[1].fence));
   submits++;
   return submit_result;
}

static void
reset_case(void)
{
   test_slots[0] = (struct bench_slot){.fence = (VkFence)(uintptr_t)1};
   test_slots[1] = (struct bench_slot){.fence = (VkFence)(uintptr_t)2};
   timeout_fence = VK_NULL_HANDLE;
   completed_drain = false;
   waits = resets = submits = 0;
   wait_result = reset_result = submit_result = VK_SUCCESS;
}

static void
try_submit(void)
{
   submit_slot(&test_slots[0], &info);
}

static void
try_reuse(void)
{
   retire_slot(&test_slots[0], true);
}

static void
try_final_drain(void)
{
   drain_slots(test_slots, 2, false);
   completed_drain = true;
}

static void
must_exit(void (*call)(void))
{
   expecting_exit = 1;
   received_exit = 0;
   if (!setjmp(jump_into_test)) {
      call();
      abort();
   }
   expecting_exit = 0;
   assert(received_exit == EXIT_FAILURE);
}

int main(void)
{
   WaitForFences = stub_wait;
   ResetFences = stub_reset;
   QueueSubmit = stub_submit;

   reset_case();  /* A zero-warmup slot never has a fence to drain. */
   retire_slot(&test_slots[0], true);
   retire_slot(&test_slots[0], false);
   assert(!test_slots[0].submitted && waits == 0 && resets == 0);

   try_submit();
   assert(test_slots[0].submitted && submits == 1);
   try_reuse();
   assert(!test_slots[0].submitted && waits == 1 && resets == 1);
   try_submit();
   retire_slot(&test_slots[0], false);
   assert(!test_slots[0].submitted && submits == 2 && waits == 2 && resets == 1);
   retire_slot(&test_slots[0], false);
   assert(waits == 2);  /* Final drain may not wait the same fence again. */

   reset_case();
   submit_result = VK_ERROR_UNKNOWN;
   must_exit(try_submit);
   assert(!test_slots[0].submitted && submits == 1);
   retire_slot(&test_slots[0], false);
   assert(waits == 0 && resets == 0);

   reset_case();
   try_submit();
   wait_result = VK_TIMEOUT;
   must_exit(try_reuse);
   assert(test_slots[0].submitted && waits == 1 && resets == 0);

   reset_case();
   try_submit();
   reset_result = VK_ERROR_UNKNOWN;
   must_exit(try_reuse);
   assert(test_slots[0].submitted && waits == 1 && resets == 1);
   reset_case();
   try_submit();
   submit_slot(&test_slots[1], &info);
   timeout_fence = test_slots[1].fence;
   must_exit(try_final_drain);
   assert(waits == 2 && resets == 0 && !completed_drain);
   assert(!test_slots[0].submitted && test_slots[1].submitted);
   puts("CPU benchmark fence ownership and failure-accounting stubs: OK");
   return 0;
}
