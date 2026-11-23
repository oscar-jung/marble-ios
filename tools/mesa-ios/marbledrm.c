/*
 * marbledrm: the part of libdrm and of the msm DRM uAPI that Mesa's freedreno
 * (src/freedreno/drm/msm, gallium freedreno) uses, implemented on iOS over
 * the marble kernel GPU service (MarbleAccelerator user client 'marb',
 * docs/gpu-plan.md G5 R1/R2).
 *
 * The "device" is reported as msm 1.4: softpin submits (BO list + cmd
 * buffers addressed by BO index/offset), submit queues, GMEM base; no
 * syncobjs or fence fds. The kernel picks GPU addresses (GET_IOVA). BOs are
 * never freed yet (the service has no free).
 *
 * Mesa maps BOs with mmap(dev fd, offset): tools/mesa-ios/mesa-ios.patch makes
 * fd_bo_map_os_mmap call marbledrm_mmap() on Darwin instead.
 */
#include <IOKit/IOKitLib.h>
#include <errno.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>

#include <xf86drm.h>
#include "drm-uapi/msm_drm.h"

#define MARBLE_CHIP_ID 0x07030002ULL
#define MAX_BOS 4096

static io_connect_t conn;
/* gallium calls in from several threads (submit queue, transfers) */
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static int fake_fd = -1;
static uint32_t last_fence;
void marbledrm_log(const char *fmt, ...);

static struct mbo {
   uint64_t size, va;
   uint32_t khandle;   /* kernel BO handle (map type) */
   void *map;
   uint8_t used, imported;
} bo[MAX_BOS];
static unsigned nbo = 1; /* slots ever used; GEM handle 0 is invalid */
static unsigned live, peak;

/* a free GEM handle (closed ones are reused), or 0 */
static unsigned
slot_new(void)
{
   for (unsigned h = 1; h < MAX_BOS; h++) {
      if (!bo[h].used) {
         if (h >= nbo)
            nbo = h + 1;
         if (++live > peak && (peak = live) % 256 == 0)
            marbledrm_log("marbledrm: %u buffer objects\n", peak);
         return h;
      }
   }
   return 0;
}

static int
valid(unsigned h)
{
   return h && h < nbo && bo[h].used;
}

void marbledrm_log(const char *fmt, ...);
void *marbledrm_mmap(int fd, uint64_t offset, size_t size);
int marbledrm_import(void *ptr, size_t size);
int marbledrm_import_size(int fd);

/*
 * Imported task memory (IOSurface, malloc) goes to gallium as a "dma-buf":
 * marbledrm_import() returns a token TOKEN_BASE + GEM handle that
 * resource_from_handle(WINSYS_HANDLE_TYPE_FD) passes back through
 * drmPrimeFDToHandle(); mesa-ios.patch asks marbledrm_import_size() instead
 * of lseek() for its size.
 */
#define TOKEN_BASE 0x10000

void
marbledrm_log(const char *fmt, ...)
{
   char buf[256];
   va_list ap;
   va_start(ap, fmt);
   vsnprintf(buf, sizeof(buf), fmt, ap);
   va_end(ap);
   fputs(buf, stderr);
   if (conn)
      IOConnectCallStructMethod(conn, 4, buf, strlen(buf), NULL, NULL);
}

static int
marb_open(void)
{
   if (conn)
      return 0;
   io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("MarbleAccelerator"));
   if (!svc || IOServiceOpen(svc, mach_task_self(), 0x6d617262 /* 'marb' */, &conn) != KERN_SUCCESS) {
      conn = 0;
      return -ENODEV;
   }
   uint64_t out[2];
   uint32_t n = 2;
   if (IOConnectCallScalarMethod(conn, 0, NULL, 0, out, &n) != KERN_SUCCESS || !out[0])
      return -ENODEV;
   return 0;
}

/* ---- libdrm entry points ---- */

int
drmOpenWithType(const char *name, const char *busid, int type)
{
   (void)busid;
   (void)type;
   if (strcmp(name, "msm") || marb_open())
      return -1;
   if (fake_fd < 0)
      fake_fd = open("/dev/null", O_RDWR); /* a real descriptor Mesa can dup/close */
   return fake_fd;
}

drmVersionPtr
drmGetVersion(int fd)
{
   (void)fd;
   drmVersionPtr v = calloc(1, sizeof(*v));
   v->version_major = 1;
   v->version_minor = 4;
   v->name = strdup("msm");
   v->name_len = 3;
   v->date = strdup("0");
   v->desc = strdup("marble");
   return v;
}

void
drmFreeVersion(drmVersionPtr v)
{
   if (!v)
      return;
   free(v->name);
   free(v->date);
   free(v->desc);
   free(v);
}

int
drmGetCap(int fd, uint64_t cap, uint64_t *value)
{
   (void)fd;
   (void)cap;
   *value = 0; /* no syncobj, no prime */
   return 0;
}

static int
get_param(struct drm_msm_param *p)
{
   switch (p->param) {
   case MSM_PARAM_GPU_ID: p->value = 0; return 0; /* a7xx: identified by CHIP_ID */
   case MSM_PARAM_CHIP_ID: p->value = MARBLE_CHIP_ID; return 0;
   case MSM_PARAM_GMEM_SIZE: p->value = 2 * 1024 * 1024; return 0;
   case MSM_PARAM_GMEM_BASE: p->value = 0x100000; return 0;
   case MSM_PARAM_MAX_FREQ: p->value = 900000000; return 0;
   case MSM_PARAM_TIMESTAMP: p->value = 0; return 0;
   case MSM_PARAM_PRIORITIES: p->value = 1; return 0;
   case MSM_PARAM_FAULTS: case MSM_PARAM_SUSPENDS: p->value = 0; return 0;
   case MSM_PARAM_HIGHEST_BANK_BIT: p->value = 16; return 0; /* kgsl gen7_4_0 */
   case MSM_PARAM_UCHE_TRAP_BASE: p->value = 0x1fffffffff000ULL; return 0;
   case MSM_PARAM_UBWC_SWIZZLE: p->value = 0x6; return 0;
   case MSM_PARAM_MACROTILE_MODE: p->value = 0; return 0;
   default: return -EINVAL;
   }
}

static int
gem_new(struct drm_msm_gem_new *r)
{
   unsigned h = slot_new();
   if (!h)
      return -ENOMEM;
   uint64_t in[2] = { r->size, 0 }, out[2];
   uint32_t n = 2;
   kern_return_t kr = IOConnectCallScalarMethod(conn, 1, in, 2, out, &n);
   if (kr != KERN_SUCCESS) {
      marbledrm_log("marbledrm: GEM_NEW %llu bytes failed (%#x)\n", (unsigned long long)r->size, kr);
      live--;
      return -ENOMEM;
   }
   bo[h] = (struct mbo){ .size = r->size, .khandle = (uint32_t)out[0], .va = out[1], .used = 1 };
   if (h <= 8)
      marbledrm_log("marbledrm: GEM_NEW %u: %llu bytes at gpu va %#llx (kernel bo %u)\n", h,
                    (unsigned long long)r->size, (unsigned long long)out[1], (unsigned)out[0]);
   r->handle = h;
   return 0;
}

static int
gem_info(struct drm_msm_gem_info *r)
{
   if (!valid(r->handle))
      return -EINVAL;
   switch (r->info) {
   case MSM_INFO_GET_OFFSET: r->value = (uint64_t)r->handle << 12; return 0;
   case MSM_INFO_GET_IOVA: r->value = bo[r->handle].va; return 0;
   case MSM_INFO_SET_NAME: return 0;
   default: return -EINVAL;
   }
}

/* R3d: kernel submits and the time they take */
static double sub_ms, sub_n;

void marbledrm_submit_prof(double out[2]);

void
marbledrm_submit_prof(double out[2])
{
   pthread_mutex_lock(&lock);
   out[0] = sub_n;
   out[1] = sub_ms;
   sub_n = sub_ms = 0;
   pthread_mutex_unlock(&lock);
}

static int
gem_submit(struct drm_msm_gem_submit *r)
{
   const struct drm_msm_gem_submit_cmd *cmds = (const void *)(uintptr_t)r->cmds;
   const struct drm_msm_gem_submit_bo *bos = (const void *)(uintptr_t)r->bos;
   /* IBs (16 bytes each), then the kernel handles of every BO in the submit:
    * the kernel cleans only those (R3d) */
   /* up to 256 IBs: freedreno merges deferred submits into one (R3d) */
   static uint8_t ibs[256 * 16 + 4 * 4096];
   unsigned n = 0;
   for (unsigned i = 0; i < r->nr_cmds && n < 256; i++) {
      if (cmds[i].type != MSM_SUBMIT_CMD_BUF)
         continue;
      uint32_t h = bos[cmds[i].submit_idx].handle;
      if (!valid(h))
         return -EINVAL;
      uint64_t va = bo[h].va + cmds[i].submit_offset;
      uint32_t dw = cmds[i].size / 4;
      memset(ibs + 16 * n, 0, 16);
      memcpy(ibs + 16 * n, &va, 8);
      memcpy(ibs + 16 * n + 8, &dw, 4);
      n++;
   }
   if (!n)
      return -EINVAL;
   size_t len = 16 * n;
   for (unsigned i = 0; i < r->nr_bos && i < 4096; i++) {
      uint32_t h = bos[i].handle;
      uint32_t kh = valid(h) ? (uint32_t)bo[h].khandle : 0;
      /* bit 31: the GPU writes it (render target): the kernel stops cleaning it (R3d) */
      if (kh && (bos[i].flags & MSM_SUBMIT_BO_WRITE))
         kh |= 0x80000000u;
      memcpy(ibs + len, &kh, 4);
      len += 4;
   }
   uint64_t seq, nib = n;
   uint32_t no = 1;
   struct timespec ts0, ts1;
   clock_gettime(CLOCK_MONOTONIC, &ts0);
   kern_return_t kr = IOConnectCallMethod(conn, 2, &nib, 1, ibs, len, &seq, &no, NULL, NULL);
   clock_gettime(CLOCK_MONOTONIC, &ts1);
   sub_n++;
   sub_ms += (ts1.tv_sec - ts0.tv_sec) * 1e3 + (ts1.tv_nsec - ts0.tv_nsec) / 1e6;
   if (kr != KERN_SUCCESS)
      return -EIO;
   r->fence = last_fence = (uint32_t)seq;
   r->fence_fd = -1;
   return 0;
}

static int
wait_fence(uint32_t fence, unsigned timeout_ms)
{
   uint64_t in[2] = { fence, timeout_ms }, out = 1;
   uint32_t n = 1;
   if (IOConnectCallScalarMethod(conn, 3, in, 2, &out, &n) != KERN_SUCCESS)
      return -EIO;
   return out ? -ETIMEDOUT : 0;
}

static int command_locked(unsigned long idx, void *data);

int
drmCommandWriteRead(int fd, unsigned long idx, void *data, unsigned long size)
{
   (void)fd;
   (void)size;
   pthread_mutex_lock(&lock);
   int r = command_locked(idx, data);
   pthread_mutex_unlock(&lock);
   if (r) {
      errno = -r;
      return r;
   }
   return 0;
}

static int
command_locked(unsigned long idx, void *data)
{
   int r;
   switch (idx) {
   case DRM_MSM_GET_PARAM: r = get_param(data); break;
   case DRM_MSM_SET_PARAM: r = 0; break;
   case DRM_MSM_GEM_NEW: r = gem_new(data); break;
   case DRM_MSM_GEM_INFO: r = gem_info(data); break;
   case DRM_MSM_GEM_SUBMIT: r = gem_submit(data); break;
   case DRM_MSM_GEM_MADVISE: ((struct drm_msm_gem_madvise *)data)->retained = 1; r = 0; break;
   case DRM_MSM_SUBMITQUEUE_NEW: ((struct drm_msm_submitqueue *)data)->id = 1; r = 0; break;
   case DRM_MSM_SUBMITQUEUE_QUERY: {
      struct drm_msm_submitqueue_query *q = data;
      if (q->data && q->len >= 4)
         *(uint32_t *)(uintptr_t)q->data = 0; /* no faults */
      q->len = 4;
      r = 0;
      break;
   }
   default:
      marbledrm_log("marbledrm: unhandled msm command %lu\n", idx);
      r = -EINVAL;
   }
   return r;
}

int
drmCommandWrite(int fd, unsigned long idx, void *data, unsigned long size)
{
   switch (idx) {
   case DRM_MSM_WAIT_FENCE:
      return wait_fence(((struct drm_msm_wait_fence *)data)->fence, 5000);
   case DRM_MSM_GEM_CPU_PREP: {
      /* every BO idle once the last submit finished; then drop the BO's stale
       * cache lines, the kernel no longer flushes everything after a wait */
      int w = last_fence ? wait_fence(last_fence, 5000) : 0;
      uint32_t h = ((struct drm_msm_gem_cpu_prep *)data)->handle;
      if (!w && valid(h)) {
         uint64_t in = bo[h].khandle;
         IOConnectCallScalarMethod(conn, 7, &in, 1, NULL, NULL);
      }
      return w;
   }
   case DRM_MSM_SUBMITQUEUE_CLOSE:
      return 0;
   default:
      return drmCommandWriteRead(fd, idx, data, size);
   }
}

/*
 * Mesa closes a handle once the GPU is done with it and its mapping is gone
 * (fd_bo_fini: munmap, then close). Imported memory stays the task's.
 */
static int
gem_close(uint32_t h)
{
   pthread_mutex_lock(&lock);
   int r = -EINVAL;
   if (valid(h)) {
      uint64_t in = bo[h].khandle;
      kern_return_t kr = IOConnectCallScalarMethod(conn, 6, &in, 1, NULL, NULL);
      if (kr != KERN_SUCCESS)
         marbledrm_log("marbledrm: free of bo %u (kernel %u) failed (%#x)\n", h, bo[h].khandle, kr);
      memset(&bo[h], 0, sizeof(bo[h]));
      live--;
      r = 0;
   }
   pthread_mutex_unlock(&lock);
   return r;
}

int
drmIoctl(int fd, unsigned long request, void *arg)
{
   (void)fd;
   if (request == DRM_IOCTL_GEM_CLOSE)
      return gem_close(((struct drm_gem_close *)arg)->handle);
   marbledrm_log("marbledrm: unhandled ioctl %#lx\n", request);
   errno = EINVAL;
   return -1;
}

static void *mmap_locked(uint64_t offset);

void *
marbledrm_mmap(int fd, uint64_t offset, size_t size)
{
   (void)fd;
   (void)size;
   pthread_mutex_lock(&lock);
   void *m = mmap_locked(offset);
   pthread_mutex_unlock(&lock);
   return m;
}

static void *
mmap_locked(uint64_t offset)
{
   uint32_t h = (uint32_t)(offset >> 12);
   if (!valid(h)) {
      marbledrm_log("marbledrm: mmap of unknown offset %#llx\n", (unsigned long long)offset);
      return (void *)-1;
   }
   if (!bo[h].map) {
      mach_vm_address_t addr = 0;
      mach_vm_size_t msize = 0;
      kern_return_t kr = IOConnectMapMemory64(conn, bo[h].khandle, mach_task_self(), &addr, &msize, kIOMapAnywhere);
      if (kr) {
         marbledrm_log("marbledrm: map of bo %u (kernel %u) failed (%#x)\n", h, bo[h].khandle, kr);
         return (void *)-1;
      }
      bo[h].map = (void *)addr;
   }
   return bo[h].map;
}

int
marbledrm_import(void *ptr, size_t size)
{
   if (marb_open())
      return -1;
   pthread_mutex_lock(&lock);
   int r = -1;
   uint64_t in[2] = { (uint64_t)(uintptr_t)ptr, size }, out[2];
   uint32_t n = 2;
   unsigned h = slot_new();
   kern_return_t kr = h ? IOConnectCallScalarMethod(conn, 5, in, 2, out, &n) : KERN_RESOURCE_SHORTAGE;
   if (kr == KERN_SUCCESS) {
      bo[h] = (struct mbo){ .size = size, .khandle = (uint32_t)out[0], .va = out[1], .map = ptr, .used = 1,
                               .imported = 1 };
      r = TOKEN_BASE + (int)h;
   } else {
      if (h)
         live--;
      marbledrm_log("marbledrm: import of %p+%zu failed (%#x)\n", ptr, size, kr);
   }
   pthread_mutex_unlock(&lock);
   return r;
}

/* the import (token) is IOSurface sid: the kernel cleans it only when its write seed moves (R3d) */
int marbledrm_tag_surface(int tok, uint32_t sid);

int
marbledrm_tag_surface(int tok, uint32_t sid)
{
   unsigned h = (unsigned)(tok - TOKEN_BASE);
   if (tok < TOKEN_BASE || !valid(h) || !sid)
      return -1;
   uint64_t in[2] = { bo[h].khandle, sid };
   return IOConnectCallScalarMethod(conn, 8, in, 2, NULL, NULL) == KERN_SUCCESS ? 0 : -1;
}

int
marbledrm_import_size(int fd)
{
   unsigned h = (unsigned)(fd - TOKEN_BASE);
   return fd >= TOKEN_BASE && valid(h) ? (int)bo[h].size : -1;
}

int
drmPrimeFDToHandle(int fd, int prime_fd, uint32_t *h)
{
   (void)fd;
   unsigned g = (unsigned)(prime_fd - TOKEN_BASE);
   if (prime_fd < TOKEN_BASE || !valid(g))
      return -EINVAL;
   *h = g;
   return 0;
}

/* export / syncobj: never offered (drmGetCap says no) */
int drmPrimeHandleToFD(int fd, uint32_t h, uint32_t flags, int *prime_fd) { (void)fd; (void)h; (void)flags; (void)prime_fd; return -ENOSYS; }
int drmSyncobjDestroy(int fd, uint32_t h) { (void)fd; (void)h; return -ENOSYS; }
int drmSyncobjExportSyncFile(int fd, uint32_t h, int *sync_fd) { (void)fd; (void)h; (void)sync_fd; return -ENOSYS; }
int drmSyncobjFDToHandle(int fd, int obj_fd, uint32_t *h) { (void)fd; (void)obj_fd; (void)h; return -ENOSYS; }
int drmSyncobjImportSyncFile(int fd, uint32_t h, int sync_fd) { (void)fd; (void)h; (void)sync_fd; return -ENOSYS; }
int drmSyncobjReset(int fd, const uint32_t *h, uint32_t n) { (void)fd; (void)h; (void)n; return -ENOSYS; }

/* gallium renderonly (KMS display import): built only on KMS systems and
 * never reached here (the screen is created with ro = NULL) */
struct renderonly;
struct renderonly_scanout;
struct pipe_resource;
struct renderonly_scanout *renderonly_create_gpu_import_for_resource(struct pipe_resource *rsc, struct renderonly *ro,
                                                                     void *out_handle);
void renderonly_scanout_destroy(struct renderonly_scanout *scanout, struct renderonly *ro);
struct renderonly_scanout *
renderonly_create_gpu_import_for_resource(struct pipe_resource *rsc, struct renderonly *ro, void *out_handle)
{
   (void)rsc;
   (void)ro;
   (void)out_handle;
   return NULL;
}
void
renderonly_scanout_destroy(struct renderonly_scanout *scanout, struct renderonly *ro)
{
   (void)scanout;
   (void)ro;
}
