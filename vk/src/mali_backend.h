/* SPDX-License-Identifier: MIT */
/* Kernel-side backend seam of the Vulkan front end.
 *
 * M1: probe only (enough for vkEnumeratePhysicalDevices).
 * M2 grows this into a thin wrapper over libkbase (kb_open, kb_bo_*, kb_queue_*, kb_kcpu_*);
 * the "fake" backend then becomes libkbase + its backend_fake.c (see R3-PLAN.md, M2).
 */
#ifndef MALI_BACKEND_H
#define MALI_BACKEND_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct mali_gpu_info {
   uint32_t gpu_id;          /* raw GPU_ID: arch major 31:28, arch minor 27:24, product major 19:16 */
   uint8_t arch_major;       /* 11 = Valhall CSF (G615), 13 = fifth gen (G725/G925) */
   uint8_t arch_minor;
   uint16_t core_count;
   uint16_t uapi_major;      /* kbase CSF uAPI */
   uint16_t uapi_minor;
   uint64_t heap_bytes;      /* heap 0 size: the commit budget (mali_physical_device.c), set to the cap at init */
   uint64_t ts_hz;           /* GPU timestamp counter frequency (0 = unknown) */
   bool fake;                /* no hardware behind it */
   uint32_t core_id_range;   /* util_last_bit(shader_present): compute TLS sizing */
   uint32_t tls_threads;     /* threads per core that need TLS (max_threads) */
   uint64_t node_rdev;       /* st_rdev of the kernel node the backend opens (0: none, e.g. fake); VK_EXT_physical_device_drm */
   char name[64];            /* marketing name, e.g. "Mali-G615 MC2" */
};

struct mali_kdev;

struct mali_wait_prof {
   uint64_t fence_calls, kb_calls, kb_ns, sync_ns, wait_lock_ns;
};
extern _Thread_local struct mali_wait_prof mali_wait_prof;

/* ---- M4: memory, submit, fences ---- */
#define MALI_BO_CACHED (1u << 0) /* CPU-cached mapping: needs bo_cache() before GPU reads / after GPU writes */
#define MALI_BO_EXPORT (1u << 1) /* dma-heap backed, can be exported as a dma-buf fd */

#define MALI_BO_EVENT  (1u << 2) /* CSF event memory (CQS words the CS updates; kernel-visible, uncached) */
#define MALI_BO_HOSTLAZY (1u << 8) /* device memory the CPU has not mapped yet: no CPU<->device MEM_SYNC until bo_host_touch */
#define MALI_BO_NOCOH  (1u << 10) /* no COHERENT_LOCAL and no per-submit MEM_SYNC: driver-internal CPU(write-combined)->GPU BOs */
#define MALI_BO_COH    (1u << 11) /* keep COHERENT_LOCAL and the per-submit MEM_SYNC on arch 11 even for a driver-internal BO: the GPU writes it from several cores with atomics (query counters, events) */
#define MALI_BO_HOT    (1u << 9) /* rewritten by the CPU every frame (arena): MEM_SYNC at every CS submit */
#define MALI_BO_EXEC   (1u << 3) /* GPU-executable (shader binaries) */

/* M9: tiler heap (kb_tiler_heap) as the CS needs it. */
struct mali_heap {
   uint64_t ctx_va, first_chunk_va;
   uint32_t chunk_size;
   void *priv;
};

struct mali_bo {
   uint64_t gpu_va;
   void *cpu;      /* always CPU mapped */
   size_t size;    /* as committed: the backend rounds the requested size up to a page */
   uint32_t flags; /* MALI_BO_* */
   int dmabuf_fd;  /* -1 unless dma-buf backed (owned by the BO) */
   bool pooled;    /* set by bo_free: the backend kept the BO (its pool), so its pages are still committed */
   void *priv;
};

/* Fake backend only (tests): live buffer BOs of one device. */
unsigned mali_fake_live_bos(struct mali_kdev *k);

struct mali_backend_ops {
   const char *name;
   /* 0 and *out filled when one GPU is usable, negative errno otherwise. */
   int (*probe)(struct mali_gpu_info *out);
   /* One kernel context (fd) plus one command queue per VkDevice. *out may stay NULL for the fake. */
   int (*device_create)(const struct mali_gpu_info *gpu, struct mali_kdev **out);
   void (*device_destroy)(struct mali_kdev *kdev);

   /* BOs. alloc: size is rounded up to the page size; memory is zeroed. import: dup()s the fd. */
   int (*bo_alloc)(struct mali_kdev *kdev, size_t size, uint32_t flags, struct mali_bo *out);
   int (*bo_import)(struct mali_kdev *kdev, int dmabuf_fd, size_t size, uint32_t flags,
                    struct mali_bo *out);
   void (*bo_free)(struct mali_kdev *kdev, struct mali_bo *bo);
   /* BOs the backend keeps alive after bo_free (kbase pools freed HOSTLAZY BOs) stay committed in kbase, so their
    * bytes stay charged to the device VRAM budget: bo_pool_watch installs release(ctx, size), called when the pool
    * really frees such a BO. bo_pool_purge really frees at least `want` bytes of them now and returns how much it
    * freed, so a refused reservation can get the budget back instead of failing on memory the pool could drop.
    * Both NULL when the backend never retains BOs (the fake). */
   void (*bo_pool_watch)(struct mali_kdev *kdev, void (*release)(void *, size_t), void *ctx);
   size_t (*bo_pool_purge)(struct mali_kdev *kdev, size_t want);
   /* Cache maintenance for MALI_BO_CACHED: invalidate = false makes CPU writes visible to the GPU,
    * true makes GPU writes visible to the CPU. */
   void (*bo_cache)(struct mali_kdev *kdev, const struct mali_bo *bo, size_t off, size_t len,
                    bool invalidate);
   /* dup of the dma-buf fd, or -errno. */
   int (*bo_export)(struct mali_kdev *kdev, const struct mali_bo *bo);
   /* Desktop software rasteriser: CPU mapping of a live BO range [va, va+size), NULL when it is not mapped. */
   void *(*va_cpu)(struct mali_kdev *kdev, uint64_t va, size_t size);

   /* One submission whose command stream is only FLUSH_CACHE2(+wait) and a signal of a fresh fence.
    * *fence_fd gets a sync_file that signals when it retires. Serialised by the backend. */
   int (*submit_signal)(struct mali_kdev *kdev, int *fence_fd);
   /* Optional (NULL = unsupported). Make everything submitted to the queue AFTER this call run only once the foreign
    * sync_file has signalled, without blocking the caller: the kernel waits for the fence (KCPU FENCE_WAIT) and then
    * releases a gate the command stream waits on. The caller keeps ownership of fence_fd and may close it on return.
    * 0 = gated; <0 = nothing was gated, the caller MUST fall back to a CPU wait (never skip the wait). */
   int (*submit_ext_gate)(struct mali_kdev *kdev, int fence_fd);
   /* Wait for a sync_file: 0 signalled, -ETIMEDOUT, -EIO = GPU fault (device lost). timeout_ms < 0 =
    * forever. Safe to call from several threads. */
   int (*fence_wait)(struct mali_kdev *kdev, int fence_fd, int timeout_ms);
   bool (*device_lost)(struct mali_kdev *kdev);
   /* VK_KHR_calibrated_timestamps: current GPU timestamp counter in ticks (period = gpu.ts_hz). 0 or -errno. */
   int (*gpu_timestamp)(struct mali_kdev *kdev, uint64_t *ticks);

   /* M9: append a finished frame command stream to the queue. Longer than the 4 KiB ring: it is split into 256-instruction
    * pieces (64-byte multiples), each waiting for ring space (the CS is a linear stream; registers persist across pieces).
    * arch 13: MEM_SYNC of the BOs allocated through bo_alloc first when COHERENT_LOCAL BOs are enabled. 0 or -errno. */
   void (*host_sync)(struct mali_kdev *kdev);   /* CPU -> device MEM_SYNC of every BO (call once per queue submit) */
   /* M15: the GPU will write this BO (copy destination, render target, clear, storage descriptor). Marks are
    * monotonic per BO, so a mark made for a frame that is still in flight is never lost. NULL = the front end
    * cannot enumerate the writes: the next device->CPU sync must sweep every BO (conservative fallback). */
   void (*bo_wrote)(struct mali_kdev *kdev, struct mali_bo *bo);
   /* The CPU is about to reach this BO through a fresh mapping (vkMapMemory): it may write from now on, so the
    * next CPU->device MEM_SYNC must cover it and a later submit may skip it. */
   int (*bo_host_touch)(struct mali_kdev *kdev, struct mali_bo *bo);
   /* A bound buffer can be read by CPU index/indirect expansion. Only imports need this conservative pin. */
   int (*bo_import_buffer_reader)(struct mali_kdev *kdev, struct mali_bo *bo);
   /* Snapshot only: whether an imported BO needs the blocking-fence
    * device->CPU sweep. A false result is NOT permission to skip the sweep:
    * another thread can map/bind an import immediately after this returns. */
   bool (*has_observable_imports)(struct mali_kdev *kdev);
   /* The mapping is gone (vkUnmapMemory): the bytes written so far still need the next sync, so the BO stays dirty;
    * only "the CPU can write at any moment" ends here. */
   void (*bo_host_unmap)(struct mali_kdev *kdev, struct mali_bo *bo);
   /* The CPU wrote a range the front end flushed explicitly (vkFlushMappedMemoryRanges): dirty without a new map. */
   void (*bo_host_dirty)(struct mali_kdev *kdev, struct mali_bo *bo);
   int (*submit_cs)(struct mali_kdev *kdev, const uint64_t *cs, unsigned ninstr);
   /* Wait until *counter_cpu >= target (a CQS word the CS increments). 0, -ETIMEDOUT, -EIO (GPU fault). */
   int (*wait_counter)(struct mali_kdev *kdev, const volatile uint64_t *counter_cpu, uint64_t target, int timeout_ms);
   int (*heap_create)(struct mali_kdev *kdev, uint32_t chunk_size, uint32_t initial, uint32_t max, struct mali_heap *out);
   void (*heap_destroy)(struct mali_kdev *kdev, struct mali_heap *heap);
};

struct mali_kdev;
extern const struct mali_backend_ops mali_backend_kbase;

extern const struct mali_backend_ops mali_backend_fake;

/* MALI_BACKEND=fake selects the fake backend, anything else the kbase backend (libkbase). */
const struct mali_backend_ops *mali_backend_select(void);

/* MALI_QUEUE_STATS (mali_queue.c reads them): number and total ns of the kbase backend's waits for command-stream ring space.
 * Defined in mali_backend_kbase.c; atomic adds. */
extern uint64_t mali_qstat_ring_n, mali_qstat_ring_ns;

#endif
