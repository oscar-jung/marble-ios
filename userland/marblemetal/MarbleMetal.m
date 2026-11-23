/*
 * MarbleMetal probe bundle (docs/gpu-plan.md G3).
 *
 * Metal loads /System/Library/Extensions/<MetalPluginName>.bundle for the
 * IOAcceleratorES service (xnu/marble-patches/1016: MarbleAccelerator,
 * boot-arg marblemetal=1). Its getMetalPluginClassForService keeps the class
 * only if it is a _MTLDevice subclass; MTLAddDevice then asserts that the
 * device conforms to MTLDevice and MTLDeviceSPI (metal-1..4).
 *
 * The device and every object it hands out answer every message they do not
 * implement: on first use of a selector the class looks its type up in the
 * Metal protocols it conforms to (_protocol_getMethodTypeEncoding, extended
 * types) and adds a typed stub that logs the call and returns
 *   - id<MTLxxx>: a new probe object conforming to MTLxxx (so call chains
 *     like newCommandQueue -> commandBuffer -> ... continue)
 *   - NSString: a fixed string; other objects: nil
 *   - integers: a plausible size/limit picked from the selector name
 *   - BOOL: NO except a few (hasUnifiedMemory ...)
 *   - structs: every 64-bit field set to the same plausible value
 * Logs go to stderr, which the SWEET kernel tees to the console:
 *   MMTL <pid> <process>: <class> <+/-selector> <types> -> <value>
 */
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#import <objc/message.h>
#import <Metal/Metal.h>
#import <IOSurface/IOSurfaceRef.h>
#include <stdarg.h>
#include <stdio.h>
#include <unistd.h>
#include <string.h>
#include <stdlib.h>
#include <mach/mach.h>
#include <dlfcn.h>
#include <pthread.h>

extern const char *_protocol_getMethodTypeEncoding(Protocol *proto, SEL sel, BOOL isRequiredMethod,
    BOOL isInstanceMethod);

static void
lg(const char *fmt, ...)
{
	char b[700];
	va_list ap;
	va_start(ap, fmt);
	int n = snprintf(b, sizeof(b), "MMTL %d %s: ", getpid(), getprogname());
	n += vsnprintf(b + n, sizeof(b) - (size_t)n, fmt, ap);
	va_end(ap);
	if (n > (int)sizeof(b) - 2) {
		n = (int)sizeof(b) - 2;
	}
	b[n++] = '\n';
	write(2, b, (size_t)n);
}

/* ---- what to return ---- */

static int
has(const char *s, const char *w)
{
	return strstr(s, w) != NULL;
}

static uint64_t
int_for(const char *sel)
{
	if (has(sel, "registryID")) return 0x100000127ULL;
	if (has(sel, "recommendedMaxWorkingSetSize")) return 3ULL << 30;
	if (has(sel, "ThreadgroupMemoryLength")) return 32768;
	if (has(sel, "maxThreadsPerThreadgroup")) return 1024;
	if (has(sel, "BufferLength") || has(sel, "maxBuffer")) return 1ULL << 30;
	if (has(sel, "TextureWidth") || has(sel, "TextureHeight") || has(sel, "Texture2D") ||
	    has(sel, "TextureDimension")) return 16384;
	if (has(sel, "Alignment") || has(sel, "alignment")) return 256;
	if (has(sel, "SizeInBytes") || has(sel, "TileSize")) return 16384;
	if (has(sel, "Count") || has(sel, "count")) return 16;
	if (has(sel, "Length") || has(sel, "length") || has(sel, "Size") || has(sel, "size")) return 65536;
	if (has(sel, "max")) return 256;
	return 0;
}

static BOOL
bool_for(const char *sel)
{
	return has(sel, "hasUnifiedMemory") || has(sel, "isDepth24Stencil8PixelFormatSupported") ? YES : NO;
}

static Class probe_class_for(Protocol *p);
static id the_device;   /* the MarbleMetalDevice instance: probe objects' -device returns it */

static const char *
skip_qualifiers(const char *t)
{
	while (*t && strchr("rnNoORV", *t)) {
		t++;
	}
	return t;
}

/* "@\"<MTLCommandQueue>\"" -> MTLCommandQueue; "@\"NSString\"" -> NSString (cls) */
static Protocol *
object_protocol(const char *t, char *clsname, size_t n)
{
	clsname[0] = 0;
	if (t[0] != '@' || t[1] != '"') {
		return NULL;
	}
	const char *s = t + 2, *e = strchr(s, '"');
	if (!e) {
		return NULL;
	}
	if (*s == '<') {
		char pn[128];
		size_t k = (size_t)(e - s - 2) < sizeof(pn) - 1 ? (size_t)(e - s - 2) : sizeof(pn) - 1;
		memcpy(pn, s + 1, k);
		pn[k] = 0;
		char *gt = strchr(pn, '>');
		if (gt) {
			*gt = 0;
		}
		Protocol *pr = objc_getProtocol(pn);
		if (!pr) {
			/* no loaded image defines it: an empty protocol, so the chain goes on (untyped stubs) */
			pr = objc_allocateProtocol(pn);
			if (pr) {
				objc_registerProtocol(pr);
			} else {
				pr = objc_getProtocol(pn);
			}
			lg("protocol %s not defined by any loaded image: empty stand-in %s", pn, pr ? "registered" : "FAILED");
		}
		return pr;
	}
	size_t k = (size_t)(e - s) < n - 1 ? (size_t)(e - s) : n - 1;
	memcpy(clsname, s, k);
	clsname[k] = 0;
	return NULL;
}

/* ---- typed stubs ---- */

static void
note(id self, SEL cmd, const char *what)
{
	/* each class/selector pair logs its first 3 calls: encoders run thousands a frame */
	static uint8_t seen[8192];
	uintptr_t k = ((uintptr_t)object_getClass(self) >> 4) * 31 + ((uintptr_t)(const void *)sel_getName(cmd) >> 3);
	uint8_t *c = &seen[(k ^ (k >> 13)) & 8191];
	if (*c >= 3) {
		return;
	}
	(*c)++;
	const char *t = (const char *)objc_getAssociatedObject(object_getClass(self), cmd);
	lg("%s %c%s %s -> %s", class_getName(object_getClass(self)), object_isClass(self) ? '+' : '-',
	    sel_getName(cmd), t ? t : "?", what);
}

static void
stub_void(id self, SEL cmd, ...)
{
	note(self, cmd, "void");
}

static uint64_t
stub_int(id self, SEL cmd, ...)
{
	uint64_t v = int_for(sel_getName(cmd));
	char b[32];
	snprintf(b, sizeof(b), "%llu", (unsigned long long)v);
	note(self, cmd, b);
	return v;
}

static BOOL
stub_bool(id self, SEL cmd, ...)
{
	BOOL v = bool_for(sel_getName(cmd));
	note(self, cmd, v ? "YES" : "NO");
	return v;
}

static double
stub_double(id self, SEL cmd, ...)
{
	note(self, cmd, "0.0");
	return 0.0;
}

static id
stub_nil(id self, SEL cmd, ...)
{
	note(self, cmd, "nil");
	return nil;
}

static id
stub_string(id self, SEL cmd, ...)
{
	note(self, cmd, "@\"marble\"");
	return @"marble";
}

/* id<MTLxxx>: a new probe object for the protocol recorded with the selector */
static id
stub_object(id self, SEL cmd, ...)
{
	char key[200];
	snprintf(key, sizeof(key), "proto:%s", sel_getName(cmd));
	Protocol *p = (__bridge Protocol *)objc_getAssociatedObject(object_getClass(self), sel_registerName(key));
	Class c = p ? probe_class_for(p) : Nil;
	id o;
	if (p && the_device && !strcmp(protocol_getName(p), "MTLDevice")) {
		/* -device of a queue/buffer/...: the real device, not another probe (CA checks they match) */
		note(self, cmd, "the device");
		return the_device;
	}
	o = c ? [[c alloc] init] : nil;
	char b[200];
	snprintf(b, sizeof(b), "new %s %p", c ? class_getName(c) : "nil", (__bridge void *)o);
	note(self, cmd, b);
	return o;
}

typedef struct { uint64_t v[2]; } s16;
typedef struct { uint64_t v[3]; } s24;
typedef struct { uint64_t v[4]; } s32;
typedef struct { uint64_t v[6]; } s48;
typedef struct { uint64_t v[8]; } s64;

#define STRUCT_STUB(T, N) \
static T \
stub_##T(id self, SEL cmd, ...) \
{ \
	T r; \
	uint64_t v = int_for(sel_getName(cmd)); \
	for (int i = 0; i < (N); i++) { \
		r.v[i] = v; \
	} \
	char b[48]; \
	snprintf(b, sizeof(b), "struct %d x %llu", (N), (unsigned long long)v); \
	note(self, cmd, b); \
	return r; \
}
STRUCT_STUB(s16, 2)
STRUCT_STUB(s24, 3)
STRUCT_STUB(s32, 4)
STRUCT_STUB(s48, 6)
STRUCT_STUB(s64, 8)

/* Find sel's types in the class's protocols (instance or class side), pick and add a stub. */
static BOOL
resolve(Class cls, SEL sel, BOOL instance)
{
	const char *types = NULL;
	Class look = instance ? cls : (Class)objc_getAssociatedObject(cls, "base");
	if (!look) {
		look = cls;
	}
	for (Class k = look; k && !types; k = class_getSuperclass(k)) {
		unsigned int n = 0;
		Protocol * __unsafe_unretained *pl = class_copyProtocolList(k, &n);
		for (unsigned int i = 0; i < n && !types; i++) {
			types = _protocol_getMethodTypeEncoding(pl[i], sel, YES, instance);
			if (!types) {
				types = _protocol_getMethodTypeEncoding(pl[i], sel, NO, instance);
			}
		}
		free(pl);
	}
	Class target = instance ? cls : object_getClass(cls);
	const char *t = types ? skip_qualifiers(types) : "?";
	IMP imp = (IMP)stub_nil;
	char clsname[128];
	if (types) {
		switch (t[0]) {
		case 'v': imp = (IMP)stub_void; break;
		case 'c': case 'B': case 'C': imp = (IMP)stub_bool; break;
		case 'q': case 'Q': case 'i': case 'I': case 'l': case 'L': case 's': case 'S':
			imp = (IMP)stub_int; break;
		case 'f': case 'd': imp = (IMP)stub_double; break;
		case '@': {
			Protocol *p = object_protocol(t, clsname, sizeof(clsname));
			if (p) {
				char key[200];
				snprintf(key, sizeof(key), "proto:%s", sel_getName(sel));
				objc_setAssociatedObject(target, sel_registerName(key), (__bridge id)p, OBJC_ASSOCIATION_ASSIGN);
				imp = (IMP)stub_object;
			} else if (!strcmp(clsname, "NSString")) {
				imp = (IMP)stub_string;
			}
			break;
		}
		case '{': {
			NSUInteger size = 0, align = 0;
			@try {
				NSGetSizeAndAlignment(t, &size, &align);
			} @catch (id e) {
				size = 0;
			}
			imp = size <= 8 ? (IMP)stub_int : size <= 16 ? (IMP)stub_s16 : size <= 24 ? (IMP)stub_s24 :
			    size <= 32 ? (IMP)stub_s32 : size <= 48 ? (IMP)stub_s48 : (IMP)stub_s64;
			break;
		}
		default:
			imp = (IMP)stub_nil;
		}
	}
	/* remember the types for the log line (keyed by selector on the class) */
	objc_setAssociatedObject(target, sel, (__bridge id)(void *)strdup(types ? types : "?"), OBJC_ASSOCIATION_ASSIGN);
	lg("%s resolve %c%s %s", class_getName(cls), instance ? '-' : '+', sel_getName(sel), types ? types : "(not in protocols)");
	class_addMethod(target, sel, imp, types ? types : "@@:");
	return YES;
}

/* ---- probe objects: one class per Metal protocol ---- */

@interface MarbleProbe : NSObject
@end

@implementation MarbleProbe
+ (BOOL)resolveInstanceMethod:(SEL)sel
{
	return resolve(self, sel, YES);
}
+ (BOOL)resolveClassMethod:(SEL)sel
{
	return resolve(self, sel, NO);
}
- (BOOL)conformsToProtocol:(Protocol *)p
{
	BOOL r = [super conformsToProtocol:p];
	if (!r) {
		lg("%s -conformsToProtocol:%s -> YES (probe)", class_getName(object_getClass(self)), protocol_getName(p));
	}
	return YES;
}
- (NSString *)description
{
	return [NSString stringWithFormat:@"<%s %p>", class_getName(object_getClass(self)), self];
}
@end

static Class
probe_class_for(Protocol *p)
{
	char name[160];
	snprintf(name, sizeof(name), "MarbleProbe_%s", protocol_getName(p));
	Class c = objc_getClass(name);
	if (c) {
		return c;
	}
	c = objc_allocateClassPair([MarbleProbe class], name, 0);
	if (!c) {
		return objc_getClass(name);
	}
	class_addProtocol(c, p);
	objc_registerClassPair(c);
	lg("probe class %s", name);
	return c;
}


static id
probe_new(const char *proto)
{
	Protocol *p = objc_getProtocol(proto);
	Class c = p ? probe_class_for(p) : Nil;
	return c ? [[c alloc] init] : nil;
}

/* Pipeline/function lookups by name: log the name (G4 needs the list) */
#ifdef MARBLE_MESA
static id new_function(NSString *name, NSString *specialized);
static id new_named_pipeline(NSString *name);
#endif

@interface MarbleProbe (Names)
@end

@implementation MarbleProbe (Names)
- (id)newRenderPipelineStateWithName:(NSString *)name options:(unsigned long)o reflection:(id *)r error:(NSError **)e
{
#ifdef MARBLE_MESA
	return new_named_pipeline(name);
#else
	lg("%s -newRenderPipelineStateWithName:%s options:%lu", class_getName(object_getClass(self)), name.UTF8String, o);
	return probe_new("MTLRenderPipelineState");
#endif
}
- (id)newComputePipelineStateWithName:(NSString *)name options:(unsigned long)o reflection:(id *)r error:(NSError **)e
{
	lg("%s -newComputePipelineStateWithName:%s", class_getName(object_getClass(self)), name.UTF8String);
	return probe_new("MTLComputePipelineState");
}
- (id)newFunctionWithName:(NSString *)name
{
	lg("%s -newFunctionWithName:%s", class_getName(object_getClass(self)), name.UTF8String);
#ifdef MARBLE_MESA
	return new_function(name, nil);
#endif
	return probe_new("MTLFunction");
}
#ifdef MARBLE_MESA
/* R3c-6: CA specializes its uber shaders (fixed_*) with MTLFunctionConstantValues;
 * the host builds those variants (tools/cauber.py) from what is logged here.
 * The values have no public getter: parse -description ("name: X; type: T;
 * value: (v, ..)") into "X=v,.. " and keep it on the function. */
static char fc_key;

static NSString *
constants_of(id cv)
{
	static NSRegularExpression *re;
	if (!re) {
		re = [[NSRegularExpression alloc] initWithPattern:@"name: (\\w+); type: \\w+; value: \\(([^)]*)\\)"
		                                          options:0 error:NULL];
	}
	NSString *d = [cv description];
	NSMutableString *out = [NSMutableString string];
	for (NSTextCheckingResult *m in [re matchesInString:d options:0 range:NSMakeRange(0, d.length)]) {
		NSString *v = [[d substringWithRange:[m rangeAtIndex:2]] stringByReplacingOccurrencesOfString:@" " withString:@""];
		[out appendFormat:@"%@=%@ ", [d substringWithRange:[m rangeAtIndex:1]], v];
	}
	return out;
}

- (id)newFunctionWithDescriptor:(MTLFunctionDescriptor *)d error:(NSError **)e
{
	id f = new_function(d.name, d.specializedName);
	if (f && d.constantValues && [d.name hasPrefix:@"fixed_"]) {
		objc_setAssociatedObject(f, &fc_key, constants_of(d.constantValues), OBJC_ASSOCIATION_RETAIN);
	}
	return f;
}
#endif
- (NSArray *)functionNames
{
	lg("%s -functionNames", class_getName(object_getClass(self)));
	return @[];
}
@end


/* Buffers with real memory: CA writes through -contents (metal-10 crashed on the NULL stub) */
@interface MarbleBuffer : MarbleProbe {
@public
	void *_ptr;
	unsigned long _len;
	BOOL _own;
	void *_res;     /* gallium buffer over _ptr (R3b), NULL when CPU only */
	uint64_t _iova;
	void (^_dealloc)(void *, unsigned long);
	NSString *_label;
}
@end

void mg_resource_free(void *res);
void *mg_shader(int fragment, const char *path);
double mg_now_ms(void);

@implementation MarbleBuffer
+ (void)initialize
{
	Protocol *p = objc_getProtocol("MTLBuffer");
	if (p) {
		class_addProtocol(self, p);
	}
}
- (void *)contents
{
	return _ptr;
}
- (unsigned long)length
{
	return _len;
}
- (unsigned long long)gpuAddress
{
	return _iova ? _iova : (unsigned long long)(uintptr_t)_ptr;
}
- (unsigned long)storageMode
{
	return 0; /* MTLStorageModeShared */
}
- (unsigned long)cpuCacheMode
{
	return 0;
}
- (unsigned long)resourceOptions
{
	return 0;
}
- (NSString *)label
{
	return _label;
}
- (void)setLabel:(NSString *)l
{
	[_label release];
	_label = [l copy];
}
- (void *)galliumResource
{
	return _res;
}
- (void)didModifyRange:(NSRange)r
{
}
- (void)dealloc
{
#ifdef MARBLE_MESA
	if (_res) {
		mg_resource_free(_res);
	}
#endif
	if (_own) {
		free(_ptr);
	}
	if (_dealloc) {
		_dealloc(_ptr, _len);
		[_dealloc release];
	}
	[_label release];
	[super dealloc];
}
@end

#ifdef MARBLE_MESA
#include "MarbleGallium.m"
#else
static id
new_buffer(void *bytes, unsigned long len, BOOL copy, void (^dealloc)(void *, unsigned long))
{
	MarbleBuffer *b = [[MarbleBuffer alloc] init];
	b->_len = len;
	if (copy || !bytes) {
		b->_ptr = calloc(1, len ? len : 1);
		b->_own = YES;
		if (bytes) {
			memcpy(b->_ptr, bytes, len);
		}
	} else {
		b->_ptr = bytes;
		b->_dealloc = dealloc ? [dealloc copy] : nil;
	}
	return b;
}
#endif

/* ---- the device ---- */

/* Metal's plugin class must be a _MTLDevice subclass (getMetalPluginClassForService). */
@interface _MTLDevice : NSObject
@end

int gpusubmit_run(const char *path);
int catest_run(const char *test, const char *vs_path, const char *fs_path);
int mg_open(void);

@interface MarbleMetalDevice : _MTLDevice
@end

@implementation MarbleMetalDevice {
	mach_port_t _port;
}

+ (void)load
{
	/* MTLAddDevice asserts MTLDevice, then MTLDeviceSPI: add every MTLDevice* protocol */
	unsigned int n = 0;
	Protocol * __unsafe_unretained *all = objc_copyProtocolList(&n);
	char names[400] = "";
	size_t used = 0;
	for (unsigned int i = 0; i < n; i++) {
		const char *pn = protocol_getName(all[i]);
		if (strncmp(pn, "MTLDevice", 9) == 0 && class_addProtocol(self, all[i])) {
			used += (size_t)snprintf(names + used, used < sizeof(names) ? sizeof(names) - used : 0, " %s", pn);
		}
	}
	free(all);
	lg("bundle loaded (MarbleMetalDevice), protocols added:%s", names);

	/* G5 R1: replay the bundled capture through the kernel GPU service once */
	static dispatch_once_t once;
	dispatch_once(&once, ^{
		NSString *cap = [[NSBundle bundleWithPath:@"/System/Library/Extensions/MarbleMetal.bundle"]
		    pathForResource:@"gpu" ofType:@"mrpl"];
		if (cap) {
			dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC),
			    dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
				lg("gpu self-test: %s -> %d", cap.UTF8String, gpusubmit_run(cap.UTF8String));
#ifdef MARBLE_MESA
				/* G5 R2: the same CA pipeline through Mesa freedreno on the device */
				NSString *vs = [[NSBundle bundleWithPath:@"/System/Library/Extensions/MarbleMetal.bundle"]
				    pathForResource:@"tds4_vs" ofType:@"nir"];
				NSString *fs = [[NSBundle bundleWithPath:@"/System/Library/Extensions/MarbleMetal.bundle"]
				    pathForResource:@"tds4_fs" ofType:@"nir"];
				if (vs && fs) {
					/* same configuration as the replayed captures (G5-1) */
					setenv("FD_MESA_DEBUG", "sysmem,noubwc,nolrz", 1);
					Dl_info di;
					if (dladdr((const void *)catest_run, &di)) {
						lg("mesa self-test: bundle image at %p (catest_run %p)", di.dli_fbase, (void *)catest_run);
					}
					lg("mesa self-test -> %d", catest_run("tds4", vs.UTF8String, fs.UTF8String));
					/* R3: render target in imported task memory */
					lg("mesa import self-test -> %d", catest_run("tds4i", vs.UTF8String, fs.UTF8String));
					/* R3b: compile every pipeline of the CA pack with ir3 on the device */
					setenv("FD_MESA_DEBUG", "sysmem,noubwc,nolrz,shaderdb,serialc", 1);
					NSString *pack = pack_dir;
					NSDictionary *pl = [NSJSONSerialization JSONObjectWithData:
					    [NSData dataWithContentsOfFile:[pack stringByAppendingPathComponent:@"pipelines.json"]]
					    options:0 error:NULL];
					/* the shared cache CA's pipelines use (MarbleGallium.m): compiled before CA asks */
					pack_load();
					unsigned ok = 0;
					/* the named pipelines CA asks for at start (warm); the rest compile on first use */
					unsigned nwarm = 0;
					for (NSString *name in [pl.allKeys sortedArrayUsingSelector:@selector(compare:)]) {
						if (![pl[name][@"warm"] boolValue]) {
							continue;
						}
						nwarm++;
						NSArray *sh = pack_compile(pl[name][@"pair"]);
						ok += [sh[0] pointerValue] && [sh[1] pointerValue];
					}
					lg("CA pack: %u/%u warm pipelines have shaders (%lu in the pack)", ok, nwarm, (unsigned long)pl.count);
				}
#endif
			});
		}
	});

	/*
	 * Encoder protocols (MTLRenderCommandEncoder, MTLBlitCommandEncoder ...)
	 * are defined only by images that adopt them (AGX driver, RenderBox,
	 * SceneKit); none is loaded in backboardd (metal-9). RenderBox defines
	 * them and has no hardware side effects: load it for the type info.
	 */
	void *rb = dlopen("/System/Library/PrivateFrameworks/RenderBox.framework/RenderBox", RTLD_LAZY);
	lg("RenderBox %s; MTLRenderCommandEncoder %s, MTLBlitCommandEncoder %s", rb ? "loaded" : dlerror(),
	    objc_getProtocol("MTLRenderCommandEncoder") ? "defined" : "missing",
	    objc_getProtocol("MTLBlitCommandEncoder") ? "defined" : "missing");

	/*
	 * _MTLDevice implements many MTLDevice methods itself (abstract: nil or
	 * raise), so resolveInstanceMethod never sees them (metal-7: CA's
	 * new_metal_context got nil from -newCommandQueue). Put a logging stub
	 * on this class for every MTLDevice / MTLDeviceSPI method that it does
	 * not define itself, NSObject's methods excepted.
	 */
	Protocol *nsobj = objc_getProtocol("NSObject");
	unsigned int over = 0;
	for (unsigned int k = 0; k < 2; k++) {
		Protocol *pr = objc_getProtocol(k ? "MTLDeviceSPI" : "MTLDevice");
		for (int req = 0; pr && req < 2; req++) {
			unsigned int m = 0;
			struct objc_method_description *md = protocol_copyMethodDescriptionList(pr, req, YES, &m);
			for (unsigned int i = 0; i < m; i++) {
				SEL sel = md[i].name;
				if (protocol_getMethodDescription(nsobj, sel, YES, YES).name ||
				    protocol_getMethodDescription(nsobj, sel, NO, YES).name) {
					continue;
				}
				Method own = NULL;
				unsigned int cnt = 0;
				Method *ml = class_copyMethodList(self, &cnt);
				for (unsigned int j = 0; j < cnt; j++) {
					if (method_getName(ml[j]) == sel) {
						own = ml[j];
					}
				}
				free(ml);
				if (!own && resolve(self, sel, YES)) {
					over++;
				}
			}
			free(md);
		}
	}
	lg("MarbleMetalDevice: %u protocol methods stubbed", over);
}

+ (BOOL)resolveInstanceMethod:(SEL)sel
{
	return resolve(self, sel, YES);
}

+ (BOOL)resolveClassMethod:(SEL)sel
{
	return resolve(self, sel, NO);
}

/* Metal asks the plugin class for its bundle (metal-1) */
+ (NSBundle *)bundleForClass
{
	/* not [NSBundle bundleForClass:], which asks +bundleForClass again (metal-6: stack overflow) */
	lg("MarbleMetalDevice +bundleForClass -> bundle");
	return [NSBundle bundleWithPath:@"/System/Library/Extensions/MarbleMetal.bundle"];
}

- (instancetype)initWithAcceleratorPort:(mach_port_t)port
{
	/* -[_MTLDevice initWithAcceleratorPort:] is abstract (raises, metal-2) */
	if ((self = [super init])) {
		_port = port;
		the_device = self;
	}
	lg("MarbleMetalDevice -initWithAcceleratorPort:%u -> %p", port, self);
	return self;
}


/* ---- argument logging for the calls that decide the shader path (G4) ---- */

- (id)newPipelineLibraryWithFilePath:(NSString *)path error:(NSError **)err
{
	lg("MarbleMetalDevice -newPipelineLibraryWithFilePath:%s", path.UTF8String);
	return probe_new("MTLPipelineLibrarySPI");
}

- (id)newLibraryWithFile:(NSString *)path error:(NSError **)err
{
	lg("MarbleMetalDevice -newLibraryWithFile:%s", path.UTF8String);
	return probe_new("MTLLibrary");
}

- (id)newLibraryWithURL:(NSURL *)url error:(NSError **)err
{
	lg("MarbleMetalDevice -newLibraryWithURL:%s", url.absoluteString.UTF8String);
	return probe_new("MTLLibrary");
}

#ifdef MARBLE_MESA
/* ---- R3b: real objects on gallium (MarbleGallium.m) ---- */

- (id)newTextureWithDescriptor:(MTLTextureDescriptor *)d
{
	return new_texture(d);
}

- (id)newTextureWithDescriptor:(MTLTextureDescriptor *)d iosurface:(IOSurfaceRef)s plane:(unsigned long)plane
{
	return new_iosurface_texture(d, s, plane);
}

- (id)newSamplerStateWithDescriptor:(MTLSamplerDescriptor *)d
{
	return new_sampler(d);
}

- (id)newCommandQueue
{
	return [[MarbleQueue alloc] init];
}

- (id)newCommandQueueWithMaxCommandBufferCount:(unsigned long)n
{
	return [[MarbleQueue alloc] init];
}

- (id)newCommandQueueWithDescriptor:(id)d
{
	return [[MarbleQueue alloc] init];
}

- (id)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)d error:(NSError **)e
{
	return new_pipeline(d);
}

- (id)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)d options:(unsigned long)o
    reflection:(id *)r error:(NSError **)e
{
	if (r) {
		*r = nil;
	}
	return new_pipeline(d);
}

- (void)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)d
    completionHandler:(void (^)(id, NSError *))h
{
	id p = new_pipeline(d);
	h(p, nil);
	[p release];
}

- (void)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor *)d options:(unsigned long)o
    completionHandler:(void (^)(id, id, NSError *))h
{
	id p = new_pipeline(d);
	h(p, nil, nil);
	[p release];
}
#else
- (id)newTextureWithDescriptor:(id)d
{
	lg("MarbleMetalDevice -newTextureWithDescriptor: %s", [[d description] UTF8String]);
	return probe_new("MTLTexture");
}
#endif

- (id)newBufferWithLength:(unsigned long)len options:(unsigned long)opt
{
	lg("MarbleMetalDevice -newBufferWithLength:%lu options:%lx", len, opt);
	return new_buffer(NULL, len, YES, nil);
}

- (id)newBufferWithBytes:(const void *)bytes length:(unsigned long)len options:(unsigned long)opt
{
	lg("MarbleMetalDevice -newBufferWithBytes:length:%lu options:%lx", len, opt);
	return new_buffer((void *)bytes, len, YES, nil);
}

- (id)newBufferWithBytesNoCopy:(void *)bytes length:(unsigned long)len options:(unsigned long)opt
    deallocator:(void (^)(void *, unsigned long))d
{
	lg("MarbleMetalDevice -newBufferWithBytesNoCopy:%p length:%lu options:%lx", bytes, len, opt);
	return new_buffer(bytes, len, NO, d);
}

/*
 * GPU family: answer as the A11 (Apple4) the iOS userland expects. MPS
 * (SpringBoard / Siri UI's MPSImageGaussianBlur) refuses a device it cannot
 * classify ("Failed to get MPSDevice", sb-1).
 */
- (BOOL)supportsFamily:(long)family
{
	BOOL r = (family >= 1001 && family <= 1004) || family == 3001 || family == 3002;
	lg("MarbleMetalDevice -supportsFamily:%ld -> %s", family, r ? "YES" : "NO");
	return r;
}

- (BOOL)supportsFeatureSet:(unsigned long)fs
{
	BOOL r = fs < 16;       /* MTLFeatureSet_iOS_GPUFamily1..4 versions */
	lg("MarbleMetalDevice -supportsFeatureSet:%lu -> %s", fs, r ? "YES" : "NO");
	return r;
}

- (NSString *)name
{
	lg("MarbleMetalDevice -name");
	return @"Adreno 725 (marble probe)";
}

- (NSString *)description
{
	return @"<MarbleMetalDevice probe>";
}
@end
