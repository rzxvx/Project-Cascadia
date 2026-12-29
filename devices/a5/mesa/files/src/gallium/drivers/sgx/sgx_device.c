/*
 * Copyright 2026 Project Cascadia
 * SPDX-License-Identifier: MIT
 */
#include "sgx_device.h"

#include <dlfcn.h>

#include <errno.h>
#include <linux/sync_file.h>
#include <sys/ioctl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <xf86drm.h>

#include "drm-uapi/apple_sgx_drm.h"
#include "util/hash_table.h"
#include "util/log.h"
#include "util/macros.h"
#include "util/os_time.h"
#include "util/u_math.h"
#include "util/u_memory.h"

#if defined(__arm__)
#include <arm_neon.h>
#endif

uint64_t
sgx_device_param(struct sgx_device *dev, uint32_t param)
{
   struct drm_apple_sgx_get_param p = { .param = param };

   if (drmIoctl(dev->fd, DRM_IOCTL_APPLE_SGX_GET_PARAM, &p))
      return 0;
   return p.value;
}

bool
sgx_device_init(struct sgx_device *dev, int fd)
{
   dev->fd = fd;
   /* 2: GEM_INFO, for buffers that come as dma-bufs; 3: the kernel's
    * parameter buffer, the TA's heap */
   dev->uapi = sgx_device_param(dev, APPLE_SGX_PARAM_UAPI_VERSION);
   if (dev->uapi < 1 || dev->uapi > 3) {
      mesa_loge("sgx: the kernel's render node interface is version %u, not 1 to 3",
                dev->uapi);
      return false;
   }
   dev->bo_flags = sgx_device_param(dev, APPLE_SGX_PARAM_BO_FLAGS);
   dev->core_id = sgx_device_param(dev, APPLE_SGX_PARAM_CORE_ID);
   dev->core_rev = sgx_device_param(dev, APPLE_SGX_PARAM_CORE_REVISION);
   dev->num_cores = sgx_device_param(dev, APPLE_SGX_PARAM_NUM_CORES);
   dev->va_start = sgx_device_param(dev, APPLE_SGX_PARAM_VA_START);
   dev->va_end = sgx_device_param(dev, APPLE_SGX_PARAM_VA_END);
   dev->code_base = sgx_device_param(dev, APPLE_SGX_PARAM_CODE_BASE);
   dev->code_va_start = sgx_device_param(dev, APPLE_SGX_PARAM_CODE_VA_START);
   dev->code_va_end = sgx_device_param(dev, APPLE_SGX_PARAM_CODE_VA_END);
   dev->fb_va = sgx_device_param(dev, APPLE_SGX_PARAM_FB_VA);
   dev->fb_width = sgx_device_param(dev, APPLE_SGX_PARAM_FB_WIDTH);
   dev->fb_height = sgx_device_param(dev, APPLE_SGX_PARAM_FB_HEIGHT);
   dev->fb_stride = sgx_device_param(dev, APPLE_SGX_PARAM_FB_STRIDE);
   dev->untiled_next = UINT32_MAX;
   simple_mtx_init(&dev->bo_lock, mtx_plain);
   simple_mtx_init(&dev->cache_lock, mtx_plain);
   list_inithead(&dev->cache);
   dev->reclaim_next = NULL;
   if (!(dev->bos = _mesa_hash_table_u64_create(NULL)))
      return false;
   if (!sgx_device_param(dev, APPLE_SGX_PARAM_UKERNEL_UP))
      mesa_logw("sgx: the GPU's microkernel is not running (dmesg | grep apple-sgx)");
   return true;
}

static void close_bo(struct sgx_bo *bo);

void
sgx_device_fini(struct sgx_device *dev)
{
   list_for_each_entry_safe(struct sgx_bo, bo, &dev->cache, cache_link)
      close_bo(bo);
   _mesa_hash_table_u64_destroy(dev->bos);
   simple_mtx_destroy(&dev->cache_lock);
   simple_mtx_destroy(&dev->bo_lock);
}

/* SGX_NOCC=1: every buffer mapped for the GPU without the cache-consistent
 * bit -- the CPU writes them write-combined, past any cache, and a GPU read
 * that goes through one could see an older line (mesa/frame-bisect tries
 * it) */
static uint32_t
extra_bo_flags(void)
{
   static int flags = -1;

   if (flags < 0)
      flags = getenv("SGX_NOCC") && atoi(getenv("SGX_NOCC")) ?
              APPLE_SGX_BO_NOT_CACHE_CONSISTENT : 0;
   return flags;
}

/* The BIF's first tiled window (the kernel's apple_sgx.h): what the GPU
 * writes from here up the CPU reads back scrambled, in 256-byte x 16-line
 * tiles.  Kernels before 2026-10-04 gave out addresses from its top down
 * (docs/research/p105-mesa.md, M13a); a buffer put there is made again
 * below it, at an address of our own -- next fit, from where the last one
 * went. */
#define SGX_TILED_VA_START 0xe0000000u

static struct sgx_bo *
bo_create(struct sgx_device *dev, uint32_t size, uint32_t flags, uint32_t va,
          bool reclaim);

static struct sgx_bo *
untiled_bo(struct sgx_device *dev, uint32_t size, uint32_t flags, bool reclaim)
{
   uint32_t step = size >= 0x10000 ? 0x10000 : 0x1000;
   uint32_t top = (SGX_TILED_VA_START - align(size, 0x1000) - 0x1000) & ~(step - 1);
   uint32_t bottom = MAX2(dev->va_start, dev->code_va_end);
   uint32_t va = MIN2(dev->untiled_next, top) & ~(step - 1);

   for (unsigned wrapped = 0; wrapped < 2; wrapped++, va = top) {
      for (; va >= bottom && va <= top; va -= step) {
         struct sgx_bo *bo = bo_create(dev, size, flags | APPLE_SGX_BO_FIXED_VA, va, reclaim);

         if (bo) {
            dev->untiled_next = va - 0x1000;
            return bo;
         }
         if (errno != EEXIST)
            return NULL;
      }
   }
   mesa_loge("sgx: no room for %u bytes below the tiled window", size);
   return NULL;
}

/* All removals from a live cache go through here under cache_lock. A
 * lookup or trim can take the next buffer between reclaim batches. */
static void
cache_remove(struct sgx_device *dev, struct sgx_bo *bo)
{
   if (dev->reclaim_next == &bo->cache_link)
      dev->reclaim_next = bo->cache_link.next;
   list_del(&bo->cache_link);
   dev->cache_size -= bo->size;
}

/* A single render can return many buffers with the same fence. Remember
 * only a busy result, and only within this batch. A signalled result is
 * always checked for each buffer before releasing it. */
static bool
bo_idle(struct sgx_bo *bo, struct sgx_fence **busy)
{
   simple_mtx_lock(&bo->dev->bo_lock);
   if (*busy && *busy == bo->busy) {
      simple_mtx_unlock(&bo->dev->bo_lock);
      return false;
   }
   sgx_fence_reference(busy, bo->busy);
   simple_mtx_unlock(&bo->dev->bo_lock);
   if (*busy && !sgx_fence_wait(*busy, 0))
      return false;
   sgx_fence_reference(busy, NULL);
   return true;
}

/* On ENOMEM scan oldest first, sharing the cache with ordinary lookups
 * between batches. Only one walk per device. Bound it even if other
 * threads keep returning buffers. Each buffer occupies at least a page. */
static bool
cache_reclaim_idle(struct sgx_device *dev, uint32_t size)
{
   struct sgx_bo *drop[64];
   uint64_t freed = 0;

   simple_mtx_lock(&dev->cache_lock);
   if (dev->reclaim_next) {
      simple_mtx_unlock(&dev->cache_lock);
      return false;
   }
   dev->reclaim_next = dev->cache.next;
   unsigned left = dev->cache_size / 4096;
   for (;;) {
      struct sgx_fence *busy = NULL;
      unsigned count = 0;

      for (unsigned i = 0; i < ARRAY_SIZE(drop) && left &&
           dev->reclaim_next != &dev->cache && freed < size; i++, left--) {
         struct sgx_bo *bo = list_entry(dev->reclaim_next, struct sgx_bo, cache_link);

         dev->reclaim_next = bo->cache_link.next;
         if (!bo_idle(bo, &busy))
            continue;
         cache_remove(dev, bo);
         freed += bo->size;
         drop[count++] = bo;
      }
      bool done = !left || dev->reclaim_next == &dev->cache || freed >= size;
      simple_mtx_unlock(&dev->cache_lock);

      sgx_fence_reference(&busy, NULL);
      /* The removed buffers are ours alone. Keep unmap and GEM_CLOSE
       * out of the critical section. */
      for (unsigned i = 0; i < count; i++)
         close_bo(drop[i]);

      simple_mtx_lock(&dev->cache_lock);
      if (done)
         break;
   }
   dev->reclaim_next = NULL;
   simple_mtx_unlock(&dev->cache_lock);
   return freed != 0;
}

struct sgx_bo *
sgx_bo_create(struct sgx_device *dev, uint32_t size, uint32_t flags, uint32_t va)
{
   return bo_create(dev, size, flags, va, true);
}

static struct sgx_bo *
bo_create(struct sgx_device *dev, uint32_t size, uint32_t flags, uint32_t va,
          bool reclaim)
{
   struct drm_apple_sgx_gem_create c;
   struct sgx_bo *bo;

   for (unsigned attempt = 0; ; attempt++) {
      c = (struct drm_apple_sgx_gem_create){
         .size = size, .flags = flags | extra_bo_flags(), .va = va,
      };
      sgx_ioctls[SGX_IOCTL_CREATE]++;
      if (!drmIoctl(dev->fd, DRM_IOCTL_APPLE_SGX_GEM_CREATE, &c))
         break;

      int err = errno;
      if (reclaim && !attempt && err == ENOMEM && cache_reclaim_idle(dev, size))
         continue;
      /* A fixed address that is taken (EEXIST) is the caller's to report. */
      if (err != EEXIST && (reclaim || err != ENOMEM))
         mesa_loge("sgx: GEM_CREATE %u bytes: %s", size, strerror(err));
      errno = err;
      return NULL;
   }
   if (!(flags & APPLE_SGX_BO_FIXED_VA) && c.va + size > SGX_TILED_VA_START) {
      struct drm_gem_close cl = { .handle = c.handle };

      drmIoctl(dev->fd, DRM_IOCTL_GEM_CLOSE, &cl);
      return untiled_bo(dev, size, flags, reclaim);
   }
   bo = CALLOC_STRUCT(sgx_bo);
   if (!bo) {
      struct drm_gem_close cl = { .handle = c.handle };

      drmIoctl(dev->fd, DRM_IOCTL_GEM_CLOSE, &cl);
      return NULL;
   }
   bo->dev = dev;
   bo->handle = c.handle;
   bo->va = c.va;
   bo->size = (size + 0xfff) & ~0xfffu;
   simple_mtx_lock(&dev->bo_lock);
   _mesa_hash_table_u64_insert(dev->bos, bo->handle, bo);
   simple_mtx_unlock(&dev->bo_lock);
   return bo;
}

struct sgx_bo *
sgx_bo_import(struct sgx_device *dev, uint32_t handle)
{
   struct drm_apple_sgx_gem_info info = { .handle = handle };
   struct sgx_bo *bo;

   simple_mtx_lock(&dev->bo_lock);
   if ((bo = _mesa_hash_table_u64_search(dev->bos, handle))) {
      bo->refs++;
      simple_mtx_unlock(&dev->bo_lock);
      return bo;
   }
   if (dev->uapi < 2 || drmIoctl(dev->fd, DRM_IOCTL_APPLE_SGX_GEM_INFO, &info) ||
       !(bo = CALLOC_STRUCT(sgx_bo))) {
      struct drm_gem_close cl = { .handle = handle };

      simple_mtx_unlock(&dev->bo_lock);
      mesa_logw_once("sgx: a buffer from elsewhere (a dma-buf) cannot be used%s",
                     dev->uapi < 2 ? ": the kernel has no GEM_INFO (before 2026-10-08)" : "");
      drmIoctl(dev->fd, DRM_IOCTL_GEM_CLOSE, &cl);
      return NULL;
   }
   bo->dev = dev;
   bo->handle = handle;
   bo->va = info.va;
   bo->size = info.size;
   _mesa_hash_table_u64_insert(dev->bos, handle, bo);
   simple_mtx_unlock(&dev->bo_lock);
   return bo;
}

void *
sgx_bo_map(struct sgx_bo *bo)
{
   struct drm_apple_sgx_gem_mmap_offset m = { .handle = bo->handle };
   void *p;

   if (bo->map)
      return bo->map;
   sgx_ioctls[SGX_IOCTL_MMAP]++;
   if (drmIoctl(bo->dev->fd, DRM_IOCTL_APPLE_SGX_GEM_MMAP_OFFSET, &m))
      return NULL;
   p = mmap(NULL, bo->size, PROT_READ | PROT_WRITE, MAP_SHARED, bo->dev->fd,
            (off_t)m.offset);
   if (p == MAP_FAILED)
      return NULL;
   bo->map = p;
   return p;
}

static void
close_bo(struct sgx_bo *bo)
{
   struct drm_gem_close cl = { .handle = bo->handle };

   simple_mtx_lock(&bo->dev->bo_lock);
   _mesa_hash_table_u64_remove(bo->dev->bos, bo->handle);
   simple_mtx_unlock(&bo->dev->bo_lock);
   if (bo->map)
      munmap(bo->map, bo->size);
   sgx_fence_reference(&bo->busy, NULL);
   drmIoctl(bo->dev->fd, DRM_IOCTL_GEM_CLOSE, &cl);
   FREE(bo);
}

/* The cache (M26): what it keeps all told, and for how long */
#define CACHE_MAX_BYTES (32u << 20)
#define CACHE_MAX_AGE_NS (2ll * 1000 * 1000 * 1000)

/* the cache's buffers kept too long, or past its size, closed (under
 * cache_lock) */
static void
cache_trim(struct sgx_device *dev, int64_t now)
{
   list_for_each_entry_safe(struct sgx_bo, bo, &dev->cache, cache_link) {
      if (dev->cache_size <= CACHE_MAX_BYTES && now - bo->freed < CACHE_MAX_AGE_NS)
         break;
      cache_remove(dev, bo);
      close_bo(bo);
   }
}

void
sgx_bo_destroy(struct sgx_bo *bo)
{
   if (!bo)
      return;
   simple_mtx_lock(&bo->dev->bo_lock);
   if (bo->refs) {
      bo->refs--;
      simple_mtx_unlock(&bo->dev->bo_lock);
      return;
   }
   simple_mtx_unlock(&bo->dev->bo_lock);
   if (bo->cached) {
      struct sgx_device *dev = bo->dev;

      simple_mtx_lock(&dev->cache_lock);
      bo->freed = os_time_get_nano();
      bo->batch_ctx = NULL;
      list_addtail(&bo->cache_link, &dev->cache);
      dev->cache_size += bo->size;
      cache_trim(dev, bo->freed);
      simple_mtx_unlock(&dev->cache_lock);
      return;
   }
   close_bo(bo);
}

void
sgx_bo_set_busy(struct sgx_bo *bo, struct sgx_fence *done)
{
   simple_mtx_lock(&bo->dev->bo_lock);
   sgx_fence_reference(&bo->busy, done);
   simple_mtx_unlock(&bo->dev->bo_lock);
}

bool
sgx_bo_idle(struct sgx_bo *bo)
{
   struct sgx_fence *busy = NULL;
   bool idle = bo_idle(bo, &busy);

   sgx_fence_reference(&busy, NULL);
   return idle;
}

void
sgx_bo_ref(struct sgx_bo *bo)
{
   simple_mtx_lock(&bo->dev->bo_lock);
   bo->refs++;
   simple_mtx_unlock(&bo->dev->bo_lock);
}

/* sizes in classes, an eighth of the next power of two apart (whole pages
 * up to 64 KiB): what a cached buffer of one class can be used for again */
static uint32_t
cache_class(uint32_t size)
{
   size = align(MAX2(size, 1), 4096);
   return size <= 0x10000 ? util_next_power_of_two(size) :
                            align(size, util_next_power_of_two(size) / 8);
}

static struct sgx_bo *
bo_cache_get(struct sgx_device *dev, uint32_t size, bool reclaim)
{
   struct sgx_bo *found = NULL;
   unsigned tries = 0;

   size = cache_class(size);
   simple_mtx_lock(&dev->cache_lock);
   cache_trim(dev, os_time_get_nano());
   /* the oldest of the size first: the likeliest to be idle (two looked
    * at, an ioctl each) */
   list_for_each_entry(struct sgx_bo, bo, &dev->cache, cache_link) {
      if (bo->size != size)
         continue;
      if (sgx_bo_idle(bo)) {
         found = bo;
         cache_remove(dev, bo);
         break;
      }
      if (++tries == 2)
         break;
   }
   simple_mtx_unlock(&dev->cache_lock);
   if (found)
      return found;
   if (!(found = bo_create(dev, size, 0, 0, reclaim)))
      return NULL;
   if (!sgx_bo_map(found)) {
      sgx_bo_destroy(found);
      return NULL;
   }
   found->cached = true;
   return found;
}

struct sgx_bo *
sgx_bo_cache_get(struct sgx_device *dev, uint32_t size)
{
   return bo_cache_get(dev, size, true);
}

struct sgx_bo *
sgx_bo_cache_try_texture(struct sgx_device *dev, uint32_t size)
{
   /* sgx_resource_create tries the exact size next. Save reclamation for
    * that request, which can fit even when the rounded class did not. */
   return bo_cache_get(dev, size, false);
}

bool
sgx_bo_wait(struct sgx_bo *bo, int64_t timeout_ns)
{
   struct drm_apple_sgx_gem_wait w = {
      .handle = bo->handle,
      .timeout_ns = timeout_ns < 0 ? INT64_MAX :
                    timeout_ns ? os_time_get_absolute_timeout(timeout_ns) : 0,
   };

   sgx_ioctls[SGX_IOCTL_WAIT]++;
   return !drmIoctl(bo->dev->fd, DRM_IOCTL_APPLE_SGX_GEM_WAIT, &w);
}

struct sgx_fence *
sgx_fence_create(struct sgx_device *dev, bool signalled)
{
   struct sgx_fence *f = CALLOC_STRUCT(sgx_fence);

   if (!f)
      return NULL;
   if (drmSyncobjCreate(dev->fd, signalled ? DRM_SYNCOBJ_CREATE_SIGNALED : 0,
                        &f->syncobj)) {
      FREE(f);
      return NULL;
   }
   pipe_reference_init(&f->reference, 1);
   f->dev = dev;
   return f;
}

void
sgx_fence_reference(struct sgx_fence **ptr, struct sgx_fence *f)
{
   struct sgx_fence *old = *ptr;

   if (pipe_reference(old ? &old->reference : NULL, f ? &f->reference : NULL)) {
      drmSyncobjDestroy(old->dev->fd, old->syncobj);
      FREE(old);
   }
   *ptr = f;
}

/* the time spent waiting for fences, all told, and the ioctls by kind
 * (SGX_DEBUG=fps) */
int64_t sgx_fence_waited;
unsigned sgx_ioctls[SGX_IOCTL_KINDS];
unsigned sgx_stat_same, sgx_stat_verts, sgx_stat_tex_changes, sgx_stat_merged;
uint64_t sgx_stat_up[SGX_UP_KINDS];
int64_t sgx_stat_up_ns;
int64_t sgx_submit_ns;
uint64_t sgx_submit_handles;

uint64_t
sgx_fence_signal_time(struct sgx_fence *f)
{
   struct sync_fence_info fi[4] = { 0 };
   struct sync_file_info info = {
      .num_fences = 4,
      .sync_fence_info = (uint64_t)(uintptr_t)fi,
   };
   uint64_t t = 0;
   int fd = -1;

   if (!f || drmSyncobjExportSyncFile(f->dev->fd, f->syncobj, &fd))
      return 0;
   if (!ioctl(fd, SYNC_IOC_FILE_INFO, &info) && info.status == 1)
      for (unsigned i = 0; i < MIN2(info.num_fences, 4); i++)
         t = MAX2(t, fi[i].timestamp_ns);
   close(fd);
   return t;
}

bool
sgx_fence_wait(struct sgx_fence *f, uint64_t timeout_ns)
{
   static int trace = -1;
   int64_t abs = timeout_ns == OS_TIMEOUT_INFINITE ? INT64_MAX :
                 os_time_get_absolute_timeout(timeout_ns), t0 = os_time_get_nano();
   bool done = !drmSyncobjWait(f->dev->fd, &f->syncobj, 1, abs,
                               DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT, NULL);

   sgx_fence_waited += os_time_get_nano() - t0;
   /* SGX_TRACE_WAITS: who waited a millisecond or more */
   if (trace < 0)
      trace = getenv("SGX_TRACE_WAITS") != NULL;
   if (trace && os_time_get_nano() - t0 > 1000000) {
      Dl_info di;
      void *ra = __builtin_return_address(0);

      if (dladdr(ra, &di))
         mesa_logi("sgx: waited %.1f ms for a fence, from %s+0x%lx", (os_time_get_nano() - t0) / 1e6,
                   di.dli_sname ? di.dli_sname : "?", (unsigned long)((char *)ra - (char *)di.dli_fbase));
   }
   return done;
}

/* SGX_CC: SGXMKIF_CC_* for every kick, on top of the MMU invalidation the
 * kernel adds after mapping changes -- 8 (INVAL_DATA) has the microkernel
 * drop the GPU's data caches, which know addresses, not buffers
 * (mesa/frame-bisect tries it) */
static uint32_t
submit_cache_control(void)
{
   static int cc = -1;

   if (cc < 0)
      cc = getenv("SGX_CC") ? strtoul(getenv("SGX_CC"), NULL, 0) & 0xff : 0;
   return cc;
}

int
sgx_submit(struct sgx_device *dev, const uint32_t *cmd, uint32_t pb_va,
           uint32_t details_handle, uint32_t details_offset,
           const uint32_t *handles, unsigned count, struct sgx_fence *done)
{
   struct drm_apple_sgx_submit s = {
      .cache_control = submit_cache_control(),
      .cmd = (uintptr_t)cmd,
      .cmd_size = cmd[0],
      .pb_va = pb_va,
      .details_handle = details_handle,
      .details_offset = details_offset,
      .bo_handles = (uintptr_t)handles,
      .bo_handle_count = count,
      .out_sync = done ? done->syncobj : 0,
      .in_syncs = (uintptr_t)dev->wait_syncs,
      .in_sync_count = dev->nwait_syncs,
   };
   int ret = 0;

   sgx_ioctls[SGX_IOCTL_SUBMIT]++;
   int64_t t0 = os_time_get_nano();
   int r = drmIoctl(dev->fd, DRM_IOCTL_APPLE_SGX_SUBMIT, &s);

   sgx_submit_ns += os_time_get_nano() - t0;
   sgx_submit_handles += count;
   if (r) {
      mesa_loge("sgx: SUBMIT: %s", strerror(errno));
      ret = -errno;
   }
   for (unsigned i = 0; i < dev->nwait_syncs; i++)
      drmSyncobjDestroy(dev->fd, dev->wait_syncs[i]);
   dev->nwait_syncs = 0;
   return ret;
}

#if defined(__arm__)
__attribute__((target("fpu=neon"))) void
sgx_copy(void *dst, const void *src, size_t n)
{
   uint8_t *d = dst;
   const uint8_t *s = src;

   for (; n >= 64; n -= 64, d += 64, s += 64) {
      __builtin_prefetch(s + 128);
      __builtin_prefetch(s + 160);
      vst1q_u8_x4(d, vld1q_u8_x4(s));
   }
   memcpy(d, s, n);
}
#else
void
sgx_copy(void *dst, const void *src, size_t n)
{
   memcpy(dst, src, n);
}
#endif

void
sgx_trace_mark(const char *what)
{
   static int on = -1;
   static int64_t last;
   int64_t now;

   if (on < 0)
      on = getenv("SGX_TRACE") && atoi(getenv("SGX_TRACE"));
   if (!on)
      return;
   now = os_time_get_nano();
   mesa_logi("sgx: mark %8.3f (+%7.3f ms) %s", (now / 1000000) % 100000 / 1000.0,
             last ? (now - last) / 1e6 : 0.0, what);
   last = now;
}

int
sgx_fence_export(struct sgx_fence *f)
{
   int fd = -1;

   if (drmSyncobjExportSyncFile(f->dev->fd, f->syncobj, &fd))
      return -1;
   return fd;
}

struct sgx_fence *
sgx_fence_import(struct sgx_device *dev, int fd)
{
   struct sgx_fence *f = sgx_fence_create(dev, false);

   if (f && drmSyncobjImportSyncFile(dev->fd, f->syncobj, fd))
      sgx_fence_reference(&f, NULL);
   return f;
}
