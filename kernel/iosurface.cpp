// SPDX-License-Identifier: GPL-3.0-or-later

#include "iosurface.h"

#include <mutex>
#include <new>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <utility>
#include <vector>

#include "gpu.h"
#include "ipc.h"
#include "log.h"
#include "path.h"
#include "shm.h"
#include "vm.h"

namespace idroid { extern char g_exe_path[1024]; }

namespace idroid::iosurface {
namespace {

constexpr int32_t kIOReturnBadArgument = static_cast<int32_t>(0xe00002c2);
constexpr int32_t kIOReturnNoMemory = static_cast<int32_t>(0xe00002bd);
constexpr int32_t kIOReturnNotFound = static_cast<int32_t>(0xe00002f0);
constexpr int32_t kIOReturnUnsupported = static_cast<int32_t>(0xe00002c7);

constexpr int kMaxSurfaces = 4096;
constexpr uint64_t kStatePage = vm::kPage;  // the shared state before the pixels
constexpr uint64_t kState2 = 0x2000;        // the second shared block (timestamps, ...)

// State every client reads through the pointer at reply + 8 (offsets from
// IOSurface.framework's accessors).
constexpr uint64_t kStRegistryId = 0x0, kStSeed = 0xc, kStUseCount = 0x18, kStDisplayable = 0x2d;
// ikernel's own word at the state page's end, which no client reads: nonzero once the GPU was
// asked to work on the surface in place, so its CPU locks go to the GPU's host.
constexpr uint64_t kStOnGpu = kStatePage - 8;

struct Surface {
  bool used;
  uint32_t id;
  int32_t refs;  // client references in all processes (and one per port made for it)
  Props p;
  // In the surface RAM: its state page and pixels are the `ram_len` bytes from `ram_at`.
  bool in_ram;
  // No longer a surface (find passes it by): its part of the surface RAM is not given out
  // again until the GPU's host uses it no more.
  bool dying;
  bool on_gpu;  // the GPU was asked to work on it in place
  uint64_t ram_at, ram_len;
};

struct Table {
  shm::Lock lock;
  uint32_t next_id;
  Surface s[kMaxSurfaces];
};

Table* g;

// This process's mappings (g_local_lock: its threads make and drop them at the same time,
// the one that shows the display's swaps among them).
struct Local {
  uint32_t id;
  uint64_t addr, len;
  int refs;
  bool in_ram;
  uint64_t ram_at;
};
std::mutex g_local_lock;
std::vector<Local> g_local;

void file_of(uint32_t id, char* out, size_t cap) {
  snprintf(out, cap, "%s/ios-%u", path::shm_dir(), id);
}

Surface* find(uint32_t id) {
  for (auto& s : g->s)
    if (s.used && !s.dying && s.id == id) return &s;
  return nullptr;
}

// Room for `len` bytes in the surface RAM of `size` bytes, among the surfaces there (g->lock
// held): the lowest that fits, whole pages. False where none does.
bool ram_room(uint64_t len, uint64_t size, uint64_t* at) {
  // The parts taken, in order: few enough (kMaxSurfaces) to sort at each create.
  static thread_local std::vector<std::pair<uint64_t, uint64_t>> taken;
  taken.clear();
  for (const auto& s : g->s)
    if (s.used && s.in_ram) taken.emplace_back(s.ram_at, s.ram_len);
  std::sort(taken.begin(), taken.end());
  uint64_t from = 0;
  for (const auto& [start, bytes] : taken) {
    if (start >= from && start - from >= len) break;
    if (start + bytes > from) from = start + bytes;
  }
  if (from > size || len > size - from) return false;
  *at = from;
  return true;
}

// This process's mapping of surface id, as it is now.
bool local(uint32_t id, Local* out) {
  std::lock_guard<std::mutex> hold(g_local_lock);
  for (auto& l : g_local)
    if (l.id == id) { *out = l; return true; }
  return false;
}

uint64_t align(uint64_t v, uint64_t a) { return (v + a - 1) / a * a; }

// IOSurface reports dimensions in pixels, even when one element stores a tile.
bool layout_rows(uint64_t width, uint64_t height, uint64_t ew, uint64_t eh, uint64_t bytes,
                 uint64_t& stride, uint64_t& size) {
  const uint64_t columns = width / ew + (width % ew != 0);
  const uint64_t rows = height / eh + (height % eh != 0);
  if (!stride) {
    uint64_t row_bytes;
    if (__builtin_mul_overflow(columns, bytes, &row_bytes) || row_bytes > UINT64_MAX - 63) return false;
    stride = align(row_bytes, 64);
  }
  uint64_t extent;
  if (__builtin_mul_overflow(rows, stride, &extent)) return false;
  if (!size) size = extent;
  return extent <= size;
}

// Fills in what the creator left out, the way IOSurface derives it.
bool layout(Props& p) {
  if (!p.pixel_format && !p.bytes_per_element && !p.plane_count && !p.alloc_size) p.pixel_format = 0x42475241;  // BGRA
  if (!p.element_width) p.element_width = 1;
  if (!p.element_height) p.element_height = 1;
  bool biplanar = p.pixel_format == 0x34323076 || p.pixel_format == 0x34323066 ||  // 420v 420f
                  p.pixel_format == 0x78343230 || p.pixel_format == 0x78663230;    // x420 xf20
  if (biplanar && !p.plane_count) {
    bool ten = (p.pixel_format >> 24) == 'x';
    p.plane_count = 2;
    p.planes[0] = {p.width, p.height, 0, 0, 0, static_cast<uint16_t>(ten ? 2 : 1), 1, 1};
    p.planes[1] = {(p.width + 1) / 2, (p.height + 1) / 2, 0, 0, 0, static_cast<uint16_t>(ten ? 4 : 2), 1, 1};
  }
  if (p.plane_count > 4) return false;
  if (p.plane_count) {
    uint64_t at = 0;
    for (uint32_t i = 0; i < p.plane_count; ++i) {
      Plane& pl = p.planes[i];
      if (!pl.element_width) pl.element_width = 1;
      if (!pl.element_height) pl.element_height = 1;
      if (!pl.bytes_per_element) pl.bytes_per_element = 1;
      if (!layout_rows(pl.width, pl.height, pl.element_width, pl.element_height, pl.bytes_per_element,
                       pl.bytes_per_row, pl.size)) return false;
      if (!pl.offset && i) pl.offset = align(at, 64);
      if (pl.offset > (1ull << 31) || pl.size > (1ull << 31) - pl.offset) return false;
      at = std::max(at, pl.offset + pl.size);
    }
    if (!p.alloc_size) p.alloc_size = at;
    if (p.alloc_size < at) return false;
    if (!p.bytes_per_row) p.bytes_per_row = p.planes[0].bytes_per_row;
    if (!p.bytes_per_element) p.bytes_per_element = p.planes[0].bytes_per_element;
  } else {
    if (!p.bytes_per_element) {
      switch (p.pixel_format) {
        case 0x4c303038: case 0x41303038: p.bytes_per_element = 1; break;  // L008 A008
        case 0x4c303068: case 0x4c303136: case 0x32433038: p.bytes_per_element = 2; break;  // L00h L016 2C08
        case 0x32433066: case 0x52476841: p.bytes_per_element = 8; break;  // 2C0f RGhA
        case 0x52476641: p.bytes_per_element = 16; break;  // RGfA
        default: p.bytes_per_element = 4;
      }
    }
    if (!layout_rows(p.width, p.height, p.element_width, p.element_height, p.bytes_per_element,
                     p.bytes_per_row, p.alloc_size)) return false;
  }
  if (!p.alloc_size) p.alloc_size = vm::kPage;
  if (p.alloc_size > (1ull << 31)) return false;
  p.alloc_size = vm::round_up(p.alloc_size);
  return true;
}

// Maps surface id here (or adds a reference to its mapping): its own file, or with `in_ram`
// its part of the surface RAM from `ram_at`.
bool attach(uint32_t id, uint64_t alloc_size, bool create, Local* out, bool in_ram = false, uint64_t ram_at = 0) {
  std::lock_guard<std::mutex> hold(g_local_lock);
  for (auto& l : g_local)
    if (l.id == id) { l.refs++; *out = l; return true; }
  char f[path::kMax + 64];
  uint64_t len = kStatePage + alloc_size;
  int fd = -1;
  uint64_t ram_size = 0;
  if (in_ram) {
    if (!gpu::surface_ram(&fd, &ram_size) || ram_at > ram_size || len > ram_size - ram_at) {
      logf("ikernel: IOSurface %u: no surface RAM here for its %llu bytes at %#llx", id, (unsigned long long)len,
           (unsigned long long)ram_at);
      return false;
    }
  } else {
    if (create) mkdir(path::shm_dir(), 0777);
    file_of(id, f, sizeof f);
    fd = open(f, create ? O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC : O_RDWR | O_CLOEXEC, 0600);
    if (fd < 0 || (create && ftruncate(fd, static_cast<off_t>(len)) != 0)) {
      logf("ikernel: IOSurface %u: %s: %s", id, f, strerror(errno));
      if (fd >= 0) close(fd);
      return false;
    }
  }
  uint64_t addr = vm::allocate(len, vm::kHeapRangeLo);
  void* r = addr ? mmap(reinterpret_cast<void*>(addr), len, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd,
                        static_cast<off_t>(in_ram ? ram_at : 0))
                 : MAP_FAILED;
  if (!in_ram) close(fd);  // (the surface RAM's file is the process's, kept)
  if (r == MAP_FAILED) {
    if (addr) vm::release(addr, len);
    return false;
  }
  g_local.push_back({id, addr, len, 1, in_ram, ram_at});
  *out = g_local.back();
  return true;
}

void detach(uint32_t id) {
  std::lock_guard<std::mutex> hold(g_local_lock);
  for (size_t i = 0; i < g_local.size(); ++i) {
    if (g_local[i].id != id) continue;
    if (--g_local[i].refs > 0) return;
    vm::release(g_local[i].addr, g_local[i].len);
    g_local.erase(g_local.begin() + static_cast<long>(i));
    return;
  }
}

void drop_global(uint32_t id) {
  bool gone = false, in_ram = false, on_gpu = false;
  uint64_t ram_at = 0, ram_len = 0;
  {
    shm::Hold h(g->lock);
    Surface* s = find(id);
    if (s && --s->refs <= 0) {
      gone = true;
      in_ram = s->in_ram, on_gpu = s->on_gpu, ram_at = s->ram_at, ram_len = s->ram_len;
      if (in_ram) s->dying = true;  // its part of the surface RAM stays its own for now
      else s->used = false;
    }
  }
  if (!gone) return;
  if (!in_ram) {
    char f[path::kMax + 64];
    file_of(id, f, sizeof f);
    unlink(f);
    return;
  }
  // The GPU's host writes its copy of a surface to the pixels as it lets go of them, after the
  // surface's last holder has: the part is given out again only once it has.
  if (on_gpu && !gpu::surface_gone(id)) {
    logf("ikernel: IOSurface %u is gone and the GPU's host still uses its pixels: their %llu bytes stay unused",
         id, (unsigned long long)ram_len);
    return;
  }
  // Its memory back to the system, and zeros for the surface that takes the part next.
  int fd = -1;
  uint64_t ram_size = 0;
  if (gpu::surface_ram(&fd, &ram_size))
    fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, static_cast<off_t>(ram_at), static_cast<off_t>(ram_len));
  shm::Hold h(g->lock);
  for (auto& s : g->s)
    if (s.used && s.dying && s.id == id) s.used = false;
}

// The create/lookup reply ("lock result"): 0x88 bytes, then one 0x98-byte record per
// plane (at least one).
void reply(const Props& p, uint32_t id, const Local& l, std::vector<uint8_t>& out) {
  uint32_t n = p.plane_count ? p.plane_count : 1;
  out.assign(0x88 + n * 0x98ull, 0);
  uint8_t* b = out.data();
  auto u64 = [&](size_t off, uint64_t v) { memcpy(b + off, &v, 8); };
  auto u32 = [&](size_t off, uint32_t v) { memcpy(b + off, &v, 4); };
  auto u16 = [&](size_t off, uint16_t v) { memcpy(b + off, &v, 2); };
  u64(0x00, l.addr + kStatePage);
  u64(0x08, l.addr);
  u64(0x10, l.addr + kState2);
  u32(0x18, id);
  u64(0x20, p.alloc_size);
  u64(0x28, p.width);
  u64(0x30, p.height);
  u64(0x38, p.bytes_per_row);
  u64(0x40, 0);  // offset
  u32(0x48, p.pixel_format);
  u32(0x58, p.plane_count);
  u16(0x60, p.bytes_per_element);
  b[0x62] = p.element_width;
  b[0x63] = p.element_height;
  u32(0x64, p.cache_mode);
  u64(0x78, 0x100001000ull + id);  // trace id
  for (uint32_t i = 0; i < p.plane_count; ++i) {
    size_t o = 0x88 + i * 0x98ull;
    const Plane& pl = p.planes[i];
    u64(o + 0x00, pl.width);
    u64(o + 0x08, pl.height);
    u64(o + 0x18, pl.offset);
    u64(o + 0x20, pl.bytes_per_row);
    u64(o + 0x28, pl.size);
    u16(o + 0x30, pl.bytes_per_element);
    b[o + 0x32] = pl.element_width;
    b[o + 0x33] = pl.element_height;
  }
}

std::atomic<uint32_t>* word(const Local& l, uint64_t off) {
  return reinterpret_cast<std::atomic<uint32_t>*>(l.addr + off);
}

int32_t lookup(uint32_t id, std::vector<uint8_t>& out) {
  Props p;
  bool in_ram;
  uint64_t ram_at;
  {
    shm::Hold h(g->lock);
    Surface* s = find(id);
    if (!s) return kIOReturnNotFound;
    s->refs++;
    p = s->p;
    in_ram = s->in_ram, ram_at = s->ram_at;
  }
  Local l;
  if (!attach(id, p.alloc_size, false, &l, in_ram, ram_at)) { drop_global(id); return kIOReturnNoMemory; }
  reply(p, id, l, out);
  return 0;
}

}  // namespace

void port_gone(uint32_t id) { drop_global(id); }

void init() {
  if (!g) g = shm::make<Table>();
  g->next_id = 1;
}

void reset() {
  new (&g_local_lock) std::mutex();
  g_local.clear();
}

void reset_after_fork() {
  // Held, perhaps, by a thread of the parent's that is not here.
  new (&g_local_lock) std::mutex();
}

int32_t method(uint32_t selector, const std::vector<uint64_t>& in, const std::string& struct_in,
               const Props* props, std::vector<uint64_t>& out, std::vector<uint8_t>& struct_out) {
  switch (selector) {
    case 0: {  // create(parent id; serialized properties) -> lock result
      if (!props) return kIOReturnBadArgument;
      // WebKit retries with a linear surface if the Apple lossless format
      // cannot be allocated. A successful allocation leaves its tiles blank.
      if (props->pixel_format == 0x26773372 || props->pixel_format == 0x26623338)  // '&w3r', '&b38'
        return kIOReturnUnsupported;
      Props p = *props;
      // WebKit's w30r (opaque) and b3a8 (two-plane RGB10A8_2P_XR10) tiles either
      // stay blank or hit TwoPlaneBlend refusals in metal2vulkan, aborting
      // WebKit.GPU. Rewrite both to single-plane RGhA (RGBA16Float) so wide-color
      // and alpha blending work natively.
      if ((p.pixel_format == 0x77333072 || p.pixel_format == 0x62336138) &&
          gpu::present() && strstr(g_exe_path, "/com.apple.WebKit.GPU")) {
        if (!p.width && p.plane_count) p.width = p.planes[0].width;
        if (!p.height && p.plane_count) p.height = p.planes[0].height;
        p.pixel_format = 0x52476841;
        p.plane_count = 0;
        p.bytes_per_element = 8;
        p.element_width = 1;
        p.element_height = 1;
        p.bytes_per_row = 0;
        p.alloc_size = 0;
      }
      if (!layout(p)) return kIOReturnBadArgument;
      uint32_t id = 0;
      // In the surface RAM where the GPU's host has one with room; a file of its own otherwise.
      int ram_fd = -1;
      uint64_t ram_size = 0, ram_at = 0;
      const uint64_t ram_len = kStatePage + p.alloc_size;
      bool in_ram = gpu::surface_ram(&ram_fd, &ram_size);
      {
        shm::Hold h(g->lock);
        in_ram = in_ram && ram_room(ram_len, ram_size, &ram_at);
        for (auto& s : g->s)
          if (!s.used) {
            id = g->next_id++;
            s = {true, id, 1, p, in_ram, false, false, ram_at, ram_len};
            break;
          }
      }
      if (!id) return kIOReturnNoMemory;
      Local l;
      if (!attach(id, p.alloc_size, true, &l, in_ram, ram_at)) { drop_global(id); return kIOReturnNoMemory; }
      uint64_t rid = 0x100001000ull + id;
      memcpy(reinterpret_cast<void*>(l.addr + kStRegistryId), &rid, 8);
      *reinterpret_cast<uint8_t*>(l.addr + kStDisplayable) = 1;
      word(l, kStSeed)->store(1);
      reply(p, id, l, struct_out);
      ILOG(kMissing, "IOSurface create id %u %llux%llu fmt %#x planes %u size %#llx at %#llx", id,
           (unsigned long long)p.width, (unsigned long long)p.height, p.pixel_format, p.plane_count,
           (unsigned long long)p.alloc_size, (unsigned long long)l.addr);
      return 0;
    }
    case 4:  // lookup(id) -> lock result
      if (in.empty()) return kIOReturnBadArgument;
      return lookup(static_cast<uint32_t>(in[0]), struct_out);
    case 13: {  // limits: maximum bytes per row, width, height; version 1 at 0x22
      struct_out.assign(40, 0);
      uint64_t v[3] = {16384ull * 16, 16384, 16384};
      memcpy(struct_out.data() + 8, v, sizeof v);
      uint16_t one = 1;
      memcpy(struct_out.data() + 0x22, &one, 2);
      return 0;
    }
    case 34: {  // lookup from a mach port(name) -> lock result
      if (in.empty()) return kIOReturnBadArgument;
      uint64_t id = 0;
      if (ipc::kobject_of(static_cast<uint32_t>(in[0]), &id) != mig::Kobj::kIoSurface) return kIOReturnBadArgument;
      return lookup(static_cast<uint32_t>(id), struct_out);
    }
    case 35: {  // create a mach port(id, options) -> name
      if (in.empty()) return kIOReturnBadArgument;
      {
        shm::Hold h(g->lock);
        Surface* s = find(static_cast<uint32_t>(in[0]));
        if (!s) return kIOReturnNotFound;
        s->refs++;  // held until the last send right goes away
      }
      uint32_t port = ipc::kobject_port(mig::Kobj::kIoSurface, in[0]);
      if (!port) {
        drop_global(static_cast<uint32_t>(in[0]));
        return kIOReturnNoMemory;
      }
      if (out.empty()) out.resize(1);
      out[0] = port;
      return 0;
    }
    // Properties and bookkeeping the kernel only stores: values, attachments, purgeable
    // state, ownership, timestamps, accelerator binding, notifications.
    case 5: case 9: case 11: case 12: case 17: case 18: case 19: case 20: case 21: case 22: case 24:
    case 27: case 31: case 33: case 43: case 44: case 50: case 52: case 54:
      return 0;
    default:
      return kIOReturnUnsupported;
  }
}

uint64_t trap(uint32_t index, const uint64_t* p) {
  uint32_t id = static_cast<uint32_t>(p[0]);
  switch (index) {
    case 0: case 1: {  // increment / decrement the global use count (id, category)
      Local l;
      if (!local(id, &l)) return static_cast<uint32_t>(kIOReturnNotFound);
      auto* n = reinterpret_cast<std::atomic<uint64_t>*>(l.addr + kStUseCount);
      if (index == 0) n->fetch_add(1);
      else if (n->load()) n->fetch_sub(1);
      return 0;
    }
    case 2: case 3: {  // lock / unlock (id, options, seed*): writers change the seed
      Local l;
      if (!local(id, &l)) return static_cast<uint32_t>(kIOReturnNotFound);
      bool read_only = p[1] & 1;
      // A surface the GPU works on in place: its pixels hold what the GPU drew once the lock
      // is given, and what a CPU writes under it the GPU reads at its next use.
      if (index == 2 && word(l, kStOnGpu)->load(std::memory_order_relaxed)) gpu::surface_lock(id, read_only);
      uint32_t seed = (index == 3 && !read_only) ? word(l, kStSeed)->fetch_add(1) + 1 : word(l, kStSeed)->load();
      if (p[2]) memcpy(reinterpret_cast<void*>(p[2]), &seed, 4);
      return 0;
    }
    case 4: {
      // The client's end (id), which IOSurfaceClientRelease calls at its last reference,
      // before trap 5: it lets go of no reference. Counted as one, a lookup that another
      // thread made meanwhile lost its mapping at the trap 5 that followed.
      Local l;
      return local(id, &l) ? 0 : static_cast<uint32_t>(kIOReturnNotFound);
    }
    case 5: {
      // Lets go of one reference (id): the one a create or a lookup gave. The framework
      // keeps one client a surface in a process, and calls this for each lookup that found
      // the client it already had, and once more as that client ends.
      Local l;
      if (!local(id, &l)) return static_cast<uint32_t>(kIOReturnNotFound);
      detach(id);
      drop_global(id);
      return 0;
    }
    case 8: case 9:  // remove bridged values / bulk attachments
      return 0;
    default:
      ILOG(kMissing, "IOSurface trap %u", index);
      return static_cast<uint32_t>(kIOReturnUnsupported);
  }
}

bool hold(uint32_t id, Props* layout_out, void** base) {
  Props p;
  bool in_ram;
  uint64_t ram_at;
  {
    shm::Hold h(g->lock);
    Surface* s = find(id);
    if (!s) return false;
    p = s->p;
    s->refs++;
    in_ram = s->in_ram, ram_at = s->ram_at;
  }
  Local l;
  if (!attach(id, p.alloc_size, false, &l, in_ram, ram_at)) { drop_global(id); return false; }
  *layout_out = p;
  *base = reinterpret_cast<void*>(l.addr + kStatePage);
  return true;
}

void unhold(uint32_t id) {
  detach(id);
  drop_global(id);
}

bool pages_for_gpu(uint32_t id, uint64_t base, uint64_t length, uint64_t* at, uint64_t* pages_length) {
  Local l;
  if (!local(id, &l) || !l.in_ram || base != l.addr + kStatePage || length > l.len - kStatePage) return false;
  {
    shm::Hold h(g->lock);
    Surface* s = find(id);
    if (!s || !s->in_ram) return false;
    s->on_gpu = true;
  }
  word(l, kStOnGpu)->store(1);
  *at = l.ram_at + kStatePage;
  *pages_length = l.len - kStatePage;
  return true;
}

void cpu_reads(uint32_t id) {
  Local l;
  if (local(id, &l) && word(l, kStOnGpu)->load(std::memory_order_relaxed)) gpu::surface_lock(id, true);
}

}  // namespace idroid::iosurface
