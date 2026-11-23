/*
 * MarbleMetal objects on gallium (docs/gpu-plan.md G5 R3b), included by
 * MarbleMetal.m when Mesa is linked in (MARBLE_MESA).
 *
 *   MarbleBuffer        page-aligned task memory imported into the GPU
 *                       (R3a path): -contents is CPU memory, -gpuAddress
 *                       its GPU VA; NoCopy buffers import the caller's pages
 *   MarbleTexture       gallium texture (tiled), or imported linear memory
 *                       for IOSurface planes and buffer-backed textures
 *   MarbleSampler       gallium sampler CSO
 *   MarbleQueue /
 *   MarbleCommandBuffer commit = gallium flush + fence; a serial queue waits
 *                       the fence and runs completed handlers
 *   MarbleFunction /
 *   MarblePipeline      functions remember their names; pipelines find
 *                       their shaders in the CA pack (tools/capack.py) by
 *                       label, else by (vertex, fragment) function names
 *
 *   MarbleRenderEncoder state in a struct mg_state, applied to gallium per
 *                       draw (tools/mesa-ios/marble/mgdraw.c, R3c)
 *
 * Blit encoders are still probes. Everything else these classes do not
 * implement falls to the probe stubs.
 */

#include "mgpu.h"

#define MG_PAGE 16384UL

static void
add_protocol(Class c, const char *name)
{
	Protocol *p = objc_getProtocol(name);
	if (p) {
		class_addProtocol(c, p);
	}
}

/* ---- statistics, logged every 64 command buffers ---- */

static volatile unsigned st_buffers, st_buffer_bytes, st_textures, st_imports, st_cbs, st_unknown_formats;

/* R3d: time inside the mgpu calls, summed per kind, logged with cb_timing */
enum { PF_DRAW, PF_BUFIMPORT, PF_TEXIMPORT, PF_TEXNEW, PF_VIEW, PF_UPLOAD, PF_PASS, PF_N };
static const char *const pf_name[PF_N] = { "draw", "bufimport", "teximport", "texnew", "view", "upload", "pass" };
static double pf_ms[PF_N];
static unsigned pf_n[PF_N];
static pthread_mutex_t pf_lock = PTHREAD_MUTEX_INITIALIZER;
static void
pf_add(int k, double t0)
{
	double dt = mg_now_ms() - t0;
	pthread_mutex_lock(&pf_lock);
	pf_ms[k] += dt;
	pf_n[k]++;
	pthread_mutex_unlock(&pf_lock);
}
#define PF(k, stmt) do { double pf_t0 = mg_now_ms(); stmt; pf_add(k, pf_t0); } while (0)

/* ---- buffers ---- */

/* page-aligned task memory the GPU sees (the IOSurface path, R3a) */
static BOOL
buffer_gpu(MarbleBuffer *b)
{
	PF(PF_BUFIMPORT, b->_res = mg_buffer_import(b->_ptr, (b->_len + MG_PAGE - 1) & ~(MG_PAGE - 1), &b->_iova));
	if (!b->_res) {
		lg("MarbleBuffer: import of %p+%lu failed", b->_ptr, b->_len);
	}
	return b->_res != NULL;
}

static id
new_buffer(void *bytes, unsigned long len, BOOL copy, void (^dealloc)(void *, unsigned long))
{
	MarbleBuffer *b = [[MarbleBuffer alloc] init];
	b->_len = len;
	if (copy || !bytes) {
		size_t sz = (len + MG_PAGE - 1) & ~(MG_PAGE - 1);
		if (posix_memalign(&b->_ptr, MG_PAGE, sz ? sz : MG_PAGE)) {
			[b release];
			return nil;
		}
		memset(b->_ptr, 0, sz ? sz : MG_PAGE);
		b->_own = YES;
		if (bytes) {
			memcpy(b->_ptr, bytes, len);
		}
	} else {
		b->_ptr = bytes;
		b->_dealloc = dealloc ? [dealloc copy] : nil;
		if ((uintptr_t)bytes & (MG_PAGE - 1)) {
			lg("MarbleBuffer: NoCopy %p is not page aligned: CPU only", bytes);
			return b;
		}
	}
	buffer_gpu(b);
	__sync_fetch_and_add(&st_buffers, 1);
	__sync_fetch_and_add(&st_buffer_bytes, (unsigned)(len >> 10));
	return b;
}

/* ---- textures ---- */

typedef struct {
	unsigned long x, y, z;
} MGOrigin;
typedef struct {
	unsigned long w, h, d;
} MGSize;
typedef struct {
	MGOrigin o;
	MGSize s;
} MGRegion;

@interface MarbleTexture : MarbleProbe {
@public
	void *_res;
	unsigned long _format, _type, _w, _h, _d, _layers, _levels, _samples, _usage, _storage;
	IOSurfaceRef _surface;
	unsigned long _plane;
	id _buffer; /* backing MTLBuffer of a linear texture */
	NSString *_label;
	void *_view; /* sampler view, made on first use */
}
@end

@implementation MarbleTexture
+ (void)initialize
{
	add_protocol(self, "MTLTexture");
	add_protocol(self, "MTLTextureSPI");
}
- (unsigned long)width { return _w; }
- (unsigned long)height { return _h; }
- (unsigned long)depth { return _d; }
- (unsigned long)pixelFormat { return _format; }
- (unsigned long)textureType { return _type; }
- (unsigned long)mipmapLevelCount { return _levels; }
- (unsigned long)arrayLength { return _layers; }
- (unsigned long)sampleCount { return _samples; }
- (unsigned long)usage { return _usage; }
- (unsigned long)storageMode { return _storage; }
- (unsigned long)cpuCacheMode { return 0; }
- (unsigned long)hazardTrackingMode { return 1; }
- (unsigned long)resourceOptions { return (_storage << 4); }
- (unsigned long)protectionOptions { return 0; }
- (BOOL)isFramebufferOnly { return NO; }
- (BOOL)isShareable { return NO; }
- (IOSurfaceRef)iosurface { return _surface; }
- (unsigned long)iosurfacePlane { return _plane; }
- (id)buffer { return _buffer; }
- (id)parentTexture { return nil; }
- (id)rootResource { return self; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)l
{
	[_label release];
	_label = [l copy];
}
- (void *)galliumResource { return _res; }
- (void *)galliumView
{
	@synchronized(self) {
		if (!_view && _res) {
			PF(PF_VIEW, _view = mg_view(_res));
		}
	}
	return _view;
}

- (void)replaceRegion:(MGRegion)r mipmapLevel:(unsigned long)level slice:(unsigned long)slice
    withBytes:(const void *)bytes bytesPerRow:(unsigned long)bpr bytesPerImage:(unsigned long)bpi
{
	if (!_res || !bytes) {
		lg("MarbleTexture %p: replaceRegion without a GPU resource", self);
		return;
	}
	double up_t0 = mg_now_ms();
	mg_texture_upload(_res, (unsigned)level, (unsigned)slice, (unsigned)r.o.x, (unsigned)r.o.y, (unsigned)r.o.z,
	    (unsigned)r.s.w, (unsigned)r.s.h, (unsigned)r.s.d, bytes, (unsigned)bpr, (unsigned)bpi);
	pf_add(PF_UPLOAD, up_t0);
}
- (void)replaceRegion:(MGRegion)r mipmapLevel:(unsigned long)level withBytes:(const void *)bytes
    bytesPerRow:(unsigned long)bpr
{
	[self replaceRegion:r mipmapLevel:level slice:0 withBytes:bytes bytesPerRow:bpr bytesPerImage:bpr * r.s.h];
}
- (void)dealloc
{
	if (_view) {
		mg_view_free(_view);
	}
	if (_res) {
		mg_resource_free(_res);
	}
	if (_surface) {
		CFRelease(_surface);
	}
	[_buffer release];
	[_label release];
	[super dealloc];
}
@end

static MarbleTexture *
texture_shell(MTLTextureDescriptor *d)
{
	MarbleTexture *t = [[MarbleTexture alloc] init];
	t->_format = d.pixelFormat;
	t->_type = d.textureType;
	t->_w = d.width;
	t->_h = d.height;
	t->_d = d.depth;
	t->_layers = d.arrayLength;
	t->_levels = d.mipmapLevelCount;
	t->_samples = d.sampleCount;
	t->_usage = d.usage;
	t->_storage = d.storageMode;
	if (!mg_format((unsigned)t->_format)) {
		unsigned n = __sync_add_and_fetch(&st_unknown_formats, 1);
		if (n <= 16) {
			lg("MarbleTexture: MTLPixelFormat %lu not supported yet (%lux%lu)", t->_format, t->_w, t->_h);
		}
	}
	return t;
}

static id
new_texture(MTLTextureDescriptor *d)
{
	MarbleTexture *t = texture_shell(d);
	/* MTLTextureUsageRenderTarget = 4 */
	PF(PF_TEXNEW, t->_res = mg_texture_new((unsigned)t->_format, (unsigned)t->_type, (unsigned)t->_w, (unsigned)t->_h,
	    (unsigned)t->_d, (unsigned)t->_layers, (unsigned)t->_levels, (unsigned)t->_samples, (t->_usage & 4) != 0));
	__sync_fetch_and_add(&st_textures, 1);
	return t;
}

/* linear memory (IOSurface plane, MTLBuffer) as a texture: import when page aligned */
static void
texture_over(MarbleTexture *t, void *ptr, size_t size, unsigned long stride)
{
	if (!ptr) {
		return;
	}
	/* mg_texture_import takes the pages ptr starts in and uses the offset inside them */
	PF(PF_TEXIMPORT, t->_res = mg_texture_import(ptr, size, (unsigned)t->_format, (unsigned)t->_w, (unsigned)t->_h,
	    (unsigned)stride, t->_surface ? IOSurfaceGetID(t->_surface) : 0));
	if (!t->_res) {
		lg("MarbleTexture: import %p %lux%lu fmt %lu stride %lu failed", ptr, t->_w, t->_h, t->_format, stride);
	}
	__sync_fetch_and_add(&st_imports, 1);
}

static id
new_iosurface_texture(MTLTextureDescriptor *d, IOSurfaceRef s, unsigned long plane)
{
	MarbleTexture *t = texture_shell(d);
	t->_surface = (IOSurfaceRef)CFRetain(s);
	t->_plane = plane;
	size_t planes = IOSurfaceGetPlaneCount(s);
	void *base = planes ? IOSurfaceGetBaseAddressOfPlane(s, plane) : IOSurfaceGetBaseAddress(s);
	size_t stride = planes ? IOSurfaceGetBytesPerRowOfPlane(s, plane) : IOSurfaceGetBytesPerRow(s);
	size_t h = planes ? IOSurfaceGetHeightOfPlane(s, plane) : IOSurfaceGetHeight(s);
	if (!stride || !base) {
		OSType pf = IOSurfaceGetPixelFormat(s);
		lg("MarbleTexture: IOSurface %u '%c%c%c%c' %zux%zu planes %zu bpe %zu alloc %zu: no linear plane %lu", IOSurfaceGetID(s),
		    (char)(pf >> 24), (char)(pf >> 16), (char)(pf >> 8), (char)pf, IOSurfaceGetWidth(s), IOSurfaceGetHeight(s),
		    planes, IOSurfaceGetBytesPerElement(s), IOSurfaceGetAllocSize(s), plane);
		/* R3c-8: what is it? per-plane layout and (private) compression type */
		static int (*ctype)(IOSurfaceRef, size_t);
		if (!ctype) {
			ctype = (int (*)(IOSurfaceRef, size_t))dlsym(RTLD_DEFAULT, "IOSurfaceGetCompressionTypeOfPlane");
		}
		for (size_t i = 0; i < planes; i++) {
			void *pb = IOSurfaceGetBaseAddressOfPlane(s, i);
			lg("MarbleTexture:   plane %zu %zux%zu bpe %zu bpr %zu elem %zux%zu off %#lx size %zu ctype %d", i,
			    IOSurfaceGetWidthOfPlane(s, i), IOSurfaceGetHeightOfPlane(s, i), IOSurfaceGetBytesPerElementOfPlane(s, i),
			    IOSurfaceGetBytesPerRowOfPlane(s, i), IOSurfaceGetElementWidthOfPlane(s, i),
			    IOSurfaceGetElementHeightOfPlane(s, i),
			    pb ? (unsigned long)((char *)pb - (char *)IOSurfaceGetBaseAddress(s)) : 0xffffffffUL,
			    (size_t)0, ctype ? ctype(s, i) : -1);
		}
		return t;
	}
	texture_over(t, base, stride * h, stride);
	return t;
}

/* ---- samplers ---- */

@interface MarbleSampler : MarbleProbe {
@public
	void *_cso;
	NSString *_label;
}
@end

@implementation MarbleSampler
+ (void)initialize
{
	add_protocol(self, "MTLSamplerState");
	add_protocol(self, "MTLSamplerStateSPI");
}
- (NSString *)label { return _label; }
- (void *)galliumSampler { return _cso; }
@end

static id
new_sampler(MTLSamplerDescriptor *d)
{
	MarbleSampler *s = [[MarbleSampler alloc] init];
	s->_cso = mg_sampler_new((unsigned)d.minFilter, (unsigned)d.magFilter, (unsigned)d.mipFilter,
	    (unsigned)d.sAddressMode, (unsigned)d.tAddressMode, (unsigned)d.rAddressMode, d.lodMinClamp, d.lodMaxClamp,
	    (unsigned)d.maxAnisotropy, d.normalizedCoordinates);
	s->_label = [d.label copy];
	return s;
}

/* ---- command queue and buffers ---- */

@interface MarbleCommandBuffer : MarbleProbe {
@public
	id _queue;
	long _status;
	NSMutableArray *_scheduled, *_completed;
	dispatch_group_t _done;
	BOOL _submitted;
	double _t_create, _t_commit, _t_flushed, _t_done;
	NSString *_label;
}
@end

@interface MarbleQueue : MarbleProbe {
@public
	dispatch_queue_t _completion;
	NSString *_label;
}
@end

@implementation MarbleQueue
+ (void)initialize
{
	add_protocol(self, "MTLCommandQueue");
	add_protocol(self, "MTLCommandQueueSPI");
}
- (instancetype)init
{
	if ((self = [super init])) {
		_completion = dispatch_queue_create("org.marble.metal.completion", DISPATCH_QUEUE_SERIAL);
	}
	return self;
}
- (id)device { return the_device; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)l
{
	[_label release];
	_label = [l copy];
}
- (id)commandBuffer
{
	MarbleCommandBuffer *cb = [[MarbleCommandBuffer alloc] init];
	cb->_queue = [self retain];
	cb->_scheduled = [[NSMutableArray alloc] init];
	cb->_completed = [[NSMutableArray alloc] init];
	cb->_done = dispatch_group_create();
	dispatch_group_enter(cb->_done);
	cb->_t_create = mg_now_ms();
	return [cb autorelease];
}
- (id)commandBufferWithUnretainedReferences
{
	return [self commandBuffer];
}
- (id)commandBufferWithDescriptor:(id)d
{
	return [self commandBuffer];
}
@end

/*
 * Where a frame's time goes (R3d): per command buffer, encode = creation to
 * commit (CA building it on the CPU), flush = mg_flush (gallium flush +
 * kernel submit), gpu = flush to fence signalled. Averages every 2 s.
 */
static void
cb_timing(MarbleCommandBuffer *cb)
{
	static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
	static double t0, enc, fl, gpu, gmax;
	static unsigned n;
	double now = cb->_t_done;
	pthread_mutex_lock(&m);
	if (!t0) {
		t0 = now;
	}
	n++;
	enc += cb->_t_commit - cb->_t_create;
	fl += cb->_t_flushed - cb->_t_commit;
	double g = cb->_t_done - cb->_t_flushed;
	gpu += g;
	gmax = g > gmax ? g : gmax;
	if (now - t0 >= 2000) {
		lg("MarbleMetal: %.1f command buffers/s, avg ms: encode %.2f flush %.2f gpu %.2f (max %.2f)", n * 1000.0 / (now - t0),
		    enc / n, fl / n, gpu / n, gmax);
		char b[400];
		size_t o = 0;
		pthread_mutex_lock(&pf_lock);
		for (int k = 0; k < PF_N; k++) {
			o += (size_t)snprintf(b + o, sizeof(b) - o, " %s %u/%.1fms", pf_name[k], pf_n[k], pf_ms[k]);
			pf_ms[k] = 0;
			pf_n[k] = 0;
		}
		pthread_mutex_unlock(&pf_lock);
		lg("MarbleMetal: in mgpu over %.1f s:%s", (now - t0) / 1000, b);
		double dp[7];
		mg_draw_prof(dp);
		lg("MarbleMetal: mg_draw %.0f draws: lock %.1f state %.1f vb %.1f bind %.1f draw_vbo %.1f ms, %.0f temp vbs", dp[5],
		    dp[0], dp[1], dp[2], dp[3], dp[4], dp[6]);
		extern void marbledrm_submit_prof(double out[2]);
		double sp[2];
		marbledrm_submit_prof(sp);
		lg("MarbleMetal: %.0f kernel submits, %.1f ms in them", sp[0], sp[1]);
		t0 = now;
		n = 0;
		enc = fl = gpu = gmax = 0;
	}
	pthread_mutex_unlock(&m);
}

@implementation MarbleCommandBuffer
+ (void)initialize
{
	add_protocol(self, "MTLCommandBuffer");
	add_protocol(self, "MTLCommandBufferSPI");
}
- (id)device { return the_device; }
- (id)commandQueue { return _queue; }
- (long)status { return _status; }
- (id)error { return nil; }
- (unsigned long)errorOptions { return 0; }
- (BOOL)retainedReferences { return YES; }
- (double)GPUStartTime { return _t_commit / 1e3; }
- (double)GPUEndTime { return _t_done / 1e3; }
- (double)kernelStartTime { return _t_commit / 1e3; }
- (double)kernelEndTime { return _t_commit / 1e3; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)l
{
	[_label release];
	_label = [l copy];
}
- (void)addScheduledHandler:(void (^)(id))h
{
	@synchronized(self) {
		if (_status >= 3) {
			h(self);
		} else {
			[_scheduled addObject:[[h copy] autorelease]];
		}
	}
}
- (void)addCompletedHandler:(void (^)(id))h
{
	BOOL now = NO;
	@synchronized(self) {
		if (_status >= 4) {
			now = YES;
		} else {
			[_completed addObject:[[h copy] autorelease]];
		}
	}
	if (now) {
		h(self);
	}
}
- (void)enqueue
{
	if (_status == 0) {
		_status = 1;
	}
}
- (void)commit
{
	if (_submitted) {
		return;
	}
	_submitted = YES;
	_status = 2;
	_t_commit = mg_now_ms();
	void *fence = mg_flush();
	_t_flushed = mg_now_ms();
	NSArray *sched;
	@synchronized(self) {
		_status = 3;
		sched = [_scheduled copy];
		[_scheduled removeAllObjects];
	}
	for (void (^h)(id) in sched) {
		h(self);
	}
	[sched release];
	unsigned n = __sync_add_and_fetch(&st_cbs, 1);
	if (n == 1 || n % 64 == 0) {
		lg("MarbleMetal: %u command buffers, %u buffers (%u KiB), %u textures, %u imports, %u unknown formats", n,
		    st_buffers, st_buffer_bytes, st_textures, st_imports, st_unknown_formats);
	}
	[self retain];
	dispatch_async(((MarbleQueue *)_queue)->_completion, ^{
		if (!mg_fence_wait(fence, 2000000000ULL)) {
			lg("MarbleCommandBuffer %p: fence wait timed out", self);
		}
		if (fence) {
			mg_fence_free(fence);
		}
		NSArray *done;
		@synchronized(self) {
			_t_done = mg_now_ms();
			_status = 4;
		}
		cb_timing(self);
		@synchronized(self) {
			done = [_completed copy];
			[_completed removeAllObjects];
		}
		for (void (^h)(id) in done) {
			h(self);
		}
		[done release];
		dispatch_group_leave(_done);
		[self release];
	});
}
- (void)commitAndWaitUntilSubmitted
{
	[self commit];
}
- (void)waitUntilScheduled
{
}
- (void)waitUntilCompleted
{
	if (_submitted) {
		dispatch_group_wait(_done, DISPATCH_TIME_FOREVER);
	}
}
- (void)dealloc
{
	if (!_submitted) {
		dispatch_group_leave(_done);
	}
	dispatch_release(_done);
	[_scheduled release];
	[_completed release];
	[_queue release];
	[_label release];
	[super dealloc];
}
@end

/* ---- functions and pipelines ---- */

@interface MarbleFunction : MarbleProbe {
@public
	NSString *_name;
	unsigned long _type; /* MTLFunctionType: 1 vertex, 2 fragment */
	NSString *_label;
}
@end

@implementation MarbleFunction
+ (void)initialize
{
	add_protocol(self, "MTLFunction");
	add_protocol(self, "MTLFunctionSPI");
}
- (NSString *)name { return _name; }
- (unsigned long)functionType { return _type; }
- (id)device { return the_device; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)l
{
	[_label release];
	_label = [l copy];
}
- (NSString *)description
{
	return [NSString stringWithFormat:@"<MarbleFunction %@>", _name];
}
@end

static NSDictionary *pack;       /* pipelines.json */
static NSMutableDictionary *pack_by_functions; /* "vertex fragment" -> pipeline name */
static NSMutableDictionary *pack_by_key;       /* descriptor label key (capack.py label_key) -> pipeline name */
static NSMutableDictionary *pack_shaders;      /* pair -> @[vs cso, fs cso] as NSValue */
static NSMutableSet *pack_vertex;              /* vertex function names */
static NSMutableDictionary *pack_consts;       /* "p<N>.vs" -> module constant data */
static NSString *const pack_dir = @"/System/Library/Extensions/MarbleMetal.bundle/capack";

static void
pack_load(void)
{
	static dispatch_once_t once;
	dispatch_once(&once, ^{
		NSData *j = [NSData dataWithContentsOfFile:[pack_dir stringByAppendingPathComponent:@"pipelines.json"]];
		pack = j ? [[NSJSONSerialization JSONObjectWithData:j options:0 error:NULL] retain] : nil;
		pack_by_functions = [[NSMutableDictionary alloc] init];
		pack_by_key = [[NSMutableDictionary alloc] init];
		pack_shaders = [[NSMutableDictionary alloc] init];
		pack_vertex = [[NSMutableSet alloc] init];
		pack_consts = [[NSMutableDictionary alloc] init];
		for (NSString *name in pack) {
			NSString *key = pack[name][@"key"];
			if (key) {
				pack_by_key[key] = name;
			}
			NSArray *f = pack[name][@"functions"];
			/* uber variants (tools/cauber.py) share their function pair: by label only */
			if (f.count == 2 && !pack[name][@"constants"]) {
				pack_by_functions[[NSString stringWithFormat:@"%@ %@", f[0], f[1]]] = name;
				[pack_vertex addObject:f[0]];
			}
		}
		lg("CA pack: %lu pipelines, %lu by label, %lu by function pair", (unsigned long)pack.count,
		    (unsigned long)pack_by_key.count, (unsigned long)pack_by_functions.count);
	});
}

/* the pair's gallium shaders, compiled on first use and kept */
static NSArray *
pack_compile(NSNumber *pair)
{
	@synchronized(pack_shaders) {
		NSArray *s = pack_shaders[pair];
		if (!s) {
			double t0 = mg_now_ms();
			void *v = mg_shader(0, [pack_dir stringByAppendingFormat:@"/p%@.vs.nir", pair].UTF8String);
			void *f = mg_shader(1, [pack_dir stringByAppendingFormat:@"/p%@.fs.nir", pair].UTF8String);
			lg("CA pack: pair %d compiled in %.0f ms (vs %p fs %p)", pair.intValue, mg_now_ms() - t0, v, f);
			s = @[ [NSValue valueWithPointer:v], [NSValue valueWithPointer:f] ];
			pack_shaders[pair] = s;
		}
		return s;
	}
}

@interface MarblePipeline : MarbleProbe {
@public
	NSString *_name; /* pack pipeline, nil when not found */
	NSDictionary *_entry;
	void *_vs, *_fs;
	NSString *_label;
	unsigned long _formats[8];
	void *_mg;       /* mg_pipeline_new */
	uint32_t _ubos[2], _dev[2];
	NSData *_const[2];
}
@end

@implementation MarblePipeline
+ (void)initialize
{
	add_protocol(self, "MTLRenderPipelineState");
	add_protocol(self, "MTLRenderPipelineStateSPI");
}
- (id)device { return the_device; }
- (NSString *)label { return _label; }
- (BOOL)supportIndirectCommandBuffers { return NO; }
- (unsigned long)gpuResourceID { return (unsigned long)(uintptr_t)self; }
@end

static NSString *
function_name(id f)
{
	if ([f isKindOfClass:[MarbleFunction class]]) {
		return ((MarbleFunction *)f)->_name;
	}
	return nil;
}

/* MTLRenderPipelineDescriptor -> mg_pipeline_desc; the pack's vertex layout when the descriptor has none */
static void *
pipeline_gallium(MarblePipeline *p, MTLRenderPipelineDescriptor *d)
{
	struct mg_pipeline_desc pd;
	memset(&pd, 0, sizeof(pd));
	MTLVertexDescriptor *vd = d.vertexDescriptor;
	BOOL have_vd = NO;
	for (unsigned i = 0; vd && i < 31; i++) {          /* Metal: attribute index < 31 */
		MTLVertexAttributeDescriptor *a = vd.attributes[i];
		if (a.format) {
			pd.attr[i] = (struct mg_attr){ (unsigned)a.format, (unsigned)a.offset, (unsigned)a.bufferIndex };
			have_vd = YES;
		}
	}
	for (unsigned i = 0; have_vd && i < MG_MAX_BUFFERS; i++) {
		MTLVertexBufferLayoutDescriptor *l = vd.layouts[i];
		pd.layout[i] = (struct mg_layout){ (unsigned)l.stride, (unsigned)l.stepFunction, (unsigned)l.stepRate };
	}
	if (!have_vd) {
		for (NSDictionary *a in p->_entry[@"attributes"]) {
			unsigned i = [a[@"index"] unsignedIntValue];
			if (i < MG_MAX_ATTRIBS) {
				pd.attr[i] = (struct mg_attr){ [a[@"format"] unsignedIntValue], [a[@"offset"] unsignedIntValue],
					[a[@"buffer"] unsignedIntValue] };
			}
		}
		for (NSDictionary *l in p->_entry[@"layouts"]) {
			unsigned b = [l[@"buffer"] unsignedIntValue];
			if (b < MG_MAX_BUFFERS) {
				pd.layout[b] = (struct mg_layout){ [l[@"stride"] unsignedIntValue], [l[@"step_function"] unsignedIntValue], 1 };
			}
		}
	}
	for (NSDictionary *c in d ? nil : p->_entry[@"colors"]) {
		unsigned i = [c[@"index"] unsignedIntValue];
		if (i < MG_MAX_RT) {
			pd.rt[i] = (struct mg_rt){ [c[@"format"] unsignedIntValue], [c[@"blending"] unsignedIntValue],
				[c[@"src_rgb"] unsignedIntValue], [c[@"dst_rgb"] unsignedIntValue], [c[@"rgb_op"] unsignedIntValue],
				[c[@"src_alpha"] unsignedIntValue], [c[@"dst_alpha"] unsignedIntValue], [c[@"alpha_op"] unsignedIntValue],
				[c[@"write_mask"] unsignedIntValue] };
		}
	}
	for (unsigned i = 0; d && i < MG_MAX_RT; i++) {
		MTLRenderPipelineColorAttachmentDescriptor *c = d.colorAttachments[i];
		if (!c.pixelFormat) {
			continue;
		}
		pd.rt[i] = (struct mg_rt){ (unsigned)c.pixelFormat, c.blendingEnabled, (unsigned)c.sourceRGBBlendFactor,
			(unsigned)c.destinationRGBBlendFactor, (unsigned)c.rgbBlendOperation, (unsigned)c.sourceAlphaBlendFactor,
			(unsigned)c.destinationAlphaBlendFactor, (unsigned)c.alphaBlendOperation, (unsigned)c.writeMask };
	}
	return mg_pipeline_new(p->_vs, p->_fs, &pd);
}

/* the pack pipeline's shaders, bindings and gallium state (d: its descriptor, or nil: the pack's own state) */
static void
pipeline_fill(MarblePipeline *p, NSString *name, MTLRenderPipelineDescriptor *d)
{
	{
		p->_name = [name retain];
		p->_entry = [pack[name] retain];
		NSArray *s = pack_compile(p->_entry[@"pair"]);
		p->_vs = [s[0] pointerValue];
		p->_fs = [s[1] pointerValue];
		const char *st[2] = { "vs", "fs" };
		for (int i = 0; i < 2; i++) {
			NSDictionary *b = p->_entry[i ? @"fs" : @"vs"];
			p->_ubos[i] = [b[@"ubos"] unsignedIntValue];
			p->_dev[i] = [b[@"device_buffers"] unsignedIntValue];
			NSString *key = [NSString stringWithFormat:@"p%@.%s", p->_entry[@"pair"], st[i]];
			@synchronized(pack_consts) {
				NSData *c = pack_consts[key];
				if (!c) {
					c = [NSData dataWithContentsOfFile:[pack_dir stringByAppendingFormat:@"/%@.const", key]] ?: [NSData data];
					pack_consts[key] = c;
				}
				p->_const[i] = c.length ? [c retain] : nil;
			}
		}
		p->_mg = pipeline_gallium(p, d);
	}
}

static NSString *const label_prefix = @"com.apple.coreanimation.draw.";

static id
new_pipeline(MTLRenderPipelineDescriptor *d)
{
	pack_load();
	MarblePipeline *p = [[MarblePipeline alloc] init];
	p->_label = [d.label copy];
	NSString *vn = function_name(d.vertexFunction), *fn = function_name(d.fragmentFunction);
	for (unsigned i = 0; i < 8; i++) {
		p->_formats[i] = d.colorAttachments[i].pixelFormat;
	}
	/* com.apple.coreanimation.draw.<key>: the pipelinelib variant CA would have specialized */
	NSString *name = nil;
	const char *how = "label";
	if ([d.label hasPrefix:label_prefix]) {
		name = pack_by_key[[d.label substringFromIndex:label_prefix.length]];
	} else if (d.label && pack[d.label]) {
		name = d.label;
	}
	if (!name && vn && fn) {
		name = pack_by_functions[[NSString stringWithFormat:@"%@ %@", vn, fn]];
		how = "functions";
	}
	if (name) {
		pipeline_fill(p, name, d);
	}
	if (!name) {
		/* uber shader variants: what the host needs to build them (tools/cauber.py) */
		const char *st[2] = { "V", "F" };
		id fns[2] = { d.vertexFunction, d.fragmentFunction };
		for (int i = 0; i < 2; i++) {
			NSString *fc = fns[i] ? objc_getAssociatedObject(fns[i], &fc_key) : nil;
			for (NSUInteger o = 0; fc && o < fc.length; o += 100) {
				lg("UBER %s %s %lu %s", d.label.UTF8String ?: "-", st[i], (unsigned long)o,
				    [fc substringWithRange:NSMakeRange(o, MIN(100, fc.length - o))].UTF8String);
			}
		}
	}
	lg("pipeline %s: label %s, vertex %s, fragment %s, color0 %lu -> %s%s%s", name ? "found" : "NOT IN PACK",
	    d.label.UTF8String ?: "-", vn.UTF8String ?: "-", fn.UTF8String ?: "-", p->_formats[0],
	    name ? name.UTF8String : "", name ? " by " : "", name ? how : "");
	return p;
}

/* -newRenderPipelineStateWithName: of the pipeline library: the pack's own vertex and colour state */
static id
new_named_pipeline(NSString *name)
{
	pack_load();
	MarblePipeline *p = [[MarblePipeline alloc] init];
	p->_label = [name copy];
	if (pack[name]) {
		pipeline_fill(p, name, nil);
	}
	lg("pipeline %s: name %s", p->_mg ? "found" : "NOT IN PACK", name.UTF8String);
	return p;
}

static id
new_function(NSString *name, NSString *specialized)
{
	pack_load();
	MarbleFunction *f = [[MarbleFunction alloc] init];
	f->_name = [(specialized.length ? specialized : name) copy];
	/* MTLFunctionType: the pack knows the vertex functions; otherwise go by the name */
	f->_type = [pack_vertex containsObject:f->_name] || [name rangeOfString:@"ertex"].location != NSNotFound ? 1 : 2;
	return f;
}

/* CA's staging textures over MTLBuffers */
@implementation MarbleBuffer (Gallium)
- (id)newLinearTextureWithDescriptor:(MTLTextureDescriptor *)d offset:(unsigned long)off
    bytesPerRow:(unsigned long)bpr bytesPerImage:(unsigned long)bpi
{
	MarbleTexture *t = texture_shell(d);
	t->_buffer = [self retain];
	texture_over(t, (uint8_t *)_ptr + off, bpr * t->_h, bpr);
	return t;
}
- (id)newTextureWithDescriptor:(MTLTextureDescriptor *)d offset:(unsigned long)off bytesPerRow:(unsigned long)bpr
{
	return [self newLinearTextureWithDescriptor:d offset:off bytesPerRow:bpr bytesPerImage:bpr * d.height];
}
@end

#ifdef MARBLE_MERGE
/* diagnostic build: Mesa merges deferred submits (mgpu.c MG_MERGE_SUBMITS) */
__attribute__((constructor)) static void
marble_merge(void)
{
	setenv("MG_MERGE_SUBMITS", "1", 1);
}
#endif

#ifdef MARBLE_SYSMEM
/* diagnostic build: freedreno renders straight to memory, no GMEM tiles */
__attribute__((constructor)) static void
marble_sysmem(void)
{
	setenv("FD_MESA_DEBUG", "sysmem", 1);
}
#endif

/* ---- render encoders (R3c) ---- */

static volatile unsigned st_draws, st_skipped, st_passes, st_no_pipeline, st_no_target;

@interface MarbleRenderEncoder : MarbleProbe {
@public
	struct mg_state *_s;
	struct mg_pass _pass;
	MarblePipeline *_pipeline;
	NSMutableArray *_keep;       /* objects the recorded state points into */
	id _cb;
	NSString *_label;
#ifdef MARBLE_DUMP
	void *_fstex[4];             /* FS textures 0..3 as bound now */
	MarbleTexture *_fsobj[MG_MAX_TEXTURES]; /* as bound now; _keep holds them */
	void *_dtex[8];              /* FS textures the pass's draws read */
	unsigned _ndtex, _blur;
	NSMutableArray *_dnames;     /* pipelines the pass drew with */
#endif
}
@end

static void
encoder_buffer(MarbleRenderEncoder *e, int st, id buf, unsigned long off, unsigned long idx)
{
	if (idx >= MG_MAX_BUFFERS) {
		return;
	}
	struct mg_binding *b = &e->_s->buf[st][idx];
	memset(b, 0, sizeof(*b));
	if ([buf isKindOfClass:[MarbleBuffer class]]) {
		MarbleBuffer *m = buf;
		[e->_keep addObject:m];
		*b = (struct mg_binding){ m->_res, m->_iova, (unsigned)off, m->_ptr, (unsigned)(m->_len > off ? m->_len - off : 0) };
	}
}

static void
encoder_bytes(MarbleRenderEncoder *e, int st, const void *bytes, unsigned long len, unsigned long idx)
{
	if (idx >= MG_MAX_BUFFERS) {
		return;
	}
	NSData *d = [NSData dataWithBytes:bytes length:len];
	[e->_keep addObject:d];
	e->_s->buf[st][idx] = (struct mg_binding){ NULL, 0, 0, d.bytes, (unsigned)len };
}

static void
encoder_texture(MarbleRenderEncoder *e, int st, id tex, unsigned long idx)
{
	if (idx >= MG_MAX_TEXTURES) {
		return;
	}
	void *v = NULL;
	if ([tex isKindOfClass:[MarbleTexture class]]) {
		[e->_keep addObject:tex];
		v = [(MarbleTexture *)tex galliumView];
	}
	e->_s->view[st][idx] = v;
#ifdef MARBLE_DUMP
	if (st == 1 && idx < 4) {
		e->_fstex[idx] = [tex isKindOfClass:[MarbleTexture class]] ? ((MarbleTexture *)tex)->_res : NULL;
	}
	if (st == 1) {
		e->_fsobj[idx] = [tex isKindOfClass:[MarbleTexture class]] ? tex : nil;
	}
#endif
}

static void
encoder_sampler(MarbleRenderEncoder *e, int st, id smp, unsigned long idx)
{
	if (idx >= MG_MAX_TEXTURES) {
		return;
	}
	e->_s->smp[st][idx] = [smp isKindOfClass:[MarbleSampler class]] ? ((MarbleSampler *)smp)->_cso : NULL;
	if (smp) {
		[e->_keep addObject:smp];
	}
}

@implementation MarbleRenderEncoder
+ (void)initialize
{
	add_protocol(self, "MTLRenderCommandEncoder");
	add_protocol(self, "MTLRenderCommandEncoderSPI");
}
- (id)device { return the_device; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)l
{
	[_label release];
	_label = [l copy];
}
- (void)setRenderPipelineState:(id)p
{
	_pipeline = [p isKindOfClass:[MarblePipeline class]] ? p : nil;
	if (_pipeline) {
		[_keep addObject:p];
		_s->pipeline = _pipeline->_mg;
		for (int i = 0; i < 2; i++) {
			_s->ubos[i] = _pipeline->_ubos[i];
			_s->dev[i] = _pipeline->_dev[i];
			_s->cnst[i] = _pipeline->_const[i].bytes;
			_s->cnst_size[i] = (unsigned)_pipeline->_const[i].length;
		}
	} else {
		_s->pipeline = NULL;
	}
}
- (void)setVertexBuffer:(id)b offset:(unsigned long)o atIndex:(unsigned long)i { encoder_buffer(self, MG_VS, b, o, i); }
- (void)setFragmentBuffer:(id)b offset:(unsigned long)o atIndex:(unsigned long)i { encoder_buffer(self, MG_FS, b, o, i); }
- (void)setVertexBufferOffset:(unsigned long)o atIndex:(unsigned long)i
{
	if (i < MG_MAX_BUFFERS) {
		struct mg_binding *b = &_s->buf[MG_VS][i];
		unsigned total = b->offset + b->size;
		b->offset = (unsigned)o;
		b->size = total > o ? total - (unsigned)o : 0;
	}
}
- (void)setFragmentBufferOffset:(unsigned long)o atIndex:(unsigned long)i
{
	if (i < MG_MAX_BUFFERS) {
		struct mg_binding *b = &_s->buf[MG_FS][i];
		unsigned total = b->offset + b->size;
		b->offset = (unsigned)o;
		b->size = total > o ? total - (unsigned)o : 0;
	}
}
- (void)setVertexBytes:(const void *)p length:(unsigned long)n atIndex:(unsigned long)i { encoder_bytes(self, MG_VS, p, n, i); }
- (void)setFragmentBytes:(const void *)p length:(unsigned long)n atIndex:(unsigned long)i { encoder_bytes(self, MG_FS, p, n, i); }
- (void)setVertexTexture:(id)t atIndex:(unsigned long)i { encoder_texture(self, MG_VS, t, i); }
- (void)setFragmentTexture:(id)t atIndex:(unsigned long)i { encoder_texture(self, MG_FS, t, i); }
- (void)setVertexSamplerState:(id)s atIndex:(unsigned long)i { encoder_sampler(self, MG_VS, s, i); }
- (void)setFragmentSamplerState:(id)s atIndex:(unsigned long)i { encoder_sampler(self, MG_FS, s, i); }
- (void)setViewport:(MTLViewport)v
{
	double a[6] = { v.originX, v.originY, v.width, v.height, v.znear, v.zfar };
	memcpy(_s->viewport, a, sizeof(a));
}
- (void)setScissorRect:(MTLScissorRect)r
{
	_s->scissor[0] = (unsigned)r.x;
	_s->scissor[1] = (unsigned)r.y;
	_s->scissor[2] = (unsigned)r.width;
	_s->scissor[3] = (unsigned)r.height;
}
- (void)setCullMode:(unsigned long)m { _s->cull = (unsigned)m; }
- (void)setFrontFacingWinding:(unsigned long)w { _s->winding = (unsigned)w; }
- (void)setTriangleFillMode:(unsigned long)f { _s->fill = (unsigned)f; }
- (void)pushDebugGroup:(NSString *)s { }
- (void)popDebugGroup { }
- (void)insertDebugSignpost:(NSString *)s { }

#ifdef MARBLE_DUMP
/* MARBLE_DUMP=k (docs/gpu-plan.md R3c-5): one line per render pass from the
 * start; from CA pass k on, the pass's target and the textures its draws read
 * go to the log as zlib + base64 RGBA8 (tools/mmtldump.py). The USB log
 * relays stderr in ~256-byte pieces and can drop bytes between them: one
 * line per piece. */
#include <zlib.h>
#define DUMP_MAX 192
static unsigned dump_left = 64, dump_id, dump_npass;

static int
is_blur(NSString *n)
{
	return n && ([n rangeOfString:@"_Tds"].location != NSNotFound || [n rangeOfString:@"_Tn1"].location != NSNotFound ||
	    [n rangeOfString:@"_Tn2"].location != NSNotFound || [n rangeOfString:@"_Tnb"].location != NSNotFound ||
	    [n rangeOfString:@"_Tsb"].location != NSNotFound);
}

static void
dump_note_draw(MarbleRenderEncoder *e)
{
	NSString *n = e->_pipeline->_name ? e->_pipeline->_name : e->_pipeline->_label;
	if (!e->_dnames) {
		e->_dnames = [[NSMutableArray alloc] init];
	}
	if (n && ![e->_dnames containsObject:n] && e->_dnames.count < 6) {
		[e->_dnames addObject:n];
	}
	if (is_blur(e->_pipeline->_name)) {
		e->_blur = 1;
	}
	for (unsigned i = 0; i < 4; i++) {
		void *t = e->_fstex[i];
		unsigned j = 0;
		while (t && j < e->_ndtex && e->_dtex[j] != t) {
			j++;
		}
		if (t && j == e->_ndtex && e->_ndtex < 8) {
			e->_dtex[e->_ndtex++] = t;
		}
	}
}

static void
dump_texture(unsigned pass, const char *what, void *res, unsigned level, unsigned slice)
{
	static uint8_t px[DUMP_MAX * DUMP_MAX * 4];
	unsigned ow = 0, oh = 0;
	const char *fmt = "?";
	if (!dump_left || mg_texture_dump(res, level, slice, DUMP_MAX, px, &ow, &oh, &fmt)) {
		return;
	}
	dump_left--;
	unsigned id = dump_id++;
	uLongf zn = compressBound(ow * oh * 4);
	NSMutableData *z = [NSMutableData dataWithLength:zn];
	if (compress2(z.mutableBytes, &zn, px, ow * oh * 4, 9) != Z_OK) {
		return;
	}
	z.length = zn;
	NSString *b = [z base64EncodedStringWithOptions:0];
	unsigned chunk = 180, parts = (unsigned)((b.length + chunk - 1) / chunk);
	lg("DUMPH %u pass=%u %s res=%p fmt=%s %ux%u lvl=%u slice=%u parts=%u", id, pass, what, res, fmt, ow, oh, level,
	    slice, parts);
	for (unsigned i = 0; i < parts; i++) {
		NSRange r = NSMakeRange(i * chunk, MIN(chunk, b.length - i * chunk));
		const char *c = [[b substringWithRange:r] UTF8String];
		lg("DUMP %u %u %08lx %s", id, i, crc32(0, (const Bytef *)c, (uInt)strlen(c)), c);
		usleep(3000); /* let the USB log keep up */
	}
}

static void
dump_pass(MarbleRenderEncoder *e)
{
	unsigned n = dump_npass++;
	NSString *label = [e->_label stringByReplacingOccurrencesOfString:@"com.apple.coreanimation." withString:@""];
	lg("PASS %u rt=%p %ux%u load=%u %s", n, e->_pass.color[0], e->_pass.width, e->_pass.height, e->_pass.load[0],
	    label ? label.UTF8String : "-");
	for (NSString *d in e->_dnames) {
		lg("PASSD %u %s", n, d.UTF8String);
	}
	if (n < MARBLE_DUMP || !dump_left || !e->_pass.color[0] || !e->_pass.width) {
		return;
	}
	for (unsigned i = 0; i < e->_ndtex; i++) {
		dump_texture(n, "in", e->_dtex[i], 0, 0);
	}
	dump_texture(n, "rt", e->_pass.color[0], e->_pass.level[0], e->_pass.slice[0]);
}

/* passes MARBLE_DUMP .. +40: one line per draw; after draws of the pipelines
 * that put copies of the clock on the screen, the target */
static void
dump_draw(MarbleRenderEncoder *e, int done, unsigned long prim, unsigned long start, unsigned long count,
    unsigned long inst, unsigned long index_type, id ib, unsigned long ib_off)
{
	unsigned n = dump_npass;
	if (n < MARBLE_DUMP || n > MARBLE_DUMP + 40) {
		return;
	}
	char tex[200] = "";
	size_t o = 0;
	for (unsigned i = 0; i < MG_MAX_TEXTURES && o < sizeof(tex) - 60; i++) {
		MarbleTexture *t = e->_fsobj[i];
		if (t) {
			o += (size_t)snprintf(tex + o, sizeof(tex) - o, " %u:%p:%lux%lu:%lu", i, t->_res, t->_w, t->_h, t->_format);
		}
	}
	const struct mg_state *s = e->_s;
	NSString *pn = e->_pipeline ? (e->_pipeline->_name ? e->_pipeline->_name : e->_pipeline->_label) : @"(none)";
	lg("DRAW %u %s %s", n, done ? "ok" : "SKIP", pn.UTF8String);
	lg("DRAWV %u p%lu %lu+%lu x%lu %s vp=%.0f,%.0f,%.0f,%.0f sc=%u,%u,%u,%u", n, prim, start, count, inst,
	    ib ? (index_type ? "i32" : "i16") : "-", s->viewport[0], s->viewport[1], s->viewport[2], s->viewport[3],
	    s->scissor[0], s->scissor[1], s->scissor[2], s->scissor[3]);
	lg("DRAWT %u%s", n, tex);
	if (done && e->_pass.width >= 1000 && e->_pipeline->_name &&
	    ([e->_pipeline->_name isEqualToString:@"PBGRABsovXm_TimgA2Xhf_Isrc"] ||
	     [e->_pipeline->_name hasPrefix:@"Pw30r"])) {
		dump_texture(n, "draw", e->_pass.color[0], e->_pass.level[0], e->_pass.slice[0]);
	}
}
#endif

static void
draw(MarbleRenderEncoder *e, unsigned long prim, unsigned long start, unsigned long count, unsigned long inst,
    unsigned long base_inst, long base_vertex, unsigned long index_type, id ib, unsigned long ib_off)
{
	if (!e->_s->pipeline || !e->_pass.width) {
#ifdef MARBLE_DUMP
		dump_draw(e, 0, prim, start, count, inst, index_type, ib, ib_off);
#endif
		__sync_fetch_and_add(&st_skipped, 1);
		if (!e->_pipeline || !e->_s->pipeline) {
			__sync_fetch_and_add(&st_no_pipeline, 1);
		} else {
			__sync_fetch_and_add(&st_no_target, 1);
		}
		return;
	}
#ifdef MARBLE_DUMP
	dump_note_draw(e);
#endif
#ifdef MARBLE_SKIP_BLUR
	/* diagnostic build: drop CA's backdrop downsample / blur passes */
	NSString *pn = e->_pipeline->_name;
	if (pn && ([pn rangeOfString:@"_Tds"].location != NSNotFound || [pn rangeOfString:@"_Tn1"].location != NSNotFound ||
	    [pn rangeOfString:@"_Tn2"].location != NSNotFound || [pn rangeOfString:@"_Tnb"].location != NSNotFound ||
	    [pn rangeOfString:@"_Tsb"].location != NSNotFound)) {
		__sync_fetch_and_add(&st_skipped, 1);
		return;
	}
#endif
	unsigned isize = 0;
	void *ires = NULL;
	const void *iptr = NULL;
	if (ib) {
		isize = index_type == 1 ? 4 : 2;  /* MTLIndexTypeUInt16 0, UInt32 1 */
		if ([ib isKindOfClass:[MarbleBuffer class]]) {
			ires = ((MarbleBuffer *)ib)->_res;
			iptr = ((MarbleBuffer *)ib)->_ptr;
		}
	}
	int draw_err;
	PF(PF_DRAW, draw_err = mg_draw(e->_s, (unsigned)prim, (unsigned)start, (unsigned)count, (unsigned)inst,
	    (unsigned)base_inst, (int)base_vertex, isize, ires, iptr, (unsigned)ib_off));
	if (!draw_err) {
		__sync_fetch_and_add(&st_draws, 1);
#ifdef MARBLE_DUMP
		dump_draw(e, 1, prim, start, count, inst, index_type, ib, ib_off);
#endif
	} else {
		__sync_fetch_and_add(&st_skipped, 1);
	}
}

- (void)drawPrimitives:(unsigned long)p vertexStart:(unsigned long)s vertexCount:(unsigned long)n
{
	draw(self, p, s, n, 1, 0, 0, 0, nil, 0);
}
- (void)drawPrimitives:(unsigned long)p vertexStart:(unsigned long)s vertexCount:(unsigned long)n
    instanceCount:(unsigned long)i
{
	draw(self, p, s, n, i, 0, 0, 0, nil, 0);
}
- (void)drawPrimitives:(unsigned long)p vertexStart:(unsigned long)s vertexCount:(unsigned long)n
    instanceCount:(unsigned long)i baseInstance:(unsigned long)b
{
	draw(self, p, s, n, i, b, 0, 0, nil, 0);
}
- (void)drawIndexedPrimitives:(unsigned long)p indexCount:(unsigned long)n indexType:(unsigned long)t
    indexBuffer:(id)ib indexBufferOffset:(unsigned long)o
{
	draw(self, p, 0, n, 1, 0, 0, t, ib, o);
}
- (void)drawIndexedPrimitives:(unsigned long)p indexCount:(unsigned long)n indexType:(unsigned long)t
    indexBuffer:(id)ib indexBufferOffset:(unsigned long)o instanceCount:(unsigned long)i
{
	draw(self, p, 0, n, i, 0, 0, t, ib, o);
}
- (void)drawIndexedPrimitives:(unsigned long)p indexCount:(unsigned long)n indexType:(unsigned long)t
    indexBuffer:(id)ib indexBufferOffset:(unsigned long)o instanceCount:(unsigned long)i baseVertex:(long)bv
    baseInstance:(unsigned long)bi
{
	draw(self, p, 0, n, i, bi, bv, t, ib, o);
}
- (void)endEncoding
{
#ifdef MARBLE_DUMP
	dump_pass(self);
#endif
}
- (void)dealloc
{
#ifdef MARBLE_DUMP
	[_dnames release];
#endif
	free(_s);
	[_keep release];
	[_cb release];
	[_label release];
	[super dealloc];
}
@end

@implementation MarbleCommandBuffer (Render)
- (id)renderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)d
{
	MarbleRenderEncoder *e = [[MarbleRenderEncoder alloc] init];
	e->_s = calloc(1, sizeof(struct mg_state));
	e->_keep = [[NSMutableArray alloc] init];
	e->_cb = [self retain];
	e->_s->pass = &e->_pass;
	for (unsigned i = 0; i < MG_MAX_RT; i++) {
		MTLRenderPassColorAttachmentDescriptor *c = d.colorAttachments[i];
		id t = c.texture;
		if (![t isKindOfClass:[MarbleTexture class]] || !((MarbleTexture *)t)->_res) {
			continue;
		}
		[e->_keep addObject:t];
		e->_pass.color[i] = ((MarbleTexture *)t)->_res;
		e->_pass.level[i] = (unsigned)c.level;
		e->_pass.slice[i] = (unsigned)c.slice;
		e->_pass.load[i] = (unsigned)c.loadAction;
		MTLClearColor cc = c.clearColor;
		float f[4] = { (float)cc.red, (float)cc.green, (float)cc.blue, (float)cc.alpha };
		memcpy(e->_pass.clear[i], f, sizeof(f));
	}
	int pass_err;
	PF(PF_PASS, pass_err = mg_pass_begin(&e->_pass));
	if (pass_err) {
		e->_pass.width = 0;
	}
	unsigned n = __sync_add_and_fetch(&st_passes, 1);
	static double last_ms;
	double now = mg_now_ms();
	if (n == 1 || now - last_ms > 5000) {
		last_ms = now;
		lg("MarbleMetal: %u render passes, %u draws, %u skipped (%u no pipeline, %u no target)", n, st_draws, st_skipped,
		    st_no_pipeline, st_no_target);
	}
	return [e autorelease];
}
@end
