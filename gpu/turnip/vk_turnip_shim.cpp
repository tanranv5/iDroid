// SPDX-License-Identifier: GPL-3.0-or-later
// Vulkan loader shim redirecting libvulkan.so to Mesa Turnip via libadrenotools.
#include <adrenotools/driver.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include <mutex>
#include <string>

namespace {

using PfnGetInstanceProcAddr = void* (*)(void*, const char*);

std::once_flag g_once;
PfnGetInstanceProcAddr g_real_gipa = nullptr;

std::string self_dir() {
  Dl_info info{};
  if (dladdr(reinterpret_cast<void*>(&self_dir), &info) && info.dli_fname) {
    std::string p(info.dli_fname);
    size_t slash = p.rfind('/');
    if (slash != std::string::npos) return p.substr(0, slash + 1);
  }
  return "";
}

void init_vulkan() {
  void* lib = nullptr;
  const char* disable = getenv("IDROID_NO_TURNIP");
  if (!disable || !disable[0]) {
    std::string dir = self_dir();
    const char* env_dir = getenv("IDROID_TURNIP_DIR");
    if (env_dir && env_dir[0]) {
      dir = env_dir;
      if (dir.back() != '/') dir.push_back('/');
    }
    const char* env_hook = getenv("IDROID_HOOK_DIR");
    std::string hook_dir = (env_hook && env_hook[0]) ? std::string(env_hook) : dir;
    if (!hook_dir.empty() && hook_dir.back() == '/') hook_dir.pop_back();
    const char* drv = getenv("IDROID_TURNIP_LIB");
    if (!drv || !drv[0]) drv = "libvulkan_freedreno.so";

    if (!dir.empty() && !hook_dir.empty()) {
      std::string full = dir + drv;
      if (access(full.c_str(), R_OK) == 0) {
        lib = adrenotools_open_libvulkan(RTLD_NOW, ADRENOTOOLS_DRIVER_CUSTOM, nullptr,
                                         hook_dir.c_str(), dir.c_str(), drv, nullptr, nullptr);
        fprintf(stderr, "idroid-turnip: adrenotools_open_libvulkan(%s, hook=%s) -> %p\n",
                full.c_str(), hook_dir.c_str(), lib);
      }
    }
  }
  if (!lib) {
    lib = dlopen("/system/lib64/libvulkan.so", RTLD_NOW | RTLD_LOCAL);
    fprintf(stderr, "idroid-turnip: fallback /system/lib64/libvulkan.so -> %p\n", lib);
  }
  if (lib) {
    g_real_gipa = reinterpret_cast<PfnGetInstanceProcAddr>(dlsym(lib, "vkGetInstanceProcAddr"));
  }
}

}  // namespace

extern "C" __attribute__((visibility("default")))
void* vkGetInstanceProcAddr(void* instance, const char* name) {
  std::call_once(g_once, init_vulkan);
  return g_real_gipa ? g_real_gipa(instance, name) : nullptr;
}
