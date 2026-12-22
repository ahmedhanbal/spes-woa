/*
 * SpesGpu: Turnip on the Windows KMD SpesGpuW (docs/spes/P11_graphics_apis.md, stage C).
 *
 * The KMD speaks the Linux msm driver's ioctls over WDDM escapes, so buffers and submits follow tu_knl_drm_msm.cc. What it does not
 * have are syncobjs: there is one ring, executed in order, with one fence counter that only grows. A sync object is therefore a
 * state plus a fence number (the idea of tu_knl_kgsl.cc, without its fds), and a GPU wait on earlier work needs nothing at all.
 *
 * GPU addresses are physical addresses chosen by the KMD (identity mapping): no has_set_iova, no replayable addresses. The KMD maps
 * every buffer write-combined, whatever the caching flags, so all memory is coherent.
 */
#include "tu_knl.h"

#include <errno.h>
#include <stdint.h>
#include <sys/mman.h>
#include <xf86drm.h>

#include "drm-uapi/msm_drm.h"
#include "fd_wddm_kmt.h"
#include "spesgpu_escape.h"

#include "util/os_time.h"
#include "util/u_debug.h"
#include "vk_util.h"

#include "tu_cmd_buffer.h"
#include "tu_cs.h"
#include "tu_device.h"
#include "tu_dynamic_rendering.h"
#include "tu_rmv.h"
#include "tu_util.h"

/* GEM_SUBMIT: the KMD takes at most 512 command buffers at once */
#define WDDM_MAX_CMDS 512

struct tu_u_trace_syncobj {
   uint32_t msm_queue_id;
   uint32_t fence;
};

static int
wddm_get_param(int fd, uint32_t param, uint64_t *value)
{
   struct drm_msm_param req = {
      .pipe = MSM_PIPE_3D0,
      .param = param,
   };
   int ret = drmCommandWriteRead(fd, DRM_MSM_GET_PARAM, &req, sizeof(req));
   if (ret)
      return ret;
   *value = req.value;
   return 0;
}

/* ---- device ---- */

static VkResult
wddm_device_init(struct tu_device *dev)
{
   /* a D3DKMT device of its own: the KMD frees the buffers of this VkDevice with it */
   struct fd_wddm_kmt *kmt;
   int fd = fd_wddm_kmt_open(&kmt);
   if (fd < 0)
      return vk_startup_errorf(dev->physical_device->instance, VK_ERROR_INITIALIZATION_FAILED, "no D3DKMT device");

   int ret = wddm_get_param(fd, MSM_PARAM_FAULTS, &dev->fault_count);
   if (ret != 0) {
      fd_wddm_kmt_close(kmt);
      return vk_startup_errorf(dev->physical_device->instance, VK_ERROR_INITIALIZATION_FAILED,
                               "Failed to get initial fault count: %d", ret);
   }
   dev->fd = fd;
   dev->wddm_kmt = kmt;
   return VK_SUCCESS;
}

static void
wddm_device_finish(struct tu_device *dev)
{
   fd_wddm_kmt_close(dev->wddm_kmt);
   dev->wddm_kmt = NULL;
}

static int
wddm_device_get_gpu_timestamp(struct tu_device *dev, uint64_t *ts)
{
   return wddm_get_param(dev->fd, MSM_PARAM_TIMESTAMP, ts);
}

static int
wddm_device_get_suspend_count(struct tu_device *dev, uint64_t *suspend_count)
{
   return wddm_get_param(dev->fd, MSM_PARAM_SUSPENDS, suspend_count);
}

static VkResult
wddm_device_check_status(struct tu_device *device)
{
   uint64_t last_fault_count = device->fault_count;
   int ret = wddm_get_param(device->fd, MSM_PARAM_FAULTS, &device->fault_count);
   if (ret != 0)
      return vk_device_set_lost(&device->vk, "error getting GPU fault count: %d", ret);
   if (last_fault_count != device->fault_count)
      return vk_device_set_lost(&device->vk, "GPU faulted or hung");
   return VK_SUCCESS;
}

static int
wddm_submitqueue_new(struct tu_device *dev, int priority, uint32_t *queue_id)
{
   struct drm_msm_submitqueue req = {
      .flags = 0,
      .prio = (uint32_t) priority,
   };
   int ret = drmCommandWriteRead(dev->fd, DRM_MSM_SUBMITQUEUE_NEW, &req, sizeof(req));
   if (ret)
      return ret;
   *queue_id = req.id;
   return 0;
}

static void
wddm_submitqueue_close(struct tu_device *dev, uint32_t queue_id)
{
   drmCommandWrite(dev->fd, DRM_MSM_SUBMITQUEUE_CLOSE, &queue_id, sizeof(uint32_t));
}

/* ---- buffers ---- */

static void
wddm_gem_close(int fd, uint32_t gem_handle)
{
   struct drm_gem_close req = {
      .handle = gem_handle,
   };
   drmIoctl(fd, DRM_IOCTL_GEM_CLOSE, &req);
}

static uint64_t
wddm_gem_info(struct tu_device *dev, uint32_t gem_handle, uint32_t info)
{
   struct drm_msm_gem_info req = {
      .handle = gem_handle,
      .info = info,
   };
   if (drmCommandWriteRead(dev->fd, DRM_MSM_GEM_INFO, &req, sizeof(req)) != 0)
      return 0;
   return req.value;
}

static VkResult
wddm_bo_init(struct tu_device *dev,
             struct vk_object_base *base,
             struct tu_bo **out_bo,
             uint64_t size,
             uint64_t client_iova,
             VkMemoryPropertyFlags mem_property,
             enum tu_bo_alloc_flags flags,
             const char *name)
{
   struct drm_msm_gem_new req = {
      .size = size,
      .flags = MSM_BO_WC,
   };

   if (client_iova)
      return vk_error(dev, VK_ERROR_INVALID_OPAQUE_CAPTURE_ADDRESS);
   if (flags & TU_BO_ALLOC_GPU_READ_ONLY)
      req.flags |= MSM_BO_GPU_READONLY;

   if (drmCommandWriteRead(dev->fd, DRM_MSM_GEM_NEW, &req, sizeof(req))) {
      SpesWddmLogf("vk: GEM_NEW of %llu KB failed (%s)\n", (unsigned long long) size / 1024, name ? name : "-");
      return vk_error(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY);
   }

   uint64_t iova = wddm_gem_info(dev, req.handle, MSM_INFO_GET_IOVA);
   if (!iova) {
      wddm_gem_close(dev->fd, req.handle);
      return vk_error(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY);
   }

   name = tu_debug_bos_add(dev, size, name);

   mtx_lock(&dev->bo_mutex);
   uint32_t idx = dev->bo_count++;
   if (idx >= dev->bo_list_size) {
      uint32_t new_len = idx + 64;
      struct drm_msm_gem_submit_bo *new_ptr = (struct drm_msm_gem_submit_bo *)
         vk_realloc(&dev->vk.alloc, dev->bo_list, new_len * sizeof(*dev->bo_list), 8, VK_SYSTEM_ALLOCATION_SCOPE_DEVICE);
      if (!new_ptr) {
         dev->bo_count--;
         mtx_unlock(&dev->bo_mutex);
         wddm_gem_close(dev->fd, req.handle);
         return vk_error(dev, VK_ERROR_OUT_OF_HOST_MEMORY);
      }
      dev->bo_list = new_ptr;
      dev->bo_list_size = new_len;
   }

   dev->bo_list[idx] = (struct drm_msm_gem_submit_bo) {
      .flags = MSM_SUBMIT_BO_READ | MSM_SUBMIT_BO_WRITE | COND(flags & TU_BO_ALLOC_ALLOW_DUMP, MSM_SUBMIT_BO_DUMP),
      .handle = req.handle,
      .presumed = iova,
   };

   struct tu_bo *bo = tu_device_lookup_bo(dev, req.handle);
   assert(bo && bo->gem_handle == 0);
   *bo = (struct tu_bo) {
      .gem_handle = req.handle,
      .size = size,
      .iova = iova,
      .name = name,
      .refcnt = 1,
      .bo_list_idx = idx,
      .base = base,
   };
   mtx_unlock(&dev->bo_mutex);

   TU_RMV(bo_allocate, dev, bo);
   if (flags & TU_BO_ALLOC_INTERNAL_RESOURCE) {
      TU_RMV(internal_resource_create, dev, bo);
      TU_RMV(resource_name, dev, bo, name);
   }

   *out_bo = bo;
   return VK_SUCCESS;
}

static VkResult
wddm_bo_init_dmabuf(struct tu_device *dev, struct tu_bo **out_bo, uint64_t size, int prime_fd)
{
   return vk_error(dev, VK_ERROR_INVALID_EXTERNAL_HANDLE);
}

static int
wddm_bo_export_dmabuf(struct tu_device *dev, struct tu_bo *bo)
{
   return -1;
}

static VkResult
wddm_bo_map(struct tu_device *dev, struct tu_bo *bo, void *placed_addr)
{
   if (placed_addr)
      return vk_error(dev, VK_ERROR_MEMORY_MAP_FAILED);

   uint64_t offset = wddm_gem_info(dev, bo->gem_handle, MSM_INFO_GET_OFFSET);
   if (!offset)
      return vk_error(dev, VK_ERROR_OUT_OF_DEVICE_MEMORY);

   void *map = mmap(NULL, bo->size, PROT_READ | PROT_WRITE, MAP_SHARED, dev->fd, offset);
   if (map == MAP_FAILED)
      return vk_error(dev, VK_ERROR_MEMORY_MAP_FAILED);

   bo->map = map;
   TU_RMV(bo_map, dev, bo);
   return VK_SUCCESS;
}

static void
wddm_bo_allow_dump(struct tu_device *dev, struct tu_bo *bo)
{
   mtx_lock(&dev->bo_mutex);
   dev->bo_list[bo->bo_list_idx].flags |= MSM_SUBMIT_BO_DUMP;
   mtx_unlock(&dev->bo_mutex);
}

static void
wddm_bo_finish(struct tu_device *dev, struct tu_bo *bo)
{
   assert(bo->gem_handle);

   if (!p_atomic_dec_zero(&bo->refcnt))
      return;

   if (bo->map) {
      TU_RMV(bo_unmap, dev, bo);
      munmap(bo->map, bo->size);
   }

   TU_RMV(bo_destroy, dev, bo);
   tu_debug_bos_del(dev, bo);

   mtx_lock(&dev->bo_mutex);
   dev->bo_count--;
   dev->bo_list[bo->bo_list_idx] = dev->bo_list[dev->bo_count];
   struct tu_bo *moved = tu_device_lookup_bo(dev, dev->bo_list[bo->bo_list_idx].handle);
   moved->bo_list_idx = bo->bo_list_idx;

   /* bo structs live in a sparse array indexed by handle. Reset it before the handle can be handed out again. */
   uint32_t gem_handle = bo->gem_handle;
   memset(bo, 0, sizeof(*bo));
   mtx_unlock(&dev->bo_mutex);

   /* the KMD waits for the last submit that used the buffer */
   wddm_gem_close(dev->fd, gem_handle);
}

/* ---- synchronization ---- */

enum wddm_sync_state {
   WDDM_SYNC_UNSIGNALED,
   WDDM_SYNC_SIGNALED,
   WDDM_SYNC_FENCE,                /* signaled once the KMD's fence counter reaches .fence */
};

struct wddm_sync {
   struct vk_sync vk;
   enum wddm_sync_state state;     /* both under device->submit_mutex */
   uint32_t fence;
};

static struct wddm_sync *
to_wddm_sync(struct vk_sync *sync)
{
   return container_of(sync, struct wddm_sync, vk);
}

static bool
fence_after(uint32_t a, uint32_t b)
{
   return (int32_t) (a - b) > 0;
}

/* abs_timeout_ns is os_time_get_nano() based, i.e. QueryPerformanceCounter: the clock the KMD compares with */
static VkResult
wddm_wait_fence(struct tu_device *dev, uint32_t fence, uint64_t abs_timeout_ns)
{
   for (;;) {
      struct drm_msm_wait_fence req = {
         .fence = fence,
         .flags = SPESGPU_WAIT_FENCE_TIMEOUT,
      };
      uint64_t t = MIN2(abs_timeout_ns, (uint64_t) INT64_MAX);
      req.timeout.tv_sec = t / 1000000000ull;
      req.timeout.tv_nsec = t % 1000000000ull;

      int ret = drmCommandWrite(dev->fd, DRM_MSM_WAIT_FENCE, &req, sizeof(req));
      if (ret == 0)
         return VK_SUCCESS;
      if (ret != -ETIMEDOUT) {
         SpesWddmLogf("vk: wait for fence %u failed: %d\n", fence, ret);
         return vk_device_set_lost(&dev->vk, "wait for fence %u failed: %d", fence, ret);
      }
      if ((uint64_t) os_time_get_nano() >= abs_timeout_ns)
         return VK_TIMEOUT;
   }
}

/* Sleeps until another submit or signal happened. submit_mutex is held. */
static bool
wddm_cond_wait(struct tu_device *dev, uint64_t abs_timeout_ns)
{
   if (abs_timeout_ns >= INT64_MAX)
      return pthread_cond_wait(&dev->timeline_cond, &dev->submit_mutex) == 0;

   struct timespec abstime = {
      .tv_sec = (time_t) (abs_timeout_ns / 1000000000ull),
      .tv_nsec = (long) (abs_timeout_ns % 1000000000ull),
   };
   return pthread_cond_timedwait(&dev->timeline_cond, &dev->submit_mutex, &abstime) == 0;
}

static VkResult
wddm_sync_init(struct vk_device *device, struct vk_sync *sync, uint64_t initial_value)
{
   struct wddm_sync *s = to_wddm_sync(sync);
   s->state = initial_value ? WDDM_SYNC_SIGNALED : WDDM_SYNC_UNSIGNALED;
   s->fence = 0;
   return VK_SUCCESS;
}

static void
wddm_sync_finish(struct vk_device *device, struct vk_sync *sync)
{
}

static VkResult
wddm_sync_set(struct vk_device *_device, struct vk_sync *sync, enum wddm_sync_state state)
{
   struct tu_device *dev = container_of(_device, struct tu_device, vk);

   pthread_mutex_lock(&dev->submit_mutex);
   to_wddm_sync(sync)->state = state;
   pthread_cond_broadcast(&dev->timeline_cond);
   pthread_mutex_unlock(&dev->submit_mutex);
   return VK_SUCCESS;
}

static VkResult
wddm_sync_signal(struct vk_device *device, struct vk_sync *sync, uint64_t value)
{
   return wddm_sync_set(device, sync, WDDM_SYNC_SIGNALED);
}

static VkResult
wddm_sync_reset(struct vk_device *device, struct vk_sync *sync)
{
   return wddm_sync_set(device, sync, WDDM_SYNC_UNSIGNALED);
}

static VkResult
wddm_sync_move(struct vk_device *_device, struct vk_sync *dst, struct vk_sync *src)
{
   struct tu_device *dev = container_of(_device, struct tu_device, vk);
   struct wddm_sync *d = to_wddm_sync(dst), *s = to_wddm_sync(src);

   pthread_mutex_lock(&dev->submit_mutex);
   d->state = s->state;
   d->fence = s->fence;
   s->state = WDDM_SYNC_UNSIGNALED;
   pthread_cond_broadcast(&dev->timeline_cond);
   pthread_mutex_unlock(&dev->submit_mutex);
   return VK_SUCCESS;
}

static VkResult
wddm_sync_wait_many(struct vk_device *_device,
                    uint32_t wait_count,
                    const struct vk_sync_wait *waits,
                    enum vk_sync_wait_flags wait_flags,
                    uint64_t abs_timeout_ns)
{
   struct tu_device *dev = container_of(_device, struct tu_device, vk);
   const bool any = wait_flags & VK_SYNC_WAIT_ANY;
   const bool pending = wait_flags & VK_SYNC_WAIT_PENDING;

   if (wait_count == 0)
      return VK_SUCCESS;

   pthread_mutex_lock(&dev->submit_mutex);
   for (;;) {
      uint32_t unsignaled = 0, signaled = 0, fences = 0;
      uint32_t first = 0, last = 0;

      for (uint32_t i = 0; i < wait_count; i++) {
         struct wddm_sync *s = to_wddm_sync(waits[i].sync);
         switch (s->state) {
         case WDDM_SYNC_UNSIGNALED:
            unsignaled++;
            break;
         case WDDM_SYNC_SIGNALED:
            signaled++;
            break;
         case WDDM_SYNC_FENCE:
            if (fences == 0 || fence_after(first, s->fence))
               first = s->fence;
            if (fences == 0 || fence_after(s->fence, last))
               last = s->fence;
            fences++;
            break;
         }
      }

      /* one ring in order: "any" is the oldest fence, "all" is the newest */
      if (any && signaled) {
         pthread_mutex_unlock(&dev->submit_mutex);
         return VK_SUCCESS;
      }
      if (any ? fences > 0 : unsignaled == 0) {
         pthread_mutex_unlock(&dev->submit_mutex);
         if (pending || fences == 0)
            return VK_SUCCESS;
         return wddm_wait_fence(dev, any ? first : last, abs_timeout_ns);
      }

      /* wait before submit: a later submit or signal wakes us */
      if ((uint64_t) os_time_get_nano() >= abs_timeout_ns || !wddm_cond_wait(dev, abs_timeout_ns)) {
         if ((uint64_t) os_time_get_nano() >= abs_timeout_ns) {
            pthread_mutex_unlock(&dev->submit_mutex);
            return VK_TIMEOUT;
         }
      }
   }
}

static const struct vk_sync_type wddm_sync_type = {
   .size = sizeof(struct wddm_sync),
   .features = (enum vk_sync_features)
               (VK_SYNC_FEATURE_BINARY |
                VK_SYNC_FEATURE_GPU_WAIT |
                VK_SYNC_FEATURE_GPU_MULTI_WAIT |
                VK_SYNC_FEATURE_CPU_WAIT |
                VK_SYNC_FEATURE_CPU_RESET |
                VK_SYNC_FEATURE_CPU_SIGNAL |
                VK_SYNC_FEATURE_WAIT_ANY |
                VK_SYNC_FEATURE_WAIT_PENDING),
   .init = wddm_sync_init,
   .finish = wddm_sync_finish,
   .signal = wddm_sync_signal,
   .reset = wddm_sync_reset,
   .move = wddm_sync_move,
   .wait_many = wddm_sync_wait_many,
};

static VkResult
wddm_device_wait_u_trace(struct tu_device *dev, struct tu_u_trace_syncobj *syncobj)
{
   return wddm_wait_fence(dev, syncobj->fence, os_time_get_nano() + 1000000000ull);
}

/* ---- submit ---- */

static void
add_cmd(struct drm_msm_gem_submit_cmd *cmds, uint32_t *n, const struct tu_cs_entry *entry)
{
   cmds[(*n)++] = (struct drm_msm_gem_submit_cmd) {
      .type = MSM_SUBMIT_CMD_BUF,
      .submit_idx = entry->bo->bo_list_idx,
      .submit_offset = (uint32_t) entry->offset,
      .size = (uint32_t) entry->size,
   };
}

/* submit_mutex is held. Fences and semaphores of the submit get the fence of the queue's newest work. */
static void
wddm_signal_locked(struct tu_queue *queue, struct vk_queue_submit *submit)
{
   for (uint32_t i = 0; i < submit->signal_count; i++) {
      struct wddm_sync *s = to_wddm_sync(submit->signals[i].sync);
      /* waits of an empty submit are older than the newest fence of the ring, on whichever queue they ran */
      uint32_t fence = queue->fence;
      bool have = queue->fence >= 0;
      for (uint32_t j = 0; j < submit->wait_count; j++) {
         struct wddm_sync *w = to_wddm_sync(submit->waits[j].sync);
         if (w->state == WDDM_SYNC_FENCE && (!have || fence_after(w->fence, fence))) {
            fence = w->fence;
            have = true;
         }
      }
      s->fence = fence;
      s->state = have ? WDDM_SYNC_FENCE : WDDM_SYNC_SIGNALED;
   }
   pthread_cond_broadcast(&queue->device->timeline_cond);
}

static VkResult
wddm_queue_submit(struct tu_queue *queue, struct vk_queue_submit *vk_submit)
{
   MESA_TRACE_FUNC();
   struct tu_device *dev = queue->device;

   if (vk_submit->command_buffer_count == 0) {
      pthread_mutex_lock(&dev->submit_mutex);
      wddm_signal_locked(queue, vk_submit);
      pthread_mutex_unlock(&dev->submit_mutex);
      return VK_SUCCESS;
   }

   const uint32_t perf_pass_index = dev->perfcntrs_pass_cs ? vk_submit->perf_pass_index : ~0;
   const bool u_trace_enabled = u_trace_should_process(&dev->trace_context);
   bool has_trace_points = false;
   VkResult result = VK_SUCCESS;

   if (TU_DEBUG(LOG_SKIP_GMEM_OPS))
      tu_dbg_log_gmem_load_store_skips(dev);

   pthread_mutex_lock(&dev->submit_mutex);

   static_assert(offsetof(struct tu_cmd_buffer, vk) == 0, "vk must be first member of tu_cmd_buffer");
   struct tu_cmd_buffer **cmd_buffers = (struct tu_cmd_buffer **) vk_submit->command_buffers;
   uint32_t cmdbuf_count = vk_submit->command_buffer_count;
   struct drm_msm_gem_submit_cmd *cmds = NULL;
   struct tu_u_trace_submission_data *trace_data = NULL;
   struct tu_cs *autotune_cs = NULL;
   uint32_t max_cmds = 1, nr_cmds = 0, submit_idx;    /* 1: autotune */
   struct drm_msm_gem_submit req;
   int ret = 0;

   result = tu_insert_dynamic_cmdbufs(dev, &cmd_buffers, &cmdbuf_count);
   if (result != VK_SUCCESS)
      goto out;

   for (uint32_t i = 0; i < cmdbuf_count; i++) {
      max_cmds += cmd_buffers[i]->cs.entry_count + 2;  /* 2: perf counter pass, trace copy */
      if (u_trace_enabled && u_trace_has_points(&cmd_buffers[i]->trace))
         has_trace_points = true;
   }

   cmds = (struct drm_msm_gem_submit_cmd *)
      vk_zalloc(&dev->vk.alloc, sizeof(*cmds) * max_cmds, 8, VK_SYSTEM_ALLOCATION_SCOPE_COMMAND);
   if (!cmds) {
      result = vk_error(queue, VK_ERROR_OUT_OF_HOST_MEMORY);
      goto out;
   }

   if (has_trace_points) {
      result = tu_u_trace_submission_data_create(dev, cmd_buffers, cmdbuf_count, &trace_data);
      if (result != VK_SUCCESS)
         goto out;
   }

   submit_idx = dev->submit_count++;
   (void) submit_idx;

   if (tu_autotune_submit_requires_fence(cmd_buffers, cmdbuf_count))
      autotune_cs = tu_autotune_on_submit(dev, &dev->autotune, cmd_buffers, cmdbuf_count);

   /* the commands name buffers by their index in bo_list, which moves when a buffer is freed */
   mtx_lock(&dev->bo_mutex);
   for (uint32_t i = 0; i < cmdbuf_count; i++) {
      struct tu_cs *cs = &cmd_buffers[i]->cs;

      if (perf_pass_index != ~0)
         add_cmd(cmds, &nr_cmds, &dev->perfcntrs_pass_cs_entries[perf_pass_index]);
      for (uint32_t j = 0; j < cs->entry_count; j++)
         add_cmd(cmds, &nr_cmds, &cs->entries[j]);
      if (trace_data && trace_data->cmd_trace_data[i].timestamp_copy_cs)
         add_cmd(cmds, &nr_cmds, &trace_data->cmd_trace_data[i].timestamp_copy_cs->entries[0]);
   }
   if (autotune_cs)
      add_cmd(cmds, &nr_cmds, &autotune_cs->entries[0]);
   assert(nr_cmds <= max_cmds);

   /* one ring in order: parts of a long submit behave like one submit */
   for (uint32_t first = 0; first < nr_cmds && ret == 0; first += WDDM_MAX_CMDS) {
      memset(&req, 0, sizeof(req));
      req.flags = MSM_PIPE_3D0 | MSM_SUBMIT_NO_IMPLICIT;
      req.nr_bos = dev->bo_count;
      req.nr_cmds = MIN2(nr_cmds - first, WDDM_MAX_CMDS);
      req.bos = (uint64_t) (uintptr_t) dev->bo_list;
      req.cmds = (uint64_t) (uintptr_t) (cmds + first);
      req.queueid = queue->msm_queue_id;
      ret = drmCommandWriteRead(dev->fd, DRM_MSM_GEM_SUBMIT, &req, sizeof(req));
      if (ret == 0)
         p_atomic_set(&queue->fence, req.fence);
   }
   mtx_unlock(&dev->bo_mutex);

   tu_debug_bos_print_stats(dev);

   if (ret) {
      SpesWddmLogf("vk: submit of %u commands, %u buffers failed: %d\n", nr_cmds, dev->bo_count, ret);
      result = vk_device_set_lost(&dev->vk, "submit failed: %d", ret);
      goto out;
   }

   if (trace_data) {
      trace_data->submission_id = dev->submit_count;
      trace_data->gpu_ts_offset = 0;
      trace_data->syncobj = (struct tu_u_trace_syncobj *)
         vk_alloc(&dev->vk.alloc, sizeof(struct tu_u_trace_syncobj), 8, VK_SYSTEM_ALLOCATION_SCOPE_DEVICE);
      trace_data->syncobj->fence = queue->fence;
      trace_data->syncobj->msm_queue_id = queue->msm_queue_id;

      for (uint32_t i = 0; i < trace_data->cmd_buffer_count; i++) {
         bool free_data = i == trace_data->last_buffer_with_tracepoints;
         if (trace_data->cmd_trace_data[i].trace)
            u_trace_flush(trace_data->cmd_trace_data[i].trace, trace_data, dev->vk.current_frame, free_data);
         if (!trace_data->cmd_trace_data[i].timestamp_copy_cs) {
            /* u_trace is owned by cmd_buffer */
            trace_data->cmd_trace_data[i].trace = NULL;
         }
      }
      trace_data = NULL;
   }

   wddm_signal_locked(queue, vk_submit);

out:
   pthread_mutex_unlock(&dev->submit_mutex);

   if (trace_data)
      tu_u_trace_submission_data_finish(dev, trace_data);
   if (cmd_buffers != (struct tu_cmd_buffer **) vk_submit->command_buffers)
      vk_free(&dev->vk.alloc, cmd_buffers);
   vk_free(&dev->vk.alloc, cmds);

   if (result == VK_SUCCESS)
      u_trace_context_process(&dev->trace_context, false);
   return result;
}

static const struct tu_knl wddm_knl_funcs = {
      .name = "wddm",

      .device_init = wddm_device_init,
      .device_finish = wddm_device_finish,
      .device_get_gpu_timestamp = wddm_device_get_gpu_timestamp,
      .device_get_suspend_count = wddm_device_get_suspend_count,
      .device_check_status = wddm_device_check_status,
      .submitqueue_new = wddm_submitqueue_new,
      .submitqueue_close = wddm_submitqueue_close,
      .bo_init = wddm_bo_init,
      .bo_init_dmabuf = wddm_bo_init_dmabuf,
      .bo_export_dmabuf = wddm_bo_export_dmabuf,
      .bo_map = wddm_bo_map,
      .bo_allow_dump = wddm_bo_allow_dump,
      .bo_finish = wddm_bo_finish,
      .device_wait_u_trace = wddm_device_wait_u_trace,
      .queue_submit = wddm_queue_submit,
};

/* VK_ERROR_INCOMPATIBLE_DRIVER: no SpesGpu adapter, the loader goes on with other drivers */
VkResult
tu_knl_wddm_load(struct tu_instance *instance)
{
   struct fd_wddm_kmt *kmt;
   struct tu_physical_device *device;
   uint64_t gpu_id, chip_id, gmem_size, gmem_base, priorities = 1;
   VkResult result;

   if (fd_wddm_reg_dword("VkEnable", 1) == 0) {
      SpesWddmLogf("vk: VkEnable = 0, no Vulkan device\n");
      return VK_ERROR_INCOMPATIBLE_DRIVER;
   }

   int fd = fd_wddm_kmt_open(&kmt);
   if (fd < 0) {
      SpesWddmLogf("vk: no SpesGpu adapter\n");
      return VK_ERROR_INCOMPATIBLE_DRIVER;
   }

   device = (struct tu_physical_device *)
      vk_zalloc(&instance->vk.alloc, sizeof(*device), 8, VK_SYSTEM_ALLOCATION_SCOPE_INSTANCE);
   if (!device) {
      fd_wddm_kmt_close(kmt);
      return vk_error(instance, VK_ERROR_OUT_OF_HOST_MEMORY);
   }

   if (wddm_get_param(fd, MSM_PARAM_GPU_ID, &gpu_id) || wddm_get_param(fd, MSM_PARAM_CHIP_ID, &chip_id) ||
       wddm_get_param(fd, MSM_PARAM_GMEM_SIZE, &gmem_size) || wddm_get_param(fd, MSM_PARAM_GMEM_BASE, &gmem_base)) {
      result = vk_startup_errorf(instance, VK_ERROR_INITIALIZATION_FAILED, "could not query the GPU");
      goto fail;
   }
   wddm_get_param(fd, MSM_PARAM_PRIORITIES, &priorities);

   device->instance = instance;
   device->local_fd = fd;
   device->wddm_kmt = kmt;
   device->master_fd = -1;
   device->kgsl_dma_fd = -1;
   device->dev_id.gpu_id = gpu_id;
   device->dev_id.chip_id = chip_id;
   device->gmem_size = debug_get_num_option("TU_GMEM", gmem_size);
   device->gmem_base = gmem_base;
   device->submitqueue_priority_count = priorities;
   device->has_set_iova = false;
   /* Apps look for HOST_CACHED memory to read back. The mapping is write-combined all the same: correct, only slower. */
   device->has_cached_coherent_memory = true;

   device->timeline_type = vk_sync_timeline_get_type(&wddm_sync_type);
   device->sync_types[0] = &wddm_sync_type;
   device->sync_types[1] = &device->timeline_type.sync;
   device->sync_types[2] = NULL;

   /* every buffer is physically contiguous below 4 GB: promise less than the RAM size suggests */
   device->heap.size = MIN2(tu_get_system_heap_size(device), 1024ull * 1024 * 1024);
   device->heap.used = 0u;
   device->heap.flags = VK_MEMORY_HEAP_DEVICE_LOCAL_BIT;

   instance->knl = &wddm_knl_funcs;

   /* The Adreno 610 has no hardware multiview, so Turnip reports only Vulkan 1.0 for it. TU_DEBUG=noconform reports 1.3 (what DXVK
    * and most apps want) with the multi-viewport and multiview parts unusable. VkConform = 1 gives the strict answer. */
   if (fd_wddm_reg_dword("VkConform", 0) == 0)
      tu_env.debug |= TU_DEBUG_NOCONFORM;

   result = tu_physical_device_init(device, instance);
   if (result != VK_SUCCESS)
      goto fail;

   SpesWddmLogf("vk: %s, chip %llx, GMEM %u KB\n", device->name, (unsigned long long) chip_id, device->gmem_size / 1024);
   list_addtail(&device->vk.link, &instance->vk.physical_devices.list);
   return VK_SUCCESS;

fail:
   SpesWddmLogf("vk: physical device failed: %d\n", result);
   vk_free(&instance->vk.alloc, device);
   fd_wddm_kmt_close(kmt);
   return result;
}
