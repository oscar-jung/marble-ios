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
 * Encoders are still probes (R3c): what they record does not reach the GPU.
 * Everything else these classes do not implement falls to the probe stubs.
 */

void *mg_buffer_import(void *ptr, size_t size, uint64_t *iova);
void *mg_texture_new(unsigned mtl_format, unsigned type, unsigned w, unsigned h, unsigned d, unsigned layers,
                     unsigned levels, unsigned samples, int render_target);
void *mg_texture_import(void *ptr, size_t size, unsigned mtl_format, unsigned w, unsigned h, unsigned stride);
int mg_texture_upload(void *tex, unsigned level, unsigned slice, unsigned x, unsigned y, unsigned z, unsigned w,
                      unsigned h, unsigned d, const void *bytes, unsigned stride, unsigned layer_stride);
void mg_resource_free(void *res);
void *mg_sampler_new(unsigned min, unsigned mag, unsigned mip, unsigned s, unsigned t, unsigned r, float lod_min,
                     float lod_max, unsigned aniso, int normalized);
void *mg_flush(void);
int mg_fence_wait(void *fence, uint64_t timeout_ns);
void mg_fence_free(void *fence);
unsigned mg_format(unsigned mtl);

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

/* ---- buffers ---- */

/* page-aligned task memory the GPU sees (the IOSurface path, R3a) */
static BOOL
buffer_gpu(MarbleBuffer *b)
{
	b->_res = mg_buffer_import(b->_ptr, (b->_len + MG_PAGE - 1) & ~(MG_PAGE - 1), &b->_iova);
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

- (void)replaceRegion:(MGRegion)r mipmapLevel:(unsigned long)level slice:(unsigned long)slice
    withBytes:(const void *)bytes bytesPerRow:(unsigned long)bpr bytesPerImage:(unsigned long)bpi
{
	if (!_res || !bytes) {
		lg("MarbleTexture %p: replaceRegion without a GPU resource", self);
		return;
	}
	mg_texture_upload(_res, (unsigned)level, (unsigned)slice, (unsigned)r.o.x, (unsigned)r.o.y, (unsigned)r.o.z,
	    (unsigned)r.s.w, (unsigned)r.s.h, (unsigned)r.s.d, bytes, (unsigned)bpr, (unsigned)bpi);
}
- (void)replaceRegion:(MGRegion)r mipmapLevel:(unsigned long)level withBytes:(const void *)bytes
    bytesPerRow:(unsigned long)bpr
{
	[self replaceRegion:r mipmapLevel:level slice:0 withBytes:bytes bytesPerRow:bpr bytesPerImage:bpr * r.s.h];
}
- (void)dealloc
{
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
	t->_res = mg_texture_new((unsigned)t->_format, (unsigned)t->_type, (unsigned)t->_w, (unsigned)t->_h,
	    (unsigned)t->_d, (unsigned)t->_layers, (unsigned)t->_levels, (unsigned)t->_samples, (t->_usage & 4) != 0);
	__sync_fetch_and_add(&st_textures, 1);
	return t;
}

/* linear memory (IOSurface plane, MTLBuffer) as a texture: import when page aligned */
static void
texture_over(MarbleTexture *t, void *ptr, size_t size, unsigned long stride)
{
	if (!ptr || ((uintptr_t)ptr & (MG_PAGE - 1))) {
		lg("MarbleTexture: linear memory %p not page aligned (%lux%lu fmt %lu): no GPU resource", ptr, t->_w, t->_h,
		    t->_format);
		return;
	}
	t->_res = mg_texture_import(ptr, (size + MG_PAGE - 1) & ~(MG_PAGE - 1), (unsigned)t->_format, (unsigned)t->_w,
	    (unsigned)t->_h, (unsigned)stride);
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
	double _t_commit, _t_done;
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
static NSMutableDictionary *pack_shaders;      /* pair -> @[vs cso, fs cso] as NSValue */
static NSMutableSet *pack_vertex;              /* vertex function names */
static NSString *const pack_dir = @"/System/Library/Extensions/MarbleMetal.bundle/capack";

static void
pack_load(void)
{
	static dispatch_once_t once;
	dispatch_once(&once, ^{
		NSData *j = [NSData dataWithContentsOfFile:[pack_dir stringByAppendingPathComponent:@"pipelines.json"]];
		pack = j ? [[NSJSONSerialization JSONObjectWithData:j options:0 error:NULL] retain] : nil;
		pack_by_functions = [[NSMutableDictionary alloc] init];
		pack_shaders = [[NSMutableDictionary alloc] init];
		pack_vertex = [[NSMutableSet alloc] init];
		for (NSString *name in pack) {
			NSArray *f = pack[name][@"functions"];
			if (f.count == 2) {
				pack_by_functions[[NSString stringWithFormat:@"%@ %@", f[0], f[1]]] = name;
				[pack_vertex addObject:f[0]];
			}
		}
		lg("CA pack: %lu pipelines, %lu by function pair", (unsigned long)pack.count,
		    (unsigned long)pack_by_functions.count);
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
	NSString *name = d.label && pack[d.label] ? d.label : nil;
	const char *how = "label";
	if (!name && vn && fn) {
		name = pack_by_functions[[NSString stringWithFormat:@"%@ %@", vn, fn]];
		how = "functions";
	}
	if (name) {
		p->_name = [name retain];
		p->_entry = [pack[name] retain];
		NSArray *s = pack_compile(p->_entry[@"pair"]);
		p->_vs = [s[0] pointerValue];
		p->_fs = [s[1] pointerValue];
	}
	lg("pipeline %s: label %s, vertex %s, fragment %s, color0 %lu -> %s%s%s", name ? "found" : "NOT IN PACK",
	    d.label.UTF8String ?: "-", vn.UTF8String ?: "-", fn.UTF8String ?: "-", p->_formats[0],
	    name ? name.UTF8String : "", name ? " by " : "", name ? how : "");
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
