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
#include <stdint.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>

enum { APPLE_SGX_BO_FIXED_VA = 1, SGX_IOCTL_CREATE, DRM_IOCTL_GEM_CLOSE,
       DRM_IOCTL_APPLE_SGX_GEM_CREATE };
struct drm_apple_sgx_gem_create { uint64_t size; uint32_t flags, handle, va, pad; };
struct drm_gem_close { uint32_t handle; };
struct sgx_device {
   int fd, cache_lock, bo_lock;
   uint32_t va_start, code_va_end, untiled_next;
   struct sgx_bo *cache;
   uint64_t cache_size;
};
struct sgx_bo {
   struct sgx_device *dev;
   uint32_t handle, va, size;
   bool busy;
   struct sgx_bo *next;
};
#define list_for_each_entry_safe(type, bo, head, link) \
   for (type *bo = *(head), *next; bo && (next = bo->next, true); bo = next)
#define list_del(link) unlink_bo(bo)
#define simple_mtx_lock(lock) assert((*lock)++ == 0)
#define simple_mtx_unlock(lock) assert(--(*lock) == 0)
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

static inline bool sgx_bo_idle(struct sgx_bo *bo)
{
   assert(dev.cache_lock);
   errno = ETIMEDOUT;
   return !bo->busy;
}

static inline void unlink_bo(struct sgx_bo *bo)
{
   struct sgx_bo **p = &dev.cache;
   while (*p != bo)
      p = &(*p)->next;
   *p = bo->next;
}

static inline void close_bo(struct sgx_bo *bo)
{
   assert(dev.cache_lock && !bo->busy);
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
   struct sgx_bo last = {.handle = 8, .size = 4096};
   struct sgx_bo second = {.handle = 4, .size = 4096, .next = &last};
   struct sgx_bo busy = {.handle = 2, .size = 8192, .busy = true};
   struct sgx_bo first = {.handle = 1, .size = 4096, .next = &busy};
   busy.next = cache == THREE_IDLE ? &second : NULL;
   dev.cache = cache == BUSY_ONLY ? &busy : &first;
   dev.cache_size = 0;
   for (struct sgx_bo *it = dev.cache; it; it = it->next)
      dev.cache_size += it->size;
   request_flags = placement == FIXED ? APPLE_SGX_BO_FIXED_VA : 0;
   request_va = placement == FIXED ? FIXED_VA : 0;
   errors[0] = error;
   errors[1] = retry_error;
   calls = closed = sgx_ioctls[SGX_IOCTL_CREATE] = 0;

   struct sgx_bo *bo = sgx_bo_create(&dev, 8192, request_flags, request_va);
   assert(closed == expect_closed);
   assert(calls == (closed ? 2u : 1u) && calls == sgx_ioctls[SGX_IOCTL_CREATE]);
   assert(dev.cache == (cache == BUSY_ONLY || closed ? &busy : &first));
   if (cache == THREE_IDLE)
      assert(busy.next == (closed ? &last : &second));
   else
      assert(!busy.next);
   uint64_t remaining = 0;
   for (struct sgx_bo *it = dev.cache; it; it = it->next)
      remaining += it->size;
   assert(dev.cache_size == remaining);
   assert(!dev.cache_lock && !dev.bo_lock);
   int expected_error = closed ? retry_error : error;
   if (expected_error)
      assert(!bo && errno == expected_error);
   else
      assert(bo && bo->handle == 12 && bo->va == (placement == FIXED ? FIXED_VA : AUTO_VA));
   free(bo);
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
