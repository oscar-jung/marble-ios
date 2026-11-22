/*
 * MarbleMetal probe bundle (docs/gpu-plan.md G3).
 *
 * Metal loads /System/Library/Extensions/<MetalPluginName>.bundle for the
 * IOAcceleratorES service (xnu/marble-patches: MarbleAccelerator, boot-arg
 * marblemetal=1) and sends its principal class initWithAcceleratorPort:.
 * This class (a _MTLDevice, which Metal requires) answers every message it
 * does not inherit: unknown selectors are added on first
 * use with a stub that logs the selector and returns 0/nil, so the log
 * (stderr, which the SWEET kernel tees to the console) shows what Metal and
 * CoreAnimation ask a device for, in order.
 */
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#include <stdarg.h>
#include <stdio.h>
#include <unistd.h>
#include <string.h>
#include <stdlib.h>
#include <mach/mach.h>

static void
lg(const char *fmt, ...)
{
	char b[512];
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

static id
stub(id self, SEL cmd, ...)
{
	lg("call %c%s", object_isClass(self) ? '+' : '-', sel_getName(cmd));
	return nil;
}

/*
 * Metal's getMetalPluginClassForService keeps the plugin class only if
 * [cls isSubclassOfClass:[_MTLDevice class]] (metal-1: an NSObject subclass
 * was dropped before initWithAcceleratorPort:). _MTLDevice is private.
 */
@interface _MTLDevice : NSObject
@end

@interface MarbleMetalDevice : _MTLDevice
@end

@implementation MarbleMetalDevice {
	mach_port_t _port;
}

+ (void)load
{
	/*
	 * MTLAddDevice asserts conformsToProtocol: MTLDevice (metal-3), then
	 * MTLDeviceSPI (metal-4): add every MTLDevice* protocol at runtime, so
	 * methods we do not implement still go to the logging stub.
	 */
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
}

+ (BOOL)resolveInstanceMethod:(SEL)sel
{
	lg("resolve -%s", sel_getName(sel));
	class_addMethod(self, sel, (IMP)stub, "@@:");
	return YES;
}

+ (BOOL)resolveClassMethod:(SEL)sel
{
	lg("resolve +%s", sel_getName(sel));
	class_addMethod(object_getClass(self), sel, (IMP)stub, "@@:");
	return YES;
}

- (instancetype)initWithAcceleratorPort:(mach_port_t)port
{
	/* -[_MTLDevice initWithAcceleratorPort:] is abstract (raises unrecognized selector, metal-2) */
	lg("initWithAcceleratorPort: %u -> [_MTLDevice init]", port);
	if ((self = [super init])) {
		_port = port;
	}
	lg("initWithAcceleratorPort: super returned %p", self);
	return self;
}

- (instancetype)initWithAcceleratorPort:(mach_port_t)port options:(id)options
{
	lg("initWithAcceleratorPort:%u options:%s", port, options ? [[options description] UTF8String] : "nil");
	return [self initWithAcceleratorPort:port];
}

- (instancetype)initWithAcceleratorPort:(mach_port_t)port simultaneousInstances:(unsigned long)n
{
	lg("initWithAcceleratorPort:%u simultaneousInstances:%lu", port, n);
	return [self initWithAcceleratorPort:port];
}

- (NSString *)name
{
	lg("call -name");
	return @"Adreno 725 (marble probe)";
}

- (NSString *)description
{
	return @"<MarbleMetalDevice probe>";
}
@end
