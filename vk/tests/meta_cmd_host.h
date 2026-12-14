/* SPDX-License-Identifier: MIT */
/* Host seams for the production meta Vulkan wrappers. The real plain-C meta,
 * draw and frame types are used; only the Mesa command-buffer shell is replaced.
 * This is not a Vulkan API or full driver integration test. */
#ifndef META_CMD_HOST_H
#define META_CMD_HOST_H

#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "mali_meta.h"

typedef enum {
   VK_SUCCESS = 0,
   VK_ERROR_OUT_OF_HOST_MEMORY = -1,
   VK_ERROR_OUT_OF_DEVICE_MEMORY = -2,
   VK_ERROR_FEATURE_NOT_PRESENT = -8,
} VkResult;
struct vk_command_buffer { VkResult error; };
struct mali_cmd_buffer {
   struct vk_command_buffer vk;
   bool in_render;
   struct mali_meta_mem meta_mem;
   unsigned pushed;
};

void vk_command_buffer_set_error(struct vk_command_buffer *, VkResult);
__attribute__((weak)) void mali_cmd_push_frame(struct mali_cmd_buffer *, const struct mali_frame *);
void mali_cmd_push_frame_deferred(struct mali_cmd_buffer *, const struct mali_frame *);
int mali_meta_vk_preload(struct mali_cmd_buffer *, enum mali_preload_kind,
                         const struct mali_preload_src *, struct mali_draw *);
void mali_meta_vk_emit(struct mali_cmd_buffer *, struct mali_meta_list *, int);
/* The old stable-entry baseline accepts const void *, the candidate accepts the
 * typed pointer. Keep that declaration in its extracted production source. */
void host_forget(struct mali_cmd_buffer *);

void *host_registry_realloc(void *, size_t);
void *host_registry_calloc(size_t, size_t);
int host_registry_lock(pthread_mutex_t *);

#endif
