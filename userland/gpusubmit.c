/*
 * gpusubmit: run a captured GPU command stream from user space through the
 * marble GPU service (MarbleAccelerator user client 'marb', docs/gpu-plan.md
 * G5 R1) and count the render target's pixels.
 *
 *   gpusubmit FILE.mrpl     (tools/gpureplay/rd2adt.py output)
 *
 * Also built into the MarbleMetal bundle (gpusubmit_run), which backboardd
 * loads: dynamic binaries do not run under msh, so the bundle is where the
 * test can run with launchd up.
 *
 * One buffer object at the capture's fixed GPU addresses holds every page,
 * the cmdstreams are submitted together, then the render target is read
 * back through the same (write-combined) mapping.
 */
#include <IOKit/IOKitLib.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

struct hdr {
   char magic[4];
   uint32_t version;
   uint64_t lo, hi, rt;
   uint32_t rt_size, ncmd, npage;
} __attribute__((packed));

#include <stdarg.h>

static io_connect_t conn;

/* stdout and the kernel log (selector 4): under launchd stdout is not visible */
static void
say(const char *fmt, ...)
{
   char buf[256];
   va_list ap;
   va_start(ap, fmt);
   vsnprintf(buf, sizeof(buf), fmt, ap);
   va_end(ap);
   fputs(buf, stdout);
   if (conn)
      IOConnectCallStructMethod(conn, 4, buf, strlen(buf), NULL, NULL);
}

#define die(m, kr)                                     \
   do {                                                \
      say("gpusubmit: %s (%#x)\n", (m), (unsigned)(kr)); \
      return 1;                                        \
   } while (0)

int gpusubmit_run(const char *path);

int
gpusubmit_run(const char *path)
{
   int fd = open(path, O_RDONLY);
   struct stat st;
   if (fd < 0 || fstat(fd, &st))
      die("cannot open the capture", 0);
   uint8_t *blob = malloc(st.st_size);
   if (read(fd, blob, st.st_size) != st.st_size)
      die("short read", 0);
   const struct hdr *h = (const void *)blob;
   if (memcmp(h->magic, "MRPL", 4))
      die("not an MRPL file", 0);
   const uint8_t *p = blob + sizeof(*h);
   if (h->version >= 2) {
      uint32_t n;
      memcpy(&n, p, 4);
      p += 4 + 12 * n;
   }
   const uint8_t *cmds = p, *pages = p + 12 * h->ncmd;

   io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("MarbleAccelerator"));
   if (!svc)
      die("no MarbleAccelerator (boot-arg marblemetal=1)", 0);
   kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0x6d617262 /* 'marb' */, &conn);
   if (kr)
      die("IOServiceOpen 'marb'", kr);

   uint64_t out[2];
   uint32_t nout = 2;
   kr = IOConnectCallScalarMethod(conn, 0, NULL, 0, out, &nout);
   say("gpusubmit: gpu service: ready %llu, chip %#llx\n", out[0], out[1]);
   if (kr || !out[0])
      die("GPU service not ready (boot-arg marblegpu=2)", kr);

   uint64_t size = h->hi - h->lo, in[2] = { size, h->lo };
   nout = 2;
   kr = IOConnectCallScalarMethod(conn, 1, in, 2, out, &nout);
   if (kr)
      die("bo_new", kr);
   uint32_t handle = (uint32_t)out[0];
   mach_vm_address_t addr = 0;
   mach_vm_size_t msize = 0;
   kr = IOConnectMapMemory64(conn, handle, mach_task_self(), &addr, &msize, kIOMapAnywhere);
   if (kr)
      die("IOConnectMapMemory64", kr);
   say("gpusubmit: bo %u: gpu va %#llx+%#llx mapped at %#llx\n", handle, out[1], size, (unsigned long long)addr);

   uint8_t *m = (uint8_t *)addr;
   for (uint32_t i = 0; i < h->npage; i++) {
      uint64_t iova;
      memcpy(&iova, pages + 4104 * i, 8);
      memcpy(m + (iova - h->lo), pages + 4104 * i + 8, 4096);
   }
   __asm__ volatile("dsb sy" ::: "memory");

   uint8_t ibs[64 * 16] = { 0 };
   for (uint32_t i = 0; i < h->ncmd && i < 64; i++) {
      memcpy(ibs + 16 * i, cmds + 12 * i, 12);
   }
   uint64_t seq = 0;
   nout = 1;
   kr = IOConnectCallMethod(conn, 2, NULL, 0, ibs, 16 * h->ncmd, &seq, &nout, NULL, NULL);
   if (kr)
      die("submit", kr);
   uint64_t win[2] = { seq, 2000 }, done = 1;
   nout = 1;
   kr = IOConnectCallScalarMethod(conn, 3, win, 2, &done, &nout);
   say("gpusubmit: submitted %u cmdstreams, seqno %llu, wait %s\n", h->ncmd, seq,
          kr ? "FAILED" : done ? "TIMEOUT" : "done");

   const volatile uint32_t *rt = (const volatile uint32_t *)(m + (h->rt - h->lo));
   unsigned red = 0, green = 0, zero = 0, other = 0;
   for (uint32_t i = 0; i < h->rt_size / 4; i++) {
      uint32_t v = rt[i];
      if (v == 0xff0000ff)
         red++;
      else if (v == 0xff00ff00)
         green++;
      else if (v == 0)
         zero++;
      else
         other++;
   }
   say("gpusubmit: render target %#llx: %u green, %u red, %u zero, %u other; %08x %08x %08x %08x\n",
          h->rt, green, red, zero, other, rt[0], rt[1], rt[2], rt[3]);
   return 0;
}

#ifndef GPUSUBMIT_NO_MAIN
int
main(int argc, char **argv)
{
   if (argc != 2) {
      printf("usage: gpusubmit FILE.mrpl\n");
      return 2;
   }
   return gpusubmit_run(argv[1]);
}
#endif
