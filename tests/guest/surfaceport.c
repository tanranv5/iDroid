// SPDX-License-Identifier: GPL-3.0-or-later

// A send right keeps the pixels alive after the creator releases the surface.
#include <CoreFoundation/CoreFoundation.h>
#include <IOSurface/IOSurfaceRef.h>
#include <mach/mach.h>
#include <stdio.h>

int main(void) {
  int bytes = 4096;
  CFNumberRef size = CFNumberCreate(NULL, kCFNumberIntType, &bytes);
  const void* keys[] = {kIOSurfaceAllocSize};
  const void* values[] = {size};
  CFDictionaryRef props = CFDictionaryCreate(NULL, keys, values, 1, &kCFTypeDictionaryKeyCallBacks,
                                              &kCFTypeDictionaryValueCallBacks);
  IOSurfaceRef surface = IOSurfaceCreate(props);
  CFRelease(props);
  CFRelease(size);
  if (!surface) { puts("create failed"); return 1; }
  IOSurfaceID id = IOSurfaceGetID(surface);
  mach_port_t port = IOSurfaceCreateMachPort(surface);
  CFRelease(surface);
  surface = IOSurfaceLookupFromMachPort(port);
  if (!surface || IOSurfaceGetID(surface) != id) { puts("lookup failed"); return 1; }
  CFRelease(surface);
  if (mach_port_deallocate(mach_task_self(), port)) return 1;
  if (IOSurfaceLookup(id)) { puts("surface still alive after last send right"); return 1; }
  puts("done");
  return 0;
}
