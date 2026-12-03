/*
 * vdrm over the hosted XNU guest's virtio GPU (OneiOS, Galaxy A56).
 *
 * What vdrm_virtgpu.c does with Linux's DRM_IOCTL_VIRTGPU_*, done with the methods of the accelerator's user client
 * (DroidVMVirtgpuABI.h: IOAcceleratorES, open type 0x4149, {'NTNL', DROIDVM_VIRTGPU_METHOD + op} then the record).
 * One connection is one DRM context. The kernel numbers fenced submissions per ring and waits for a number; there
 * are no DRM syncobjs, so this file also serves a util_sync_provider whose objects live here, in the process: a
 * signal is "ring R reached fence F", a GPU wait on one becomes a CPU wait before the submission that names it.
 *
 * SPDX-License-Identifier: MIT
 */

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <IOKit/IOKitLib.h>
#include <mach/mach.h>

#include "vdrm.h"

#include "drm-uapi/drm.h"
#include "drm-uapi/virtgpu_drm.h"
#include "util/log.h"
#include "util/os_time.h"
#include "util/u_sync_provider.h"

#include "DroidVMVirtgpuABI.h"

#define SHMEM_SZ 0x4000
#define TUNNEL_MAGIC 0x4e544e4cu /* 'NTNL' */
#define MAX_RINGS 64

/* One sync object: a timeline of (point, ring, fence) entries; a binary object is point 0. "value" is the highest
 * point known to be signaled. An entry with ring 0 and fence 0 is signaled already (a CPU signal). */
struct dsync_point {
   uint64_t point;
   uint32_t ring;
   uint64_t fence;
};

struct dsync {
   bool used;
   bool binary_signaled;   /* binary objects: the state, when no fence is pending */
   bool binary_pending;    /* binary objects: waits for (ring, fence) below */
   uint32_t ring;
   uint64_t fence;
   uint64_t value;         /* timelines: highest signaled point */
   struct dsync_point *pending;
   uint32_t pending_count, pending_capacity;
};

struct darwin_device {
   struct vdrm_device base;
   io_connect_t conn;
   uint32_t selector;
   uint32_t shmem_handle;

   /* Highest fence asked for on each ring (bo_wait waits for all of them: the kernel has no per-BO idle wait). */
   uint64_t last_fence[MAX_RINGS];

   /* The sync provider, embedded: execbuf_locked attaches fences to its objects. */
   struct util_sync_provider sync;
   pthread_mutex_t sync_lock;
   pthread_cond_t sync_cond;   /* broadcast when an object gets a fence or is signaled */
   struct dsync *objs;
   uint32_t obj_capacity;
};
DEFINE_CAST(vdrm_device, darwin_device)

static struct darwin_device *
sync_to_dev(struct util_sync_provider *p)
{
   return (struct darwin_device *)((char *)p - offsetof(struct darwin_device, sync));
}

static kern_return_t
vg_call(struct darwin_device *dd, uint32_t op, const void *in, size_t in_size, void *out, size_t out_size)
{
   uint8_t stack[512];
   uint8_t *buffer = in_size + 8 <= sizeof(stack) ? stack : malloc(in_size + 8);
   if (!buffer)
      return kIOReturnNoMemory;
   const uint32_t header[2] = {TUNNEL_MAGIC, DROIDVM_VIRTGPU_METHOD + op};
   memcpy(buffer, header, sizeof(header));
   if (in_size)
      memcpy(buffer + 8, in, in_size);
   size_t out_bytes = out_size;
   kern_return_t kr = IOConnectCallStructMethod(dd->conn, dd->selector, buffer, in_size + 8,
                                                out_size ? out : NULL, out_size ? &out_bytes : NULL);
   if (buffer != stack)
      free(buffer);
   return kr;
}

static int
kr_to_errno(kern_return_t kr)
{
   switch (kr) {
   case KERN_SUCCESS: return 0;
   case kIOReturnTimeout: return ETIME;
   case kIOReturnBusy: return EBUSY;
   case kIOReturnNoMemory: case kIOReturnNoResources: return ENOMEM;
   case kIOReturnBadArgument: return EINVAL;
   case kIOReturnUnsupported: return ENOTSUP;
   default: return EIO;
   }
}

/* timeout_ns: relative; 0 polls. Returns 0, or ETIME. */
static int
wait_fence_ns(struct darwin_device *dd, uint32_t ring, uint64_t fence, uint64_t timeout_ns)
{
   if (!fence)
      return 0;
   const struct droidvm_virtgpu_wait_fence wait = {ring, 0, fence, timeout_ns};
   kern_return_t kr = vg_call(dd, DROIDVM_VIRTGPU_WAIT_FENCE, &wait, sizeof(wait), NULL, 0);
   return kr == KERN_SUCCESS ? 0 : kr_to_errno(kr) == EBUSY ? ETIME : kr_to_errno(kr);
}

/* ---- vdrm_device_funcs ---------------------------------------------------------------------------------------- */

static int dsync_wait_points(struct darwin_device *dd, const uint32_t *handles, const uint64_t *points, unsigned count,
                             int64_t abs_timeout_ns, bool wait_all, bool wait_for_submit, uint32_t *first);
static void dsync_attach(struct darwin_device *dd, uint32_t handle, uint64_t point, uint32_t ring, uint64_t fence);

static int
darwin_execbuf_locked(struct vdrm_device *vdev, struct vdrm_execbuf_params *p, void *command, unsigned size)
{
   struct darwin_device *dd = to_darwin_device(vdev);
   simple_mtx_assert_locked(&vdev->eb_lock);
   assert(size);

   if (p->has_in_fence_fd) {
      mesa_loge("vdrm_darwin: in fence fds are not supported");
      return -EINVAL;
   }

   /* GPU waits become CPU waits: the kernel cannot hold a submission for another ring's fence. Same-ring waits are
    * ordered by the ring already, but checking them costs only the call. */
   if (p->num_in_syncobjs) {
      uint32_t handles[p->num_in_syncobjs];
      uint64_t points[p->num_in_syncobjs];
      for (unsigned i = 0; i < p->num_in_syncobjs; i++) {
         handles[i] = p->in_syncobjs[i].handle;
         points[i] = p->in_syncobjs[i].point;
      }
      int r = dsync_wait_points(dd, handles, points, p->num_in_syncobjs, INT64_MAX, true, true, NULL);
      if (r)
         return -r;
   }

   const bool fenced = p->needs_out_fence_fd || p->num_out_syncobjs;
   const size_t total = sizeof(struct droidvm_virtgpu_execbuffer) + size;
   if (size > DROIDVM_VIRTGPU_MAX_COMMAND)
      return -E2BIG;
   uint8_t *exec = malloc(total);
   if (!exec)
      return -ENOMEM;
   const struct droidvm_virtgpu_execbuffer e = {fenced ? DROIDVM_VIRTGPU_EXEC_FENCE : 0, (uint32_t)p->ring_idx, size, 0};
   memcpy(exec, &e, sizeof(e));
   memcpy(exec + sizeof(e), command, size);
   struct droidvm_virtgpu_execbuffer_reply reply = {0};
   kern_return_t kr = vg_call(dd, DROIDVM_VIRTGPU_EXECBUFFER, exec, total, &reply, sizeof(reply));
   free(exec);
   if (kr != KERN_SUCCESS) {
      mesa_loge("vdrm_darwin: EXECBUFFER failed: 0x%x", kr);
      return -kr_to_errno(kr);
   }

   if (fenced) {
      const uint32_t ring = (uint32_t)p->ring_idx;
      if (ring < MAX_RINGS && reply.fence > dd->last_fence[ring])
         dd->last_fence[ring] = reply.fence;
      for (unsigned i = 0; i < p->num_out_syncobjs; i++)
         dsync_attach(dd, p->out_syncobjs[i].handle, p->out_syncobjs[i].point, ring, reply.fence);
      /* No fds here: the "fence fd" is the (ring, fence) pair, read back by darwin_wait_fence. */
      if (p->needs_out_fence_fd)
         p->fence_fd = (int)(((uint64_t)ring << 24) | (reply.fence & 0xffffff));
   }
   return 0;
}

static int
darwin_flush_locked(struct vdrm_device *vdev, uintptr_t *fencep)
{
   simple_mtx_assert_locked(&vdev->eb_lock);
   if (!vdev->reqbuf_len)
      return 0;

   struct vdrm_execbuf_params p = {.needs_out_fence_fd = !!fencep};
   int ret = darwin_execbuf_locked(vdev, &p, vdev->reqbuf, vdev->reqbuf_len);
   if (ret)
      return ret;
   vdev->reqbuf_len = 0;
   vdev->reqbuf_cnt = 0;
   if (fencep)
      *fencep = (uintptr_t)(unsigned)p.fence_fd;
   return 0;
}

static void
darwin_wait_fence(struct vdrm_device *vdev, uintptr_t fence)
{
   struct darwin_device *dd = to_darwin_device(vdev);
   const uint32_t ring = (uint32_t)(fence >> 24) & 0xff;
   /* The low 24 bits of the fence: compare against the ring's last fence to get the full number back. */
   uint64_t number = dd->last_fence[ring < MAX_RINGS ? ring : 0];
   number = (number & ~0xffffffull) | (fence & 0xffffff);
   if (number > dd->last_fence[ring < MAX_RINGS ? ring : 0])
      number -= 0x1000000;
   wait_fence_ns(dd, ring, number, UINT64_MAX);
}

static uint32_t
darwin_dmabuf_to_handle(struct vdrm_device *vdev, int fd)
{
   mesa_loge("vdrm_darwin: dma-buf import is not supported");
   return 0;
}

static uint32_t
darwin_handle_to_res_id(struct vdrm_device *vdev, uint32_t handle)
{
   struct darwin_device *dd = to_darwin_device(vdev);
   const struct droidvm_virtgpu_handle h = {handle, 0};
   struct droidvm_virtgpu_resource_info_reply info = {0};
   kern_return_t kr = vg_call(dd, DROIDVM_VIRTGPU_RESOURCE_INFO, &h, sizeof(h), &info, sizeof(info));
   if (kr != KERN_SUCCESS) {
      mesa_loge("vdrm_darwin: RESOURCE_INFO failed: 0x%x", kr);
      return 0;
   }
   return info.resource_id;
}

static uint32_t
darwin_bo_create(struct vdrm_device *vdev, size_t size, uint32_t blob_flags, uint64_t blob_id, uint32_t blob_hints,
                 struct vdrm_ccmd_req *req)
{
   struct darwin_device *dd = to_darwin_device(vdev);
   simple_mtx_assert_locked(&vdev->eb_lock);

   const bool guest_alloc = vdev->supports_guest_alloc;
   const uint32_t cmd_size = req ? req->len : 0;
   const size_t total = sizeof(struct droidvm_virtgpu_create_blob) + cmd_size;
   uint8_t *buffer = malloc(total);
   if (!buffer)
      return 0;
   /* VIRTGPU_BLOB_FLAG_USE_MAPPABLE == DROIDVM_VIRTGPU_BLOB_FLAG_MAPPABLE; SHAREABLE and CROSS_DEVICE mean nothing
    * here (no dma-bufs leave this process). */
   const struct droidvm_virtgpu_create_blob b = {
      guest_alloc ? DROIDVM_VIRTGPU_BLOB_MEM_HOST3D_GUEST : DROIDVM_VIRTGPU_BLOB_MEM_HOST3D,
      (blob_flags & VIRTGPU_BLOB_FLAG_USE_MAPPABLE ? DROIDVM_VIRTGPU_BLOB_FLAG_MAPPABLE : 0) |
         (guest_alloc ? DROIDVM_VIRTGPU_BLOB_FLAG_CREATE_GUEST_HANDLE : 0),
      size, blob_id, cmd_size, 0,
   };
   memcpy(buffer, &b, sizeof(b));
   if (cmd_size)
      memcpy(buffer + sizeof(b), req, cmd_size);
   struct droidvm_virtgpu_create_blob_reply reply = {0};
   kern_return_t kr = vg_call(dd, DROIDVM_VIRTGPU_CREATE_BLOB, buffer, total, &reply, sizeof(reply));
   free(buffer);
   if (kr != KERN_SUCCESS) {
      mesa_loge("vdrm_darwin: CREATE_BLOB (%zu bytes) failed: 0x%x", size, kr);
      return 0;
   }
   return reply.handle;
}

static int
darwin_bo_wait(struct vdrm_device *vdev, uint32_t handle)
{
   /* No per-resource idle wait in the kernel: wait for everything fenced so far. Callers use this rarely (CPU access
    * to a BO the GPU may still use). */
   struct darwin_device *dd = to_darwin_device(vdev);
   for (uint32_t ring = 0; ring < MAX_RINGS; ring++)
      if (dd->last_fence[ring])
         wait_fence_ns(dd, ring, dd->last_fence[ring], UINT64_MAX);
   return 0;
}

static void *
darwin_bo_map(struct vdrm_device *vdev, uint32_t handle, size_t size, void *placed_addr)
{
   struct darwin_device *dd = to_darwin_device(vdev);
   if (placed_addr) {
      /* The kernel picks the address. */
      mesa_loge("vdrm_darwin: placed mappings are not supported");
      return NULL;
   }
   const struct droidvm_virtgpu_handle h = {handle, 0};
   struct droidvm_virtgpu_map_reply map = {0};
   kern_return_t kr = vg_call(dd, DROIDVM_VIRTGPU_MAP, &h, sizeof(h), &map, sizeof(map));
   if (kr != KERN_SUCCESS || !map.address || map.size < size) {
      mesa_loge("vdrm_darwin: MAP failed: 0x%x (size %llu, wanted %zu)", kr, (unsigned long long)map.size, size);
      return NULL;
   }
   return (void *)(uintptr_t)map.address;
}

static int
darwin_bo_export_dmabuf(struct vdrm_device *vdev, uint32_t handle)
{
   mesa_loge("vdrm_darwin: dma-buf export is not supported");
   return -ENOTSUP;
}

static void
gem_close(struct darwin_device *dd, uint32_t handle)
{
   /* The kernel lets the context's submissions finish before the pages go back, and unmaps the CPU view. */
   const struct droidvm_virtgpu_handle h = {handle, 0};
   vg_call(dd, DROIDVM_VIRTGPU_GEM_CLOSE, &h, sizeof(h), NULL, 0);
}

static void
darwin_bo_close(struct vdrm_device *vdev, uint32_t handle)
{
   if (vdev->reqbuf_len) {
      simple_mtx_lock(&vdev->eb_lock);
      darwin_flush_locked(vdev, NULL);
      simple_mtx_unlock(&vdev->eb_lock);
   }
   gem_close(to_darwin_device(vdev), handle);
}

static void
darwin_close(struct vdrm_device *vdev)
{
   struct darwin_device *dd = to_darwin_device(vdev);
   /* Closing the connection ends the context and drops every resource, the shmem's too. */
   if (dd->conn)
      IOServiceClose(dd->conn);
   dd->conn = IO_OBJECT_NULL;
   for (uint32_t i = 0; i < dd->obj_capacity; i++)
      free(dd->objs[i].pending);
   free(dd->objs);
   pthread_cond_destroy(&dd->sync_cond);
   pthread_mutex_destroy(&dd->sync_lock);
}

static const struct vdrm_device_funcs funcs = {
   .flush_locked = darwin_flush_locked,
   .wait_fence = darwin_wait_fence,
   .execbuf_locked = darwin_execbuf_locked,
   .dmabuf_to_handle = darwin_dmabuf_to_handle,
   .handle_to_res_id = darwin_handle_to_res_id,
   .bo_create = darwin_bo_create,
   .bo_wait = darwin_bo_wait,
   .bo_map = darwin_bo_map,
   .bo_export_dmabuf = darwin_bo_export_dmabuf,
   .bo_close = darwin_bo_close,
   .close = darwin_close,
};

/* ---- the sync provider ---------------------------------------------------------------------------------------- */

static struct dsync *
dsync_get(struct darwin_device *dd, uint32_t handle)
{
   return handle && handle < dd->obj_capacity && dd->objs[handle].used ? &dd->objs[handle] : NULL;
}

/* Called with sync_lock held. Drops the pending entries whose fence has passed, raising "value". */
static void
dsync_update(struct darwin_device *dd, struct dsync *s)
{
   if (s->binary_pending && wait_fence_ns(dd, s->ring, s->fence, 0) == 0) {
      s->binary_pending = false;
      s->binary_signaled = true;
   }
   uint32_t kept = 0;
   for (uint32_t i = 0; i < s->pending_count; i++) {
      struct dsync_point *e = &s->pending[i];
      if (wait_fence_ns(dd, e->ring, e->fence, 0) == 0) {
         if (e->point > s->value)
            s->value = e->point;
      } else {
         s->pending[kept++] = *e;
      }
   }
   s->pending_count = kept;
}

static void
dsync_attach(struct darwin_device *dd, uint32_t handle, uint64_t point, uint32_t ring, uint64_t fence)
{
   pthread_mutex_lock(&dd->sync_lock);
   struct dsync *s = dsync_get(dd, handle);
   if (s) {
      if (!point) {
         s->binary_pending = true;
         s->binary_signaled = false;
         s->ring = ring;
         s->fence = fence;
      } else if (point > s->value) {
         if (s->pending_count == s->pending_capacity) {
            uint32_t capacity = s->pending_capacity ? s->pending_capacity * 2 : 4;
            struct dsync_point *grown = realloc(s->pending, capacity * sizeof(*grown));
            if (grown) {
               s->pending = grown;
               s->pending_capacity = capacity;
            }
         }
         if (s->pending_count < s->pending_capacity)
            s->pending[s->pending_count++] = (struct dsync_point){point, ring, fence};
      }
   }
   pthread_cond_broadcast(&dd->sync_cond);
   pthread_mutex_unlock(&dd->sync_lock);
}

/* Whether (handle, point) is signaled; *submitted says whether a fence (or a signal) exists for it at all. Called
 * with sync_lock held. */
static bool
dsync_check(struct darwin_device *dd, struct dsync *s, uint64_t point, bool *submitted)
{
   dsync_update(dd, s);
   if (!point) {
      *submitted = s->binary_signaled || s->binary_pending;
      return s->binary_signaled;
   }
   if (s->value >= point) {
      *submitted = true;
      return true;
   }
   *submitted = false;
   for (uint32_t i = 0; i < s->pending_count; i++)
      if (s->pending[i].point >= point)
         *submitted = true;
   return false;
}

static int64_t
now_ns(void)
{
   return os_time_get_nano();
}

/* abs_timeout_ns on CLOCK_MONOTONIC (as DRM's syncobj waits); returns 0 or an errno (ETIME, EINVAL). */
static int
dsync_wait_points(struct darwin_device *dd, const uint32_t *handles, const uint64_t *points, unsigned count,
                  int64_t abs_timeout_ns, bool wait_all, bool wait_for_submit, uint32_t *first)
{
   pthread_mutex_lock(&dd->sync_lock);
   int result = 0;
   for (;;) {
      unsigned done = 0, unsubmitted = 0;
      int first_done = -1;
      for (unsigned i = 0; i < count; i++) {
         struct dsync *s = dsync_get(dd, handles[i]);
         if (!s) {
            result = EINVAL;
            goto out;
         }
         bool submitted;
         if (dsync_check(dd, s, points ? points[i] : 0, &submitted)) {
            done++;
            if (first_done < 0)
               first_done = (int)i;
         } else if (!submitted) {
            unsubmitted++;
         }
      }
      if (wait_all ? done == count : done > 0) {
         if (first)
            *first = first_done < 0 ? 0 : (uint32_t)first_done;
         goto out;
      }
      if (unsubmitted && !wait_for_submit) {
         result = EINVAL;
         goto out;
      }
      const int64_t now = now_ns();
      if (now >= abs_timeout_ns) {
         result = ETIME;
         goto out;
      }

      /* Something is unsubmitted: sleep until a signal or a fence arrives. Otherwise block on the first pending
       * fence in the kernel, a bounded slice at a time so a wait-any sees the others too. */
      const int64_t slice = MIN2(abs_timeout_ns - now, wait_all ? 50000000 : 2000000);
      if (unsubmitted) {
         struct timespec ts;
         clock_gettime(CLOCK_REALTIME, &ts);
         int64_t deadline = (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec + slice;
         ts.tv_sec = deadline / 1000000000;
         ts.tv_nsec = deadline % 1000000000;
         pthread_cond_timedwait(&dd->sync_cond, &dd->sync_lock, &ts);
         continue;
      }
      uint32_t ring = 0;
      uint64_t fence = 0;
      for (unsigned i = 0; i < count && !fence; i++) {
         struct dsync *s = dsync_get(dd, handles[i]);
         if (s->binary_pending) {
            ring = s->ring;
            fence = s->fence;
         } else if (s->pending_count) {
            ring = s->pending[0].ring;
            fence = s->pending[0].fence;
         }
      }
      pthread_mutex_unlock(&dd->sync_lock);
      if (fence)
         wait_fence_ns(dd, ring, fence, (uint64_t)slice);
      else
         usleep(100);
      pthread_mutex_lock(&dd->sync_lock);
   }
out:
   pthread_mutex_unlock(&dd->sync_lock);
   return result;
}

static int
fail(int error)
{
   errno = error;
   return error ? -1 : 0;
}

static int
dsync_create(struct util_sync_provider *p, uint32_t flags, uint32_t *handle)
{
   struct darwin_device *dd = sync_to_dev(p);
   pthread_mutex_lock(&dd->sync_lock);
   uint32_t h = 1;
   while (h < dd->obj_capacity && dd->objs[h].used)
      h++;
   if (h >= dd->obj_capacity) {
      uint32_t capacity = dd->obj_capacity ? dd->obj_capacity * 2 : 64;
      struct dsync *grown = realloc(dd->objs, capacity * sizeof(*grown));
      if (!grown) {
         pthread_mutex_unlock(&dd->sync_lock);
         return fail(ENOMEM);
      }
      memset(grown + dd->obj_capacity, 0, (capacity - dd->obj_capacity) * sizeof(*grown));
      dd->objs = grown;
      dd->obj_capacity = capacity;
   }
   dd->objs[h] = (struct dsync){.used = true, .binary_signaled = !!(flags & DRM_SYNCOBJ_CREATE_SIGNALED)};
   *handle = h;
   pthread_mutex_unlock(&dd->sync_lock);
   return 0;
}

static int
dsync_destroy(struct util_sync_provider *p, uint32_t handle)
{
   struct darwin_device *dd = sync_to_dev(p);
   pthread_mutex_lock(&dd->sync_lock);
   struct dsync *s = dsync_get(dd, handle);
   if (s) {
      free(s->pending);
      *s = (struct dsync){0};
   }
   pthread_mutex_unlock(&dd->sync_lock);
   return fail(s ? 0 : EINVAL);
}

static int
dsync_unsupported_fd(struct util_sync_provider *p, uint32_t handle, int *fd)
{
   return fail(ENOTSUP);
}

static int
dsync_unsupported_import(struct util_sync_provider *p, int fd, uint32_t *handle)
{
   return fail(ENOTSUP);
}

static int
dsync_unsupported_sync_file(struct util_sync_provider *p, uint32_t handle, int fd)
{
   return fail(ENOTSUP);
}

static int
dsync_wait(struct util_sync_provider *p, uint32_t *handles, unsigned num_handles, int64_t timeout_nsec, unsigned flags,
           uint32_t *first_signaled)
{
   return fail(dsync_wait_points(sync_to_dev(p), handles, NULL, num_handles, timeout_nsec,
                                 flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL,
                                 flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT, first_signaled));
}

static int
dsync_timeline_wait(struct util_sync_provider *p, uint32_t *handles, uint64_t *points, unsigned num_handles,
                    int64_t timeout_nsec, unsigned flags, uint32_t *first_signaled)
{
   /* WAIT_AVAILABLE (the point has a fence) is weaker than signaled; waiting for the signal satisfies it. */
   return fail(dsync_wait_points(sync_to_dev(p), handles, points, num_handles, timeout_nsec,
                                 flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL,
                                 flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT, first_signaled));
}

static int
dsync_reset(struct util_sync_provider *p, const uint32_t *handles, uint32_t count)
{
   struct darwin_device *dd = sync_to_dev(p);
   pthread_mutex_lock(&dd->sync_lock);
   int error = 0;
   for (uint32_t i = 0; i < count; i++) {
      struct dsync *s = dsync_get(dd, handles[i]);
      if (!s) {
         error = EINVAL;
         continue;
      }
      s->binary_signaled = s->binary_pending = false;
   }
   pthread_mutex_unlock(&dd->sync_lock);
   return fail(error);
}

static int
dsync_timeline_signal(struct util_sync_provider *p, const uint32_t *handles, uint64_t *points, uint32_t count)
{
   struct darwin_device *dd = sync_to_dev(p);
   pthread_mutex_lock(&dd->sync_lock);
   int error = 0;
   for (uint32_t i = 0; i < count; i++) {
      struct dsync *s = dsync_get(dd, handles[i]);
      if (!s) {
         error = EINVAL;
         continue;
      }
      const uint64_t point = points ? points[i] : 0;
      if (!point) {
         s->binary_signaled = true;
         s->binary_pending = false;
      } else if (point > s->value) {
         s->value = point;
      }
   }
   pthread_cond_broadcast(&dd->sync_cond);
   pthread_mutex_unlock(&dd->sync_lock);
   return fail(error);
}

static int
dsync_signal(struct util_sync_provider *p, const uint32_t *handles, uint32_t count)
{
   return dsync_timeline_signal(p, handles, NULL, count);
}

static int
dsync_query(struct util_sync_provider *p, uint32_t *handles, uint64_t *points, uint32_t count, uint32_t flags)
{
   struct darwin_device *dd = sync_to_dev(p);
   pthread_mutex_lock(&dd->sync_lock);
   int error = 0;
   for (uint32_t i = 0; i < count; i++) {
      struct dsync *s = dsync_get(dd, handles[i]);
      if (!s) {
         error = EINVAL;
         continue;
      }
      dsync_update(dd, s);
      points[i] = s->value;
   }
   pthread_mutex_unlock(&dd->sync_lock);
   return fail(error);
}

/* Moves the fence behind (src, src_point) to (dst, dst_point); point 0 is the binary payload. */
static int
dsync_transfer(struct util_sync_provider *p, uint32_t dst_handle, uint64_t dst_point, uint32_t src_handle,
               uint64_t src_point, uint32_t flags)
{
   struct darwin_device *dd = sync_to_dev(p);
   pthread_mutex_lock(&dd->sync_lock);
   struct dsync *src = dsync_get(dd, src_handle);
   struct dsync *dst = dsync_get(dd, dst_handle);
   if (!src || !dst) {
      pthread_mutex_unlock(&dd->sync_lock);
      return fail(EINVAL);
   }
   dsync_update(dd, src);
   bool signaled = false, pending = false;
   uint32_t ring = 0;
   uint64_t fence = 0;
   if (!src_point) {
      signaled = src->binary_signaled;
      pending = src->binary_pending;
      ring = src->ring;
      fence = src->fence;
   } else if (src->value >= src_point) {
      signaled = true;
   } else {
      for (uint32_t i = 0; i < src->pending_count; i++) {
         if (src->pending[i].point >= src_point) {
            pending = true;
            ring = src->pending[i].ring;
            fence = src->pending[i].fence;
            break;
         }
      }
   }
   pthread_mutex_unlock(&dd->sync_lock);

   if (signaled) {
      uint64_t point = dst_point;
      return dsync_timeline_signal(p, &dst_handle, &point, 1);
   }
   if (pending) {
      dsync_attach(dd, dst_handle, dst_point, ring, fence);
      return 0;
   }
   /* An unsubmitted source: DRM fails a transfer from a point without a fence unless asked to wait for it. */
   return fail(EINVAL);
}

static void
dsync_finalize(struct util_sync_provider *p)
{
   /* Owned by the device. */
}

static struct util_sync_provider *
dsync_clone(struct util_sync_provider *p)
{
   return p;
}

struct util_sync_provider *vdrm_darwin_get_sync(struct vdrm_device *vdev);

struct util_sync_provider *
vdrm_darwin_get_sync(struct vdrm_device *vdev)
{
   return vdev && vdev->funcs == &funcs ? &to_darwin_device(vdev)->sync : NULL;
}

/* ---- connect -------------------------------------------------------------------------------------------------- */

static uint64_t
get_param(struct darwin_device *dd, uint64_t param)
{
   const struct droidvm_virtgpu_getparam request = {param};
   struct droidvm_virtgpu_getparam_reply reply = {0};
   return vg_call(dd, DROIDVM_VIRTGPU_GETPARAM, &request, sizeof(request), &reply, sizeof(reply)) == KERN_SUCCESS
             ? reply.value
             : 0;
}

struct vdrm_device *vdrm_darwin_connect(uint32_t context_type);

struct vdrm_device *
vdrm_darwin_connect(uint32_t context_type)
{
   struct darwin_device *dd = calloc(1, sizeof(*dd));
   if (!dd)
      return NULL;
   struct vdrm_device *vdev = &dd->base;

   io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("IOAcceleratorES"));
   if (!service) {
      mesa_logi("vdrm_darwin: no IOAcceleratorES");
      free(dd);
      return NULL;
   }
   kern_return_t kr = IOServiceOpen(service, mach_task_self(), DROIDVM_VIRTGPU_OPEN_TYPE, &dd->conn);
   IOObjectRelease(service);
   if (kr != KERN_SUCCESS) {
      mesa_logi("vdrm_darwin: IOServiceOpen(0x%x) failed: 0x%x", DROIDVM_VIRTGPU_OPEN_TYPE, kr);
      free(dd);
      return NULL;
   }
   /* The tunnel's selector: the first that answers the probe record. */
   const uint32_t probe[2] = {TUNNEL_MAGIC, 0xffffffffu};
   for (dd->selector = 0; dd->selector < 256; dd->selector++)
      if (IOConnectCallStructMethod(dd->conn, dd->selector, probe, sizeof(probe), NULL, NULL) == KERN_SUCCESS)
         break;
   if (dd->selector == 256) {
      mesa_logi("vdrm_darwin: the user client has no virtgpu tunnel");
      goto fail;
   }

   struct virgl_renderer_capset_drm caps;
   memset(&caps, 0, sizeof(caps));
   const struct droidvm_virtgpu_get_caps get_caps = {VIRTGPU_DRM_CAPSET_DRM, 0};
   kr = vg_call(dd, DROIDVM_VIRTGPU_GET_CAPS, &get_caps, sizeof(get_caps), &caps, sizeof(caps));
   if (kr != KERN_SUCCESS) {
      mesa_logi("vdrm_darwin: GET_CAPS failed: 0x%x", kr);
      goto fail;
   }
   /* Another driver's context (drm2kgsl's msm): not ours, and not an error. */
   if (caps.context_type != context_type)
      goto fail;

   const struct droidvm_virtgpu_context_init init = {VIRTGPU_DRM_CAPSET_DRM, MAX_RINGS};
   struct droidvm_virtgpu_context_init_reply context = {0};
   kr = vg_call(dd, DROIDVM_VIRTGPU_CONTEXT_INIT, &init, sizeof(init), &context, sizeof(context));
   if (kr != KERN_SUCCESS) {
      mesa_logi("vdrm_darwin: CONTEXT_INIT failed: 0x%x", kr);
      goto fail;
   }

   /* The shmem: a host blob (blob id 0) where the host answers ccmds. */
   const struct droidvm_virtgpu_create_blob shmem = {DROIDVM_VIRTGPU_BLOB_MEM_HOST3D, DROIDVM_VIRTGPU_BLOB_FLAG_MAPPABLE,
                                                     SHMEM_SZ, 0, 0, 0};
   struct droidvm_virtgpu_create_blob_reply blob = {0};
   kr = vg_call(dd, DROIDVM_VIRTGPU_CREATE_BLOB, &shmem, sizeof(shmem), &blob, sizeof(blob));
   if (kr != KERN_SUCCESS) {
      mesa_logi("vdrm_darwin: shmem CREATE_BLOB failed: 0x%x", kr);
      goto fail;
   }
   dd->shmem_handle = blob.handle;
   const struct droidvm_virtgpu_handle h = {blob.handle, 0};
   struct droidvm_virtgpu_map_reply map = {0};
   kr = vg_call(dd, DROIDVM_VIRTGPU_MAP, &h, sizeof(h), &map, sizeof(map));
   if (kr != KERN_SUCCESS || !map.address || map.size < SHMEM_SZ) {
      mesa_logi("vdrm_darwin: shmem MAP failed: 0x%x", kr);
      goto fail;
   }
   vdev->shmem = (struct vdrm_shmem *)(uintptr_t)map.address;
   const uint32_t offset = vdev->shmem->rsp_mem_offset;
   if (offset >= SHMEM_SZ) {
      mesa_loge("vdrm_darwin: shmem response offset %u out of range", offset);
      goto fail;
   }
   vdev->rsp_mem_len = SHMEM_SZ - offset;
   vdev->rsp_mem = (uint8_t *)vdev->shmem + offset;

   vdev->caps = caps;
   vdev->funcs = &funcs;
   vdev->supports_cross_device = false;
   vdev->supports_guest_alloc = get_param(dd, DROIDVM_VIRTGPU_PARAM_CREATE_GUEST_HANDLE) != 0;

   pthread_mutex_init(&dd->sync_lock, NULL);
   pthread_cond_init(&dd->sync_cond, NULL);
   dd->sync = (struct util_sync_provider){
      .create = dsync_create,
      .destroy = dsync_destroy,
      .handle_to_fd = dsync_unsupported_fd,
      .fd_to_handle = dsync_unsupported_import,
      .import_sync_file = dsync_unsupported_sync_file,
      .export_sync_file = dsync_unsupported_fd,
      .wait = dsync_wait,
      .reset = dsync_reset,
      .signal = dsync_signal,
      .timeline_signal = dsync_timeline_signal,
      .timeline_wait = dsync_timeline_wait,
      .query = dsync_query,
      .transfer = dsync_transfer,
      .finalize = dsync_finalize,
      .clone = dsync_clone,
   };
   return vdev;

fail:
   IOServiceClose(dd->conn);
   free(dd);
   return NULL;
}
