#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Exercise the SGX allocation failure path with a host compiler and fake DRM."""
from pathlib import Path
import subprocess
import tempfile
import unittest

SGX = Path(__file__).resolve().parents[1] / 'mesa/files/src/gallium/drivers/sgx'

STUBS = r'''
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>

enum { APPLE_SGX_BO_FIXED_VA = 1, SGX_IOCTL_CREATE, DRM_IOCTL_GEM_CLOSE,
       DRM_IOCTL_APPLE_SGX_GEM_CREATE };
struct drm_apple_sgx_gem_create { uint64_t size; uint32_t flags, handle, va, pad; };
struct drm_gem_close { uint32_t handle; };
struct sgx_fence { unsigned refs; };
struct list_head { struct list_head *prev, *next; };
struct sgx_device {
   int fd, cache_lock, bo_lock;
   uint32_t va_start, code_va_end, untiled_next;
   struct list_head cache, *reclaim_next;
   uint64_t cache_size;
};
struct sgx_bo {
   struct sgx_device *dev;
   uint32_t handle, va, size;
   struct sgx_fence *busy;
   struct list_head cache_link;
};
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define list_entry(link, type, field) ((type *)((char *)(link) - offsetof(type, field)))
#define simple_mtx_lock(lock) assert((*lock)++ == 0)
#define simple_mtx_unlock(lock) unlock(lock)
#define _mesa_hash_table_u64_insert(table, handle, bo) assert((bo)->dev->bo_lock)
#define CALLOC_STRUCT(t) calloc(1, sizeof(struct t))
#define MAX2(a,b) ((a)>(b)?(a):(b))
#define MIN2(a,b) ((a)<(b)?(a):(b))
#define align(x,a) (((x)+(a)-1)&~((a)-1))
#define mesa_loge(...) ((void)0)
#define extra_bo_flags() 8
#define FIXED_VA 0xc0000000u
#define AUTO_VA 0xa8000000u

static struct sgx_device dev;
static unsigned sgx_ioctls[SGX_IOCTL_CREATE+1], calls, closed;
static int errors[2];
static uint32_t request_flags, request_va;

static unsigned polls, batch, peak;
static struct sgx_bo *take;

static void list_del(struct list_head *n)
{
   n->prev->next = n->next;
   n->next->prev = n->prev;
   n->prev = n->next = NULL;
}

static void append(struct sgx_bo *bo)
{
   struct list_head *n = &bo->cache_link;
   bo->dev = &dev;
   n->prev = dev.cache.prev;
   n->next = &dev.cache;
   n->prev->next = dev.cache.prev = n;
   dev.cache_size += bo->size;
}

static void cache_remove(struct sgx_device *, struct sgx_bo *);

static void unlock(int *lock)
{
   assert(--(*lock) == 0);
   if (lock == &dev.cache_lock) {
      peak = MAX2(peak, batch);
      batch = 0;
      if (take && dev.reclaim_next == &take->cache_link) {
         /* Model a cache hit on the very next buffer between batches. */
         dev.cache_lock++;
         cache_remove(&dev, take);
         dev.cache_lock--;
         take = NULL;
      }
   }
}

static void sgx_fence_reference(struct sgx_fence **ptr, struct sgx_fence *f)
{
   if (f)
      f->refs++;
   if (*ptr)
      assert((*ptr)->refs--);
   *ptr = f;
}

static bool sgx_fence_wait(struct sgx_fence *f, uint64_t timeout)
{
   assert(f && f->refs && dev.cache_lock && !dev.bo_lock && !timeout);
   polls++;
   batch++;
   errno = ETIMEDOUT;
   return false;
}

static void close_bo(struct sgx_bo *bo)
{
   assert(!dev.cache_lock && !dev.bo_lock && !bo->busy);
   assert(!(closed & bo->handle));
   closed |= bo->handle;
}

static int drmIoctl(int fd, int cmd, void *p)
{
   struct drm_apple_sgx_gem_create *c = p;
   assert(!fd && !dev.cache_lock && !dev.bo_lock);
   assert(cmd == DRM_IOCTL_APPLE_SGX_GEM_CREATE && calls < 2);
   assert(c->size == 8192 && !c->handle && !c->pad);
   assert(c->flags == (request_flags | extra_bo_flags()) && c->va == request_va);
   if (calls)
      assert(closed);
   if ((errno = errors[calls++])) {
      /* A failed ioctl may overwrite its arguments. */
      memset(c, 0xff, sizeof(*c));
      return -1;
   }
   c->handle = 12;
   if (!(c->flags & APPLE_SGX_BO_FIXED_VA))
      c->va = AUTO_VA;
   return 0;
}

struct sgx_bo *sgx_bo_create(struct sgx_device *, uint32_t, uint32_t, uint32_t);
'''

CASES = r'''
enum cache_state { BUSY_ONLY, ONE_IDLE, THREE_IDLE };
enum placement { AUTOMATIC, FIXED };

static void check(int error, int retry_error, enum cache_state cache,
                  enum placement placement, unsigned expect_closed)
{
   /* Each handle is one bit in the expected set of closed buffers. */
   struct sgx_fence fence = {0};
   struct sgx_bo last = {.handle = 8, .size = 4096};
   struct sgx_bo second = {.handle = 4, .size = 4096};
   struct sgx_bo busy = {.handle = 2, .size = 8192, .busy = &fence};
   struct sgx_bo first = {.handle = 1, .size = 4096};
   dev.cache.next = dev.cache.prev = &dev.cache;
   dev.cache_size = 0;
   if (cache != BUSY_ONLY)
      append(&first);
   append(&busy);
   if (cache == THREE_IDLE) {
      append(&second);
      append(&last);
   }
   request_flags = placement == FIXED ? APPLE_SGX_BO_FIXED_VA : 0;
   request_va = placement == FIXED ? FIXED_VA : 0;
   errors[0] = error;
   errors[1] = retry_error;
   calls = closed = sgx_ioctls[SGX_IOCTL_CREATE] = 0;

   struct sgx_bo *bo = sgx_bo_create(&dev, 8192, request_flags, request_va);
   assert(closed == expect_closed);
   assert(calls == (closed ? 2u : 1u) && calls == sgx_ioctls[SGX_IOCTL_CREATE]);
   assert(dev.cache.next == (cache == BUSY_ONLY || closed ?
                             &busy.cache_link : &first.cache_link));
   if (cache == THREE_IDLE)
      assert(busy.cache_link.next == (closed ? &last.cache_link : &second.cache_link));
   else
      assert(busy.cache_link.next == &dev.cache);
   uint64_t remaining = 0;
   for (struct list_head *n = dev.cache.next; n != &dev.cache; n = n->next)
      remaining += list_entry(n, struct sgx_bo, cache_link)->size;
   assert(dev.cache_size == remaining && !dev.reclaim_next && !fence.refs);
   assert(!dev.cache_lock && !dev.bo_lock);
   int expected_error = closed ? retry_error : error;
   if (expected_error)
      assert(!bo && errno == expected_error);
   else
      assert(bo && bo->handle == 12 && bo->va == (placement == FIXED ? FIXED_VA : AUTO_VA));
   free(bo);
}

static void batches(bool shared)
{
   struct sgx_fence fences[128] = {0};
   struct sgx_bo buffers[128] = {0};
   struct sgx_bo next = {.handle = 1, .size = 4096};
   struct sgx_bo tail = {.handle = 2, .size = 8192};
   dev.cache.next = dev.cache.prev = &dev.cache;
   dev.cache_size = 0;
   polls = peak = closed = 0;
   for (unsigned i = 0; i < ARRAY_SIZE(buffers); i++) {
      if (i == 64)
         append(&next);
      buffers[i].size = 4096;
      buffers[i].busy = &fences[shared ? 0 : i];
      append(&buffers[i]);
   }
   append(&tail);
   take = &next;
   assert(cache_reclaim_idle(&dev, 8192));
   assert(!take && closed == 2 && !dev.reclaim_next);
   assert(dev.cache_size == 128 * 4096);
   assert(peak == (shared ? 1u : 64u) && polls == 2 * peak);
   for (unsigned i = 0; i < ARRAY_SIZE(fences); i++)
      assert(!fences[i].refs);
}

int main(void)
{
   check(0, 0, THREE_IDLE, FIXED, 0);
   check(EEXIST, 0, THREE_IDLE, FIXED, 0);
   check(EINVAL, 0, THREE_IDLE, FIXED, 0);
   check(ENOMEM, 0, BUSY_ONLY, FIXED, 0);
   check(ENOMEM, 0, THREE_IDLE, FIXED, 1 | 4);
   check(ENOMEM, ENOMEM, THREE_IDLE, FIXED, 1 | 4);
   check(ENOMEM, EEXIST, THREE_IDLE, FIXED, 1 | 4);
   /* Even 4 KiB could make room for an 8 KiB request. */
   check(ENOMEM, 0, ONE_IDLE, FIXED, 1);
   /* An ordinary allocation must use the address returned by the kernel. */
   check(ENOMEM, 0, THREE_IDLE, AUTOMATIC, 1 | 4);
   dev.cache.next = dev.cache.prev = &dev.cache;
   dev.cache_size = 0;
   struct sgx_bo spare = {.handle = 1, .size = 8192};
   append(&spare);
   /* The speculative size class must leave eviction to the exact request. */
   calls = closed = 0;
   assert(!bo_create(&dev, 8192, 0, 0, false) && errno == ENOMEM && !closed);
   batches(false);
   batches(true);
   return 0;
}
'''


def source():
    text = (SGX / 'sgx_device.c').read_text()
    return STUBS + text[text.index('#define SGX_TILED_VA_START'):
                        text.index('struct sgx_bo *\nsgx_bo_import(')] + CASES


class Reclaim(unittest.TestCase):
    def test_create(self):
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / 'reclaim'
            subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror',
                            '-x', 'c', '-', '-o', exe], check=True, text=True, input=source())
            subprocess.run([exe], check=True)


if __name__ == '__main__':
    unittest.main()
