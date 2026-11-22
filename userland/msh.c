/*
 * msh: marble's bring-up shell, PID 1 (/sbin/launchd) on the test root.
 *
 * A static arm64 Mach-O with no libc and no dyld: raw XNU syscalls only, so
 * it runs before any iOS userland exists. It talks on /dev/console, which
 * XNU (xnu/marble-patches/1006, 1008) carries over USB: output goes to the
 * log endpoint, host input comes in as console input with the tty's echo
 * and line editing. Use it with tools/usbshell.py.
 *
 * Built by userland/Makefile (clang + Xcode ld -static, ad-hoc signed).
 * PID 1 must never exit (the kernel panics), so 'exit' is not a command.
 */
typedef unsigned long size_t;
typedef long ssize_t;
typedef unsigned long uint64_t;
typedef unsigned int uint32_t;
typedef unsigned short uint16_t;
typedef unsigned char uint8_t;

#define SYS_exit             1
#define SYS_link             9
#define SYS_chmod            15
#define SYS_symlink          57
#define SYS_mount            167
#define SYS_lchown           364
#define SYS_read             3
#define SYS_write            4
#define SYS_open             5
#define SYS_close            6
#define SYS_wait4            7
#define SYS_unlink           10
#define SYS_chdir            12
#define SYS_sync             36
#define SYS_reboot           55
#define SYS_readlink         58
#define SYS_dup2             90
#define SYS_fcntl            92
#define SYS_select           93
#define SYS_mkdir            136
#define SYS_rmdir            137
#define SYS_setsid           147
#define SYS_lseek            199
#define SYS_posix_spawn      244
#define SYS_sysctlbyname     274
#define SYS_stat64           338
#define SYS_lstat64          340
#define SYS_getdirentries64  344
#define SYS_getfsstat64      347

#define O_RDONLY    0
#define O_RDWR      2
#define O_WRONLY    1
#define O_CREAT     0x200
#define O_TRUNC     0x400
#define O_DIRECTORY 0x100000
#define F_GETPATH   50
#define MNT_NOWAIT  2
#define MNT_UPDATE  0x00010000

/* Raw syscall: returns the result, or -errno (carry set) on failure. */
static long
sc(long n, long a, long b, long c, long d, long e, long f)
{
	register long x16 __asm__("x16") = n;
	register long x0 __asm__("x0") = a;
	register long x1 __asm__("x1") = b;
	register long x2 __asm__("x2") = c;
	register long x3 __asm__("x3") = d;
	register long x4 __asm__("x4") = e;
	register long x5 __asm__("x5") = f;
	__asm__ volatile ("svc #0x80\n\tb.cc 1f\n\tneg x0, x0\n1:"
	    : "+r"(x0), "+r"(x1) : "r"(x16), "r"(x2), "r"(x3), "r"(x4), "r"(x5) : "memory", "cc");
	return x0;
}
#define S0(n)                 sc(n, 0, 0, 0, 0, 0, 0)
#define S1(n, a)              sc(n, (long)(a), 0, 0, 0, 0, 0)
#define S2(n, a, b)           sc(n, (long)(a), (long)(b), 0, 0, 0, 0)
#define S3(n, a, b, c)        sc(n, (long)(a), (long)(b), (long)(c), 0, 0, 0)
#define S4(n, a, b, c, d)     sc(n, (long)(a), (long)(b), (long)(c), (long)(d), 0, 0)
#define S5(n, a, b, c, d, e)  sc(n, (long)(a), (long)(b), (long)(c), (long)(d), (long)(e), 0)
#define S6(n, a, b, c, d, e, f) sc(n, (long)(a), (long)(b), (long)(c), (long)(d), (long)(e), (long)(f))

/* ---- tiny libc ---- */

void *
memset(void *d, int c, size_t n)
{
	volatile uint8_t *p = d;   /* volatile: keep clang from calling memset here */
	while (n--) {
		*p++ = (uint8_t)c;
	}
	return d;
}

void *
memcpy(void *d, const void *s, size_t n)
{
	volatile uint8_t *p = d;
	const uint8_t *q = s;
	while (n--) {
		*p++ = *q++;
	}
	return d;
}

static size_t
slen(const char *s)
{
	size_t n = 0;
	while (s[n]) {
		n++;
	}
	return n;
}

static int
seq(const char *a, const char *b)
{
	while (*a && *a == *b) {
		a++, b++;
	}
	return *a == *b;
}

static void
out(const char *s, size_t n)
{
	while (n) {
		long r = S3(SYS_write, 1, s, n);
		if (r <= 0) {
			return;
		}
		s += r, n -= (size_t)r;
	}
}

static void
puts_(const char *s)
{
	out(s, slen(s));
}

static void
putu(uint64_t v, int width, int base, char pad)
{
	char b[24];
	int i = 0;
	do {
		b[i++] = "0123456789abcdef"[v % (uint64_t)base];
		v /= (uint64_t)base;
	} while (v);
	while (i < width) {
		b[i++] = pad;
	}
	while (i) {
		out(&b[--i], 1);
	}
}

static void
putd(long v)
{
	if (v < 0) {
		puts_("-");
		v = -v;
	}
	putu((uint64_t)v, 0, 10, ' ');
}

static const char *const errs[] = {
	"", "EPERM", "ENOENT", "ESRCH", "EINTR", "EIO", "ENXIO", "E2BIG", "ENOEXEC", "EBADF",
	"ECHILD", "EDEADLK", "ENOMEM", "EACCES", "EFAULT", "ENOTBLK", "EBUSY", "EEXIST", "EXDEV", "ENODEV",
	"ENOTDIR", "EISDIR", "EINVAL", "ENFILE", "EMFILE", "ENOTTY", "ETXTBSY", "EFBIG", "ENOSPC", "ESPIPE",
	"EROFS", "EMLINK", "EPIPE",
};

/* print "what: ERRNAME (n)" for r < 0; returns r < 0 */
static int
fail(const char *what, long r)
{
	if (r >= 0) {
		return 0;
	}
	puts_(what);
	puts_(": ");
	if (-r < (long)(sizeof(errs) / sizeof(errs[0]))) {
		puts_(errs[-r]);
		puts_(" ");
	}
	puts_("(");
	putd(-r);
	puts_(")\n");
	return 1;
}

/* ---- commands ---- */

struct st64 {                   /* struct stat (64-bit inodes), arm64 */
	uint32_t dev;
	uint16_t mode, nlink;
	uint64_t ino;
	uint32_t uid, gid, rdev, pad;
	uint64_t atime[2], mtime[2], ctime[2], btime[2];
	long size, blocks;
	uint32_t blksize, flags, gen, lspare;
	long qspare[2];
};

static void
modestr(uint16_t m)
{
	char s[11];
	const char *t = "?pc?d?b?-?l?s???";
	s[0] = t[(m >> 12) & 0xf];
	for (int i = 0; i < 9; i++) {
		s[1 + i] = (m & (0400 >> i)) ? "rwx"[i % 3] : '-';
	}
	s[10] = ' ';
	out(s, 11);
}

static void
cmd_ls(const char *path)
{
	static char buf[8192];
	static char full[1100];
	long fd = S3(SYS_open, path, O_RDONLY | O_DIRECTORY, 0);
	if (fail(path, fd)) {
		return;
	}
	for (;;) {
		long base = 0;
		long n = S4(SYS_getdirentries64, fd, buf, sizeof(buf), &base);
		if (fail("getdirentries64", n) || n == 0) {
			break;
		}
		for (long off = 0; off < n;) {
			uint16_t reclen = *(uint16_t *)(buf + off + 16);
			uint16_t namlen = *(uint16_t *)(buf + off + 18);
			const char *name = buf + off + 21;
			size_t pl = slen(path);
			struct st64 st;
			memcpy(full, path, pl);
			full[pl] = '/';
			memcpy(full + pl + 1, name, namlen);
			full[pl + 1 + namlen] = 0;
			if (S2(SYS_lstat64, full, &st) == 0) {
				modestr(st.mode);
				putu(st.uid, 4, 10, ' ');
				puts_(" ");
				if ((st.mode & 0xf000) == 0x2000 || (st.mode & 0xf000) == 0x6000) {
					putu((st.rdev >> 24) & 0xff, 5, 10, ' ');
					puts_(",");
					putu(st.rdev & 0xffffff, 4, 10, ' ');
				} else {
					putu((uint64_t)st.size, 10, 10, ' ');
				}
				puts_(" ");
			}
			out(name, namlen);
			puts_("\n");
			off += reclen;
			if (!reclen) {
				break;
			}
		}
	}
	S1(SYS_close, fd);
}

static void
cmd_cat(const char *path)
{
	static char buf[4096];
	long fd = S3(SYS_open, path, O_RDONLY, 0), n;
	if (fail(path, fd)) {
		return;
	}
	while ((n = S3(SYS_read, fd, buf, sizeof(buf))) > 0) {
		out(buf, (size_t)n);
	}
	fail("read", n);
	S1(SYS_close, fd);
}

static uint64_t
num(const char *s)
{
	uint64_t v = 0;
	int base = 10;
	if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
		base = 16, s += 2;
	}
	for (; *s; s++) {
		int d = (*s >= '0' && *s <= '9') ? *s - '0' :
		    (*s >= 'a' && *s <= 'f') ? *s - 'a' + 10 :
		    (*s >= 'A' && *s <= 'F') ? *s - 'A' + 10 : 99;
		if (d >= base) {
			break;
		}
		v = v * (uint64_t)base + (uint64_t)d;
	}
	return v;
}

static void
cmd_hd(const char *path, uint64_t off, uint64_t len)
{
	static uint8_t buf[4096];
	long fd = S3(SYS_open, path, O_RDONLY, 0);
	if (fail(path, fd)) {
		return;
	}
	if (off && fail("lseek", S3(SYS_lseek, fd, off, 0))) {
		S1(SYS_close, fd);
		return;
	}
	/* raw devices want whole blocks: read 4 KiB at a time */
	while (len) {
		long n = S3(SYS_read, fd, buf, sizeof(buf));
		if (fail("read", n) || n == 0) {
			break;
		}
		for (long i = 0; i < n && len; i += 16) {
			putu(off + (uint64_t)i, 8, 16, '0');
			puts_(" ");
			for (int j = 0; j < 16; j++) {
				puts_(" ");
				if (i + j < n) {
					putu(buf[i + j], 2, 16, '0');
				} else {
					puts_("  ");
				}
			}
			puts_("  |");
			for (int j = 0; j < 16 && i + j < n; j++) {
				char c = (char)buf[i + j];
				out((c >= 32 && c < 127) ? &c : ".", 1);
			}
			puts_("|\n");
			len = len > 16 ? len - 16 : 0;
		}
		off += (uint64_t)n;
	}
	S1(SYS_close, fd);
}

static void
cmd_stat(const char *path)
{
	struct st64 st;
	if (fail(path, S2(SYS_lstat64, path, &st))) {
		return;
	}
	modestr(st.mode);
	puts_("ino ");
	putu(st.ino, 0, 10, ' ');
	puts_(" uid ");
	putu(st.uid, 0, 10, ' ');
	puts_(" gid ");
	putu(st.gid, 0, 10, ' ');
	puts_(" size ");
	putd(st.size);
	puts_(" dev 0x");
	putu(st.dev, 0, 16, ' ');
	puts_(" rdev 0x");
	putu(st.rdev, 0, 16, ' ');
	puts_(" flags 0x");
	putu(st.flags, 0, 16, ' ');
	puts_("\n");
}

static void
cmd_mounts(void)
{
	static uint8_t buf[2168 * 16];
	long n = S3(SYS_getfsstat64, buf, sizeof(buf), MNT_NOWAIT);
	if (fail("getfsstat64", n)) {
		return;
	}
	for (long i = 0; i < n; i++) {
		uint8_t *f = buf + 2168 * i;
		puts_((char *)f + 1112);    /* f_mntfromname */
		puts_(" on ");
		puts_((char *)f + 88);      /* f_mntonname */
		puts_(" (");
		puts_((char *)f + 72);      /* f_fstypename */
		puts_(", flags 0x");
		putu(*(uint32_t *)(f + 64), 0, 16, ' ');
		puts_(", ");
		putu(*(uint64_t *)(f + 8) * *(uint32_t *)f >> 20, 0, 10, ' ');
		puts_(" MiB, ");
		putu(*(uint64_t *)(f + 16) * *(uint32_t *)f >> 20, 0, 10, ' ');
		puts_(" MiB free)\n");
	}
}

static void
cmd_sysctl(const char *name)
{
	static char buf[1024];
	size_t len = sizeof(buf) - 1;
	if (fail(name, S6(SYS_sysctlbyname, name, slen(name), buf, &len, 0, 0))) {
		return;
	}
	puts_(name);
	puts_(" = ");
	int text = len > 0;
	for (size_t i = 0; i < len; i++) {
		if (buf[i] == 0 && i == len - 1) {
			break;
		}
		if ((buf[i] < 32 || buf[i] > 126) && buf[i] != '\n') {
			text = 0;
		}
	}
	if (text) {
		buf[len] = 0;
		puts_(buf);
	} else if (len == 4) {
		putd(*(int *)buf);
	} else if (len == 8) {
		putd(*(long *)buf);
	} else {
		for (size_t i = 0; i < len; i++) {
			putu((uint8_t)buf[i], 2, 16, '0');
			puts_(i + 1 < len ? " " : "");
		}
	}
	puts_("\n");
}

static char *const envp[] = { "PATH=/usr/bin:/bin:/usr/sbin:/sbin", "HOME=/", "TERM=vt100", 0 };

static void
cmd_run(char **argv)
{
	int pid = 0, status = 0;
	if (fail(argv[0], S5(SYS_posix_spawn, &pid, argv[0], 0, argv, envp))) {
		return;
	}
	if (fail("wait4", S4(SYS_wait4, pid, &status, 0, 0))) {
		return;
	}
	if ((status & 0x7f) == 0) {
		puts_("[exit ");
		putd((status >> 8) & 0xff);
	} else {
		puts_("[signal ");
		putd(status & 0x7f);
	}
	puts_("]\n");
}

/* "OCTAL" -> value */
static uint32_t
octal(const char *s)
{
	uint32_t v = 0;
	for (; *s >= '0' && *s <= '7'; s++) {
		v = v * 8 + (uint32_t)(*s - '0');
	}
	return v;
}

/*
 * apply FILE: ownership/mode manifest from tools/mkiosroot_mac.sh, one entry
 * per line: "UID<TAB>GID<TAB>OCTAL_MODE<TAB>TYPE(d/f/l)<TAB>/PATH". The HFS
 * image was written on a Mac without root, so every file belongs to the
 * builder; this puts back what the IPSW had. lchown first (it may clear
 * setuid), then chmod (not for symlinks).
 */
static void
cmd_apply(const char *file)
{
	static char buf[65536 + 4096];
	long fd = S3(SYS_open, file, O_RDONLY, 0);
	if (fail(file, fd)) {
		return;
	}
	long have = 0, n;
	uint64_t done = 0, errs = 0;
	for (;;) {
		n = S3(SYS_read, fd, buf + have, 65536);
		if (n < 0) {
			fail("read", n);
			break;
		}
		have += n;
		long start = 0;
		for (long i = 0; i < have; i++) {
			if (buf[i] != '\n') {          /* the manifest ends with a newline */
				continue;
			}
			buf[i] = 0;
			char *f[5];
			int k = 0;
			char *q = buf + start;
			f[k++] = q;
			for (; *q && k < 5; q++) {
				if (*q == '\t') {
					*q = 0;
					f[k++] = q + 1;
				}
			}
			start = i + 1;
			if (k != 5 || f[4][0] != '/') {
				continue;
			}
			long r = S3(SYS_lchown, f[4], num(f[0]), num(f[1]));
			if (r == 0 && f[3][0] != 'l') {
				r = S2(SYS_chmod, f[4], octal(f[2]));
			}
			if (r < 0 && errs++ < 10) {
				fail(f[4], r);
			}
			if ((++done % 20000) == 0) {
				puts_("  ");
				putu(done, 0, 10, ' ');
				puts_(" entries\n");
			}
		}
		memcpy(buf, buf + start, (size_t)(have - start));
		have -= start;
		if (n == 0) {
			break;
		}
	}
	S1(SYS_close, fd);
	puts_("apply: ");
	putu(done, 0, 10, ' ');
	puts_(" entries, ");
	putu(errs, 0, 10, ' ');
	puts_(" errors\n");
}

static void
cmd_sleep(uint64_t secs)
{
	long tv[2] = { (long)secs, 0 };
	S5(SYS_select, 0, 0, 0, 0, tv);
}

static void
help(void)
{
	puts_("msh commands:\n"
	    "  ls [dir]  cat FILE  hd FILE [OFF [LEN]]  stat PATH  pwd  cd DIR\n"
	    "  mkdir DIR  rmdir DIR  rm FILE  readlink PATH  echo ...\n"
	    "  mounts  sysctl NAME  uname  sync  sleep SECS\n"
	    "  run /PATH [ARGS]  (posix_spawn + wait)   reboot\n"
	    "  mountrw  (remount / read-write; needs boot-arg ufsrw=1)\n"
	    "  chown UID GID PATH  chmod OCTAL PATH  ln SRC DST  ln -s TARGET DST\n"
	    "  apply MANIFEST  (owners/modes, tools/mkiosroot_mac.sh)\n"
	    "  put PATH OCTAL  (receive a file: tools/usbput.py)\n");
}

static void
prompt(void)
{
	static char cwd[1024];
	long fd = S3(SYS_open, ".", O_RDONLY, 0);
	cwd[0] = 0;
	if (fd >= 0) {
		S3(SYS_fcntl, fd, F_GETPATH, cwd);
		S1(SYS_close, fd);
	}
	puts_("marble:");
	puts_(cwd[0] ? cwd : "?");
	puts_("# ");
}

/*
 * put PATH MODE: receive a file over the console (tools/usbput.py). Lines of
 * lowercase hex (at most 512 digits) until a line ".", answered "+N" each so
 * the host never overruns the tty; ends with the byte count and a sum.
 */
static void
cmd_put(const char *path, const char *mode)
{
	static char line[1100];
	static uint8_t buf[600];
	long fd = S3(SYS_open, path, O_WRONLY | O_CREAT | O_TRUNC, octal(mode));
	if (fail(path, fd)) {
		return;
	}
	unsigned long total = 0, sum = 0;
	char ack[24];
	for (;;) {
		long n = S3(SYS_read, 0, line, sizeof(line) - 1);
		if (n <= 0) {
			continue;
		}
		line[n] = 0;
		if (line[0] == '.') {
			break;
		}
		long k = 0;
		int hi = -1;
		for (long i = 0; i < n; i++) {
			char c = line[i];
			int v = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
			if (v < 0) {
				continue;
			}
			if (hi < 0) {
				hi = v;
			} else {
				buf[k] = (uint8_t)(hi << 4 | v);
				sum += buf[k++];
				hi = -1;
			}
		}
		if (k && S3(SYS_write, fd, buf, k) != k) {
			puts_("put: write failed\n");
			break;
		}
		total += (unsigned long)k;
		/* "+<total>" */
		int j = 0;
		char d[20];
		int m = 0;
		unsigned long t = total;
		do {
			d[m++] = (char)('0' + t % 10);
			t /= 10;
		} while (t);
		ack[j++] = '+';
		while (m) {
			ack[j++] = d[--m];
		}
		ack[j++] = '\n';
		out(ack, (size_t)j);
	}
	S1(SYS_close, fd);
	char r[64];
	int j = 0;
	const char *h = "put: done ";
	while (*h) {
		r[j++] = *h++;
	}
	unsigned long v[2] = { total, sum & 0xffffffff };
	for (int q = 0; q < 2; q++) {
		char d[20];
		int m = 0;
		unsigned long t = v[q];
		do {
			d[m++] = (char)('0' + t % 10);
			t /= 10;
		} while (t);
		while (m) {
			r[j++] = d[--m];
		}
		r[j++] = q ? '\n' : ' ';
	}
	out(r, (size_t)j);
}

static void
dispatch(int argc, char **argv)
{
	const char *c = argv[0];
	const char *a1 = argc > 1 ? argv[1] : 0;
	if (seq(c, "help") || seq(c, "?")) {
		help();
	} else if (seq(c, "ls")) {
		cmd_ls(a1 ? a1 : ".");
	} else if (seq(c, "cat") && a1) {
		cmd_cat(a1);
	} else if (seq(c, "hd") && a1) {
		cmd_hd(a1, argc > 2 ? num(argv[2]) : 0, argc > 3 ? num(argv[3]) : 256);
	} else if (seq(c, "stat") && a1) {
		cmd_stat(a1);
	} else if (seq(c, "pwd")) {
		prompt();
		puts_("\n");
	} else if (seq(c, "cd")) {
		fail(a1 ? a1 : "/", S1(SYS_chdir, a1 ? a1 : "/"));
	} else if (seq(c, "mkdir") && a1) {
		fail(a1, S2(SYS_mkdir, a1, 0755));
	} else if (seq(c, "rmdir") && a1) {
		fail(a1, S1(SYS_rmdir, a1));
	} else if (seq(c, "rm") && a1) {
		fail(a1, S1(SYS_unlink, a1));
	} else if (seq(c, "readlink") && a1) {
		static char b[1024];
		long n = S3(SYS_readlink, a1, b, sizeof(b));
		if (!fail(a1, n)) {
			out(b, (size_t)n);
			puts_("\n");
		}
	} else if (seq(c, "echo")) {
		for (int i = 1; i < argc; i++) {
			puts_(argv[i]);
			puts_(i + 1 < argc ? " " : "");
		}
		puts_("\n");
	} else if (seq(c, "mounts")) {
		cmd_mounts();
	} else if (seq(c, "sysctl") && a1) {
		cmd_sysctl(a1);
	} else if (seq(c, "uname")) {
		cmd_sysctl("kern.version");
	} else if (seq(c, "sync")) {
		S0(SYS_sync);
	} else if (seq(c, "sleep") && a1) {
		cmd_sleep(num(a1));
	} else if (seq(c, "run") && a1) {
		cmd_run(argv + 1);
	} else if (seq(c, "mountrw")) {
		/*
		 * struct hfs_mount_args as mount_hfs passes it: the kernel reads the
		 * device path pointer first (VFSLOCALARGS), the HFS fields after it.
		 * VNOVAL (-1) leaves owner/mask/encoding as they are. NULL data -> EFAULT.
		 */
		static const char dev[] = "/dev/ufsroot0";
		struct {
			const char *fspec;
			uint32_t uid, gid;
			uint16_t mask, pad;
			uint32_t encoding;
			int tz[2];
			int flags, jtbuf, jflags, jdisable;
		} args = { dev, 0xffffffffu, 0xffffffffu, 0xffff, 0, 0xffffffffu, { 0, 0 }, 0, 0, 0, 0 };
		if (!fail("mount -u /", S4(SYS_mount, "hfs", "/", MNT_UPDATE, &args))) {
			puts_("/ is read-write\n");
		}
	} else if (seq(c, "chown") && argc > 3) {
		fail(argv[3], S3(SYS_lchown, argv[3], num(argv[1]), num(argv[2])));
	} else if (seq(c, "chmod") && argc > 2) {
		fail(argv[2], S2(SYS_chmod, argv[2], octal(argv[1])));
	} else if (seq(c, "ln") && argc > 3 && seq(argv[1], "-s")) {
		fail(argv[3], S2(SYS_symlink, argv[2], argv[3]));
	} else if (seq(c, "ln") && argc > 2) {
		fail(argv[2], S2(SYS_link, argv[1], argv[2]));
	} else if (seq(c, "put") && argc > 2) {
		cmd_put(argv[1], argv[2]);
	} else if (seq(c, "apply") && a1) {
		cmd_apply(a1);
	} else if (seq(c, "reboot")) {
		S0(SYS_sync);
		fail("reboot", S2(SYS_reboot, 0, 0));
	} else if (seq(c, "exit")) {
		puts_("msh is PID 1: exiting would panic the kernel\n");
	} else {
		puts_(c);
		puts_(": unknown command (help)\n");
	}
}

void
cmain(void)
{
	static char line[1024];
	char *argv[17];

	/* fds 0-2 on the console (USB), new session */
	S0(SYS_setsid);
	long fd = S3(SYS_open, "/dev/console", O_RDWR, 0);
	if (fd < 0) {
		for (;;) {
			cmd_sleep(3600);
		}
	}
	for (int i = 0; i < 3; i++) {
		if (fd != i) {
			S2(SYS_dup2, fd, i);
		}
	}
	if (fd > 2) {
		S1(SYS_close, fd);
	}
	S1(SYS_chdir, "/");
	puts_("\n*** msh: marble bring-up shell, PID 1 (help for commands) ***\n");
	for (;;) {
		prompt();
		long n = S3(SYS_read, 0, line, sizeof(line) - 1);
		if (n <= 0) {
			cmd_sleep(1);   /* console closed or EOF: keep PID 1 alive */
			continue;
		}
		line[n] = 0;
		int argc = 0;
		for (char *p = line; *p && argc < 16;) {
			while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') {
				*p++ = 0;
			}
			if (!*p) {
				break;
			}
			argv[argc++] = p;
			while (*p && *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r') {
				p++;
			}
		}
		argv[argc] = 0;
		if (argc) {
			dispatch(argc, argv);
		}
	}
}

/* The kernel enters with sp at argc, not 16-byte aligned: align, then C. */
__asm__(".globl _start\n"
    ".p2align 2\n"
    "_start:\n"
    "\tmov x9, sp\n"
    "\tand x9, x9, #~15\n"
    "\tmov sp, x9\n"
    "\tbl _cmain\n"
    "\tb .\n");
