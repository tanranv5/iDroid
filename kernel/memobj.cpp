// SPDX-License-Identifier: GPL-3.0-or-later

#include "memobj.h"

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "ipc.h"
#include "log.h"
#include "path.h"
#include "proc.h"
#include "shm.h"
#include "vm.h"

namespace idroid::memobj {
namespace {

// An entry (a VM object, in XNU's terms) lives while a port names it or a process has it
// mapped. Ports are counted here; mappings are not (they end with munmap and with a
// process's death), so entries no port names are looked for in the processes' maps from
// time to time and the unmapped ones freed (collect()).
struct Entry {
  bool used;
  bool immutable;  // true => CoW snapshot (VM_COPY / vm_copy); clients always map MAP_PRIVATE
  int32_t owner;   // host pid of the process that made it
  int32_t ports;   // kernel-object ports naming it (and 1 while it is being made)
  uint64_t size;
};

constexpr int kEntries = 4096;
constexpr uint64_t kCowMinSize = 64 * 1024;  // minimum size for zero-copy CoW snapshots
constexpr uint64_t kHostPage = 4096;

struct Table {
  shm::Lock lock;
  int32_t used;        // entries in use
  int32_t collect_at;  // collect when `used` reaches this
  Entry entries[kEntries];
};

Table* g;

// Per-process cache of memory-entry mappings and write-protected CoW snapshot ranges.
// Protected by an async-signal-safe spinlock that is NEVER held across guest memory
// dereferences, so on_write_fault() can safely acquire it from SIGSEGV context.
struct LocalMap {
  uint64_t lo, hi;
  int entry_id;       // > 0: mem-<entry_id>; 0: transient write-guard during snapshot copy
  uint64_t file_off;  // offset into mem-<entry_id>
  int orig_prot;      // logical guest protection
  bool cow_ro;        // true => host mapping is write-protected (orig_prot & ~PROT_WRITE)
  bool shared;        // true => MAP_SHARED on mutable mem-<entry_id>
  bool immutable;     // true => entry_id is an immutable CoW snapshot
};

constexpr int kLocalMaps = 512;
LocalMap g_local[kLocalMaps];
int g_local_used = 0;
std::atomic_flag g_local_lock = ATOMIC_FLAG_INIT;
std::atomic<uint32_t> g_local_count{0};
std::atomic<uint32_t> g_cow_count{0};

struct LocalGuard {
  LocalGuard() { while (g_local_lock.test_and_set(std::memory_order_acquire)) {} }
  ~LocalGuard() { g_local_lock.clear(std::memory_order_release); }
};

inline void erase_slot_locked(int i) {
  if (i < 0 || i >= g_local_used) return;
  if (g_local[i].cow_ro) g_cow_count.fetch_sub(1, std::memory_order_relaxed);
  --g_local_used;
  if (i < g_local_used) g_local[i] = g_local[g_local_used];
  g_local[g_local_used] = {};
  g_local_count.store(static_cast<uint32_t>(g_local_used), std::memory_order_relaxed);
}

bool insert_slot_locked(const LocalMap& m) {
  if (g_local_used >= kLocalMaps) {
    // Evict a non-write-protected entry (safe: only loses fast-path reuse hint).
    int victim = -1;
    for (int i = 0; i < g_local_used; ++i) {
      if (!g_local[i].cow_ro) {
        victim = i;
        break;
      }
    }
    if (victim < 0) return false;
    erase_slot_locked(victim);
  }
  g_local[g_local_used++] = m;
  g_local_count.store(static_cast<uint32_t>(g_local_used), std::memory_order_relaxed);
  if (m.cow_ro) g_cow_count.fetch_add(1, std::memory_order_relaxed);
  return true;
}

// Removes or splits any LocalMap overlapping [lo, hi). If splitting a cow_ro entry cannot
// allocate a slot for the surviving right tail, unprotects that tail so no writable page
// is ever left write-protected without a LocalMap entry.
void remove_overlap_locked(uint64_t lo, uint64_t hi) {
  if (hi <= lo || g_local_used == 0) return;
  for (int i = g_local_used - 1; i >= 0; --i) {
    if (i >= g_local_used) continue;
    LocalMap& m = g_local[i];
    if (m.hi <= lo || m.lo >= hi) continue;
    if (lo <= m.lo && hi >= m.hi) {
      erase_slot_locked(i);
    } else if (lo <= m.lo) {
      uint64_t delta = hi - m.lo;
      m.lo = hi;
      m.file_off += delta;
    } else if (hi >= m.hi) {
      m.hi = lo;
    } else {
      LocalMap right = m;
      right.lo = hi;
      right.file_off += (hi - m.lo);
      m.hi = lo;
      if (!insert_slot_locked(right) && right.cow_ro && (right.orig_prot & PROT_WRITE)) {
        mprotect(reinterpret_cast<void*>(right.lo), right.hi - right.lo, right.orig_prot);
      }
    }
  }
}

void ensure_table() {
  // The first use happens in the first process (launchd) before any fork that needs it;
  // creating it later in a child would not be seen by the others.
  static bool done = false;
  if (done) return;
  done = true;
  if (!g) g = shm::make<Table>();
}

// Entries live in files beside the guest root, so every process can open them by name
// (another process's memfd cannot be reopened through /proc under Android's policy).
void file_of(int i, char* out, size_t cap) {
  snprintf(out, cap, "%s/mem-%d", path::shm_dir(), i);
}

// An fd for entry i in this process.
int fd_for(int i, bool rdonly = false) {
  Entry e;
  {
    shm::Hold h(g->lock);
    e = g->entries[i];
  }
  if (!e.used) return -1;
  char p[path::kMax + 64];
  file_of(i, p, sizeof p);
  int fd = open(p, (rdonly ? O_RDONLY : O_RDWR) | O_CLOEXEC);
  if (fd < 0) logf("ikernel: memory entry %d: open %s: %s", i, p, strerror(errno));
  return fd;
}

// Frees entry i: its file goes; pages still mapped somewhere stay with those mappings.
// Lock held.
void free_entry(int i) {
  char p[path::kMax + 64];
  file_of(i, p, sizeof p);
  unlink(p);
  g->entries[i].used = false;
  g->used--;
}

// Frees the entries that no port names and no process maps. Lock held.
void collect() {
  static bool mapped[kEntries];
  memset(mapped, 0, sizeof mapped);
  int32_t pids[1024];
  int n = proc::host_pids(pids, 1024);
  static thread_local char chunk[64 << 10];
  static thread_local char line[1024];
  bool complete = true;
  for (int k = 0; k < n && complete; ++k) {
    char p[64];
    snprintf(p, sizeof p, "/proc/%d/maps", pids[k]);
    int fd = open(p, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
      // Gone is fine; a process that cannot be looked at may map anything.
      if (errno != ENOENT && errno != ESRCH) complete = false;
      continue;
    }
    size_t ll = 0;
    ssize_t got;
    while ((got = read(fd, chunk, sizeof chunk)) > 0) {
      for (ssize_t j = 0; j < got; ++j) {
        if (chunk[j] != '\n') {
          if (ll < sizeof line - 1) line[ll++] = chunk[j];
          continue;
        }
        line[ll] = 0;
        ll = 0;
        if (const char* m = strstr(line, "/.ikernel-shm/mem-")) {
          int id = atoi(m + strlen("/.ikernel-shm/mem-"));
          if (id > 0 && id < kEntries) mapped[id] = true;
        }
      }
    }
    if (ll > 0) {
      line[ll] = 0;
      if (const char* m = strstr(line, "/.ikernel-shm/mem-")) {
        int id = atoi(m + strlen("/.ikernel-shm/mem-"));
        if (id > 0 && id < kEntries) mapped[id] = true;
      }
    }
    close(fd);
  }
  int freed = 0;
  if (complete)
    for (int i = 1; i < kEntries; ++i)
      if (g->entries[i].used && __atomic_load_n(&g->entries[i].ports, __ATOMIC_ACQUIRE) <= 0 && !mapped[i]) {
        free_entry(i);
        ++freed;
      }
  // Next time when as many again have been made (a scan reads every process's maps).
  g->collect_at = g->used * 2 < 1024 ? 1024 : g->used * 2;
  if (g->collect_at > kEntries - 64) g->collect_at = kEntries - 64;
  ILOG(kVm, "memory entries: %d freed, %d in use%s", freed, g->used, complete ? "" : " (a process could not be read)");
}

// One more port names entry i. False if there is no such entry (any more).
bool retain(int i, bool* is_immutable = nullptr) {
  shm::Hold h(g->lock);
  if (i <= 0 || i >= kEntries || !g->entries[i].used) return false;
  __atomic_add_fetch(&g->entries[i].ports, 1, __ATOMIC_ACQ_REL);
  if (is_immutable) *is_immutable = g->entries[i].immutable;
  return true;
}

uint32_t port_for(int i) { return ipc::kobject_port(mig::Kobj::kMemEntry, static_cast<uint64_t>(i)); }

int new_backing(uint64_t len, int* index, bool immutable) {
  int idx;
  {
    shm::Hold h(g->lock);
    if (g->collect_at == 0) g->collect_at = 1024;
    if (g->used >= g->collect_at) collect();
    idx = -1;
    for (int pass = 0; pass < 2 && idx < 0; ++pass) {
      for (int i = 1; i < kEntries; ++i)
        if (!g->entries[i].used) {
          g->entries[i] = {true, immutable, static_cast<int32_t>(getpid()), 1, len};
          idx = i;
          break;
        }
      if (idx < 0 && pass == 0) collect();
    }
    if (idx >= 0) g->used++;
  }
  if (idx < 0) {
    logf("ikernel: out of memory entries");
    return -1;
  }
  char p[path::kMax + 64];
  mkdir(path::shm_dir(), 0777);
  file_of(idx, p, sizeof p);
  int fd = open(p, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
  if (fd < 0 || ftruncate(fd, static_cast<off_t>(len)) != 0) {
    logf("ikernel: memory entry %d of %llu bytes: %s", idx, (unsigned long long)len, strerror(errno));
    if (fd >= 0) close(fd);
    shm::Hold h(g->lock);
    free_entry(idx);
    return -1;
  }
  *index = idx;
  return fd;
}

// Copy readable spans in bulk. The caller decides which faults leave zero-filled pages: the
// rest of the page src + off is in (src need not be page-aligned) is then zeros in dst.
template <typename Fault>
int read_guest_bytes(void* dst, uint64_t src, uint64_t len, Fault fault) {
  const pid_t self = getpid();
  uint64_t off = 0;
  while (off < len) {
    uint64_t rem = len - off;
    struct iovec local{static_cast<uint8_t*>(dst) + off, rem};
    struct iovec remote{reinterpret_cast<void*>(src + off), rem};
    ssize_t got = process_vm_readv(self, &local, 1, &remote, 1, 0);
    if (got > 0) {
      off += static_cast<uint64_t>(got);
      continue;
    }
    if (int kr = fault(src + off, got < 0 ? errno : EFAULT); kr) return kr;
    const uint64_t skip = std::min(len - off, kHostPage - ((src + off) & (kHostPage - 1)));
    memset(static_cast<uint8_t*>(dst) + off, 0, skip);
    off += skip;
  }
  return 0;
}

void safe_copy_from_guest(void* dst, uint64_t src, uint64_t len, int log_idx) {
  read_guest_bytes(dst, src, len, [&](uint64_t addr, int) {
    ILOG(kVm, "memory entry %d: page %#llx unreadable, left zero", log_idx,
         (unsigned long long)addr);
    return 0;
  });
}

// One line of /proc/self/maps: the host mapping containing an address.
struct MapInfo {
  uint64_t lo, hi, offset;
  int prot;
  bool shared;
  char path[path::kMax];
};

thread_local char g_maps_chunk[64 << 10];
thread_local char g_maps_line[1024];

// Streams host mappings from the first one intersecting or following addr.
template <typename Visit>
void visit_maps(uint64_t addr, Visit visit) {
  int fd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
  if (fd < 0) return;
  size_t ll = 0;
  bool done = false;
  ssize_t got;
  auto parse_line = [&]() {
    g_maps_line[ll] = 0;
    ll = 0;
    unsigned long long lo = 0, hi = 0, off = 0;
    char perms[8] = {};
    int pos = 0;
    if (sscanf(g_maps_line, "%llx-%llx %7s %llx %*s %*s%n", &lo, &hi, perms, &off, &pos) < 4)
      return;
    if (hi <= addr) return;
    int prot = (perms[0] == 'r' ? PROT_READ : 0) | (perms[1] == 'w' ? PROT_WRITE : 0) |
               (perms[2] == 'x' ? PROT_EXEC : 0);
    done = !visit(lo, hi, off, prot, perms[3] == 's', g_maps_line + pos);
  };
  while (!done && (got = read(fd, g_maps_chunk, sizeof g_maps_chunk)) > 0) {
    for (ssize_t i = 0; i < got && !done; ++i) {
      if (g_maps_chunk[i] != '\n') {
        if (ll < sizeof g_maps_line - 1) g_maps_line[ll++] = g_maps_chunk[i];
        continue;
      }
      parse_line();
    }
  }
  if (!done && ll > 0) parse_line();
  close(fd);
}

bool map_info(uint64_t addr, MapInfo* out) {
  bool found = false;
  visit_maps(addr, [&](uint64_t lo, uint64_t hi, uint64_t off, int prot, bool shared, const char* p) {
    if (lo <= addr) {
      out->lo = lo;
      out->hi = hi;
      out->offset = off;
      out->prot = prot;
      out->shared = shared;
      while (*p == ' ') ++p;
      snprintf(out->path, sizeof out->path, "%s", p);
      found = true;
    }
    return false;
  });
  return found;
}

// Fast lookup of a local memory-entry mapping covering [addr, addr + len).
bool find_local_covering(uint64_t addr, uint64_t len, LocalMap* out) {
  if (g_local_count.load(std::memory_order_relaxed) == 0) return false;
  LocalGuard lg;
  for (int i = 0; i < g_local_used; ++i) {
    const LocalMap& m = g_local[i];
    if (m.entry_id > 0 && m.lo <= addr && addr + len <= m.hi) {
      *out = m;
      return true;
    }
  }
  return false;
}

// A host VMA can cover multiple adjacent CoW records. Every byte must be logically writable.
bool writable_cow_range(uint64_t addr, uint64_t end) {
  if (g_cow_count.load(std::memory_order_relaxed) == 0) return false;
  LocalGuard lg;
  while (addr < end) {
    uint64_t next = addr;
    for (int i = 0; i < g_local_used; ++i) {
      const LocalMap& m = g_local[i];
      if (m.cow_ro && (m.orig_prot & PROT_WRITE) && m.lo <= addr && m.hi > addr) {
        next = m.hi;
        break;
      }
    }
    if (next == addr) return false;
    addr = next;
  }
  return true;
}

// What mach_vm_copy returns (kern_return_t).
constexpr int kKernInvalidAddress = 1;
constexpr int kKernProtectionFailure = 2;
constexpr int kKernResourceShortage = 6;

// kSnapshot: one private mapping, readable and writable, covers the destination, which a
// CoW snapshot may replace. kBytes: the bytes are copied into the mappings that are there.
enum class CopyTarget { kBytes, kSnapshot };

int mapping_access_failure(uint64_t addr, int prot) {
  // Free guest pages appear in the host's reserved range as PROT_NONE.
  if (prot == PROT_NONE && vm::is_free(vm::round_down(addr), vm::kPage)) return kKernInvalidAddress;
  return kKernProtectionFailure;
}

// A snapshot is a read-only private mapping of a memory entry's file until it is written:
// not for memory that cannot be read, nor code (a file in the app's data cannot be mapped
// executable there).
bool snapshot_prot(int prot) { return (prot & PROT_READ) && !(prot & PROT_EXEC); }

// Checks that every byte of the destination is mapped and writable (as XNU does before it
// overwrites any of it), and picks how a large aligned copy takes the bytes. *prot is the
// guest's protection of a kSnapshot destination.
int classify_copy_target(uint64_t dst, uint64_t size, CopyTarget* target, int* prot) {
  LocalMap local;
  if (find_local_covering(dst, size, &local)) {
    if (!(local.orig_prot & PROT_WRITE)) return kKernProtectionFailure;
    *target = local.shared || !snapshot_prot(local.orig_prot) ? CopyTarget::kBytes : CopyTarget::kSnapshot;
    *prot = local.orig_prot;
    return 0;
  }

  const uint64_t end = dst + size;
  for (int attempt = 0;; ++attempt) {
    uint64_t addr = dst, denied = 0;
    int kr = kKernInvalidAddress;  // if no mapping covers the next byte
    visit_maps(dst, [&](uint64_t lo, uint64_t hi, uint64_t, int host_prot, bool shared, const char*) {
      if (lo > addr) return false;
      const uint64_t next = std::min(hi, end);
      // A CoW snapshot keeps its pages read-only until they are written.
      const bool writable = (host_prot & PROT_WRITE) || writable_cow_range(addr, next);
      if (!writable) {
        denied = addr;
        kr = mapping_access_failure(addr, host_prot);
        return false;
      }
      if (next < end) {
        addr = next;
        return true;
      }
      // Only a whole private mapping, with its protection on the host, takes a snapshot.
      const bool whole = addr == dst && !shared && (host_prot & PROT_WRITE) && snapshot_prot(host_prot);
      *target = whole ? CopyTarget::kSnapshot : CopyTarget::kBytes;
      *prot = host_prot;
      kr = 0;
      return false;
    });
    // make_shareable holds its range read-only while it moves the bytes: wait, then look again.
    if (kr == kKernProtectionFailure && attempt < 2 && vm::write_held(denied)) continue;
    return kr;
  }
}

// Reads the guest's [src, src + size) into bytes. Pages of a readable file mapping that lie
// past the file's end read as zeros; any other fault fails the copy.
int stage_source(void* bytes, uint64_t src, uint64_t size) {
  // Reuse the mapping lookup for repeated page faults in the same file-backed VMA.
  uint64_t file_end = 0;
  return read_guest_bytes(bytes, src, size, [&](uint64_t addr, int error) {
    if (error != EFAULT) return error == ENOMEM ? kKernResourceShortage : kKernInvalidAddress;
    if (addr < file_end) return 0;

    MapInfo mi;
    if (!map_info(addr, &mi)) return kKernInvalidAddress;
    if (!(mi.prot & PROT_READ)) return mapping_access_failure(addr, mi.prot);
    // Retain the existing zero-fill for faults within readable file mappings, including EOF.
    if (mi.path[0] != '/') return kKernInvalidAddress;
    file_end = mi.hi;
    return 0;
  });
}

// Why a write at addr faulted, as mach_vm_copy reports it.
int write_fault_reason(uint64_t addr) {
  MapInfo mi;
  if (!map_info(addr, &mi) || mi.lo > addr) return kKernInvalidAddress;
  // A writable mapping faults where its file no longer covers it.
  if (logical_prot(addr, mi.prot) & PROT_WRITE) return kKernInvalidAddress;
  return mapping_access_failure(addr, mi.prot);
}

// Writes [from, from + size) of ikernel's memory at the guest's dst, without faulting the
// host: a page that cannot be written ends it with the reason.
int write_guest_bytes(uint64_t dst, const void* from, uint64_t size) {
  const pid_t self = getpid();
  uint64_t off = 0;
  int retries = 0;
  while (off < size) {
    struct iovec target{reinterpret_cast<void*>(dst + off), size - off};
    struct iovec source{const_cast<uint8_t*>(static_cast<const uint8_t*>(from) + off), size - off};
    ssize_t got = process_vm_readv(self, &target, 1, &source, 1, 0);
    if (got > 0) {
      off += static_cast<uint64_t>(got);
      retries = 0;
      continue;
    }
    if (got < 0 && errno == ENOMEM) return kKernResourceShortage;
    // Where a guest store would have faulted into on_write_fault or make_shareable's wait:
    // a CoW guard taken since prepare_write, or a range make_shareable holds read-only.
    if (retries++ < 3 && (prepare_write(dst + off, size - off) || vm::write_held(dst + off))) continue;
    return write_fault_reason(dst + off);
  }
  return 0;
}

// Whether a store to every page of [addr, addr + len) would succeed now, asked of the host
// without storing anything: it faults the pages in for writing (Linux 5.14), which changes
// no byte and needs no read access. False where the host cannot say (an older kernel), or a
// page cannot be written: the mappings then tell which, and why.
bool writable_now(uint64_t addr, uint64_t len) {
  constexpr int kMadvPopulateWrite = 23;
  const uint64_t lo = addr & ~(kHostPage - 1);
  const uint64_t hi = (addr + len + kHostPage - 1) & ~(kHostPage - 1);
  const int saved_errno = errno;
  const bool ok = madvise(reinterpret_cast<void*>(lo), hi - lo, kMadvPopulateWrite) == 0;
  errno = saved_errno;
  return ok;
}

// Copies through a staging buffer: the whole source is read before any destination byte is
// written, since it may overlap or alias the destination, or fault. A destination the caller
// has not checked is checked here once the source is known to be good, unless it lies in one
// host page: a write there is whole or not at all. So a copy that cannot finish writes nothing.
int copy_bytes(uint64_t src, uint64_t size, uint64_t dst, bool dst_checked) {
  // A small copy stages on the stack: a mapping made and unmade per call costs more than it.
  constexpr uint64_t kStackStage = 16 << 10;
  alignas(16) uint8_t on_stack[kStackStage];
  uint8_t* bytes = on_stack;
  if (size > kStackStage) {
    void* m = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (m == MAP_FAILED) return kKernResourceShortage;
    bytes = static_cast<uint8_t*>(m);
  }
  int kr = stage_source(bytes, src, size);
  const bool one_page = !((dst ^ (dst + size - 1)) & ~(kHostPage - 1));
  if (!kr) prepare_write(dst, size);
  if (!kr && !dst_checked && !one_page && !writable_now(dst, size)) {
    CopyTarget target;
    int prot;
    kr = classify_copy_target(dst, size, &target, &prot);
  }
  if (!kr) kr = write_guest_bytes(dst, bytes, size);
  if (bytes != on_stack) munmap(bytes, size);
  return kr;
}

// Atomically registers a transient write-guard for [addr, addr + len) so any concurrent
// write while snapshotting flips the guard off (via on_write_fault). Returns true if the
// guard was installed and the range is now read-only.
bool begin_cow_guard(uint64_t addr, uint64_t len, int orig_prot) {
  LocalGuard lg;
  remove_overlap_locked(addr, addr + len);
  LocalMap m{addr, addr + len, 0, 0, orig_prot, true, false, true};
  if (!insert_slot_locked(m)) return false;
  if (orig_prot & PROT_WRITE) {
    if (mprotect(reinterpret_cast<void*>(addr), len, orig_prot & ~PROT_WRITE) != 0) {
      remove_overlap_locked(addr, addr + len);
      return false;
    }
  }
  return true;
}

// Finalizes a cow_guard into a real MAP_PRIVATE | PROT_READ mapping on mem-<idx> if no
// concurrent write invalidated the guard during the snapshot copy.
void commit_cow_guard(uint64_t addr, uint64_t len, int idx, int fd, int orig_prot) {
  LocalGuard lg;
  int slot = -1;
  for (int i = 0; i < g_local_used; ++i) {
    if (g_local[i].lo == addr && g_local[i].hi == addr + len && g_local[i].entry_id == 0 && g_local[i].cow_ro) {
      slot = i;
      break;
    }
  }
  if (slot < 0) return;  // Concurrent writer already dirtied and unprotected the range.
  int ro_prot = orig_prot & ~PROT_WRITE;
  void* r = mmap(reinterpret_cast<void*>(addr), len, ro_prot, MAP_PRIVATE | MAP_FIXED, fd, 0);
  if (r == MAP_FAILED) {
    erase_slot_locked(slot);
    if (orig_prot & PROT_WRITE) mprotect(reinterpret_cast<void*>(addr), len, orig_prot);
    return;
  }
  g_local[slot].entry_id = idx;
  g_local[slot].file_off = 0;
  g_local[slot].immutable = true;
}

void abort_cow_guard(uint64_t addr, uint64_t len) {
  LocalGuard lg;
  for (int i = 0; i < g_local_used; ++i) {
    if (g_local[i].lo == addr && g_local[i].hi == addr + len && g_local[i].entry_id == 0 && g_local[i].cow_ro) {
      int orig = g_local[i].orig_prot;
      erase_slot_locked(i);
      if (orig & PROT_WRITE) mprotect(reinterpret_cast<void*>(addr), len, orig);
      return;
    }
  }
}

// Fallback /proc/self/maps check for a shared mem-* mapping (only needed if LocalMap
// missed, e.g. after eviction on an unusually huge process).
int entry_backing_maps(uint64_t addr) {
  MapInfo mi;
  if (!map_info(addr, &mi)) return -1;
  const char* m = strstr(mi.path, "/.ikernel-shm/mem-");
  return m && !strstr(m, "(deleted)") ? atoi(m + strlen("/.ikernel-shm/mem-")) : -1;
}

}  // namespace

void init() { ensure_table(); }

// Called with the IPC lock held: takes no lock of its own (an entry a port names is not
// freed under it, so the count is all that changes).
void port_gone(uint64_t index) {
  if (!g || index == 0 || index >= kEntries) return;
  __atomic_sub_fetch(&g->entries[index].ports, 1, __ATOMIC_ACQ_REL);
}

bool on_write_fault(uint64_t addr) {
  if (g_cow_count.load(std::memory_order_relaxed) == 0) return false;
  LocalGuard lg;
  for (int i = 0; i < g_local_used; ++i) {
    LocalMap& m = g_local[i];
    if (m.cow_ro && addr >= m.lo && addr < m.hi) {
      if (!(m.orig_prot & PROT_WRITE)) return false;
      uint64_t lo = m.lo, hi = m.hi;
      int prot = m.orig_prot;
      erase_slot_locked(i);
      mprotect(reinterpret_cast<void*>(lo), hi - lo, prot);
      return true;
    }
  }
  return false;
}

bool prepare_write(uint64_t addr, uint64_t len) {
  if (!len || g_cow_count.load(std::memory_order_relaxed) == 0) return false;
  uint64_t hi = addr + len;
  if (hi < addr) return false;
  bool changed = false;
  LocalGuard lg;
  for (int i = g_local_used - 1; i >= 0; --i) {
    LocalMap& m = g_local[i];
    if (m.cow_ro && (m.orig_prot & PROT_WRITE) && m.lo < hi && m.hi > addr) {
      uint64_t mlo = m.lo, mhi = m.hi;
      int prot = m.orig_prot;
      erase_slot_locked(i);
      mprotect(reinterpret_cast<void*>(mlo), mhi - mlo, prot);
      changed = true;
    }
  }
  return changed;
}

void on_unmap(uint64_t addr, uint64_t len) {
  if (!len || g_local_count.load(std::memory_order_relaxed) == 0) return;
  LocalGuard lg;
  remove_overlap_locked(addr, addr + len);
}

void on_protect(uint64_t addr, uint64_t len, int new_prot) {
  if (!len || g_local_count.load(std::memory_order_relaxed) == 0) return;
  uint64_t lo = addr, hi = addr + len;
  LocalGuard lg;
  if ((new_prot & PROT_WRITE) || !(new_prot & PROT_READ)) {
    // Becoming writable (may be dirtied without faulting) or unreadable: drop CoW/shared tracking.
    remove_overlap_locked(lo, hi);
    return;
  }
  // Remaining read-only (PROT_READ or PROT_READ|PROT_EXEC): keep cow_ro clean, update orig_prot.
  for (int i = g_local_used - 1; i >= 0; --i) {
    if (i >= g_local_used) continue;
    LocalMap& m = g_local[i];
    if (m.hi <= lo || m.lo >= hi) continue;
    if (lo <= m.lo && hi >= m.hi) {
      m.orig_prot = new_prot;
    } else {
      // Partial protect: remove and re-insert split pieces with updated orig_prot.
      LocalMap orig = m;
      erase_slot_locked(i);
      if (orig.lo < lo) {
        LocalMap left = orig;
        left.hi = lo;
        if (!insert_slot_locked(left) && left.cow_ro && (left.orig_prot & PROT_WRITE))
          mprotect(reinterpret_cast<void*>(left.lo), left.hi - left.lo, left.orig_prot);
      }
      LocalMap mid = orig;
      mid.lo = std::max(orig.lo, lo);
      mid.hi = std::min(orig.hi, hi);
      mid.file_off += (mid.lo - orig.lo);
      mid.orig_prot = new_prot;
      insert_slot_locked(mid);
      if (hi < orig.hi) {
        LocalMap right = orig;
        right.lo = hi;
        right.file_off += (hi - orig.lo);
        if (!insert_slot_locked(right) && right.cow_ro && (right.orig_prot & PROT_WRITE))
          mprotect(reinterpret_cast<void*>(right.lo), right.hi - right.lo, right.orig_prot);
      }
    }
  }
}

void reset_local() {
  // Called during exec (single-threaded after fork): clear the spinlock directly in case
  // another parent thread held it at the moment of fork(), matching vm::reset().
  g_local_lock.clear(std::memory_order_relaxed);
  memset(g_local, 0, sizeof g_local);
  g_local_used = 0;
  g_local_count.store(0, std::memory_order_relaxed);
  g_cow_count.store(0, std::memory_order_relaxed);
}

void reset_lock_after_fork() {
  g_local_lock.clear(std::memory_order_relaxed);
}

int logical_prot(uint64_t addr, int host_prot) {
  if (g_cow_count.load(std::memory_order_relaxed) == 0) return host_prot;
  LocalGuard lg;
  for (int i = 0; i < g_local_used; ++i) {
    const LocalMap& m = g_local[i];
    if (m.cow_ro && addr >= m.lo && addr < m.hi) return m.orig_prot;
  }
  return host_prot;
}

int vm_copy(uint64_t src, uint64_t size, uint64_t dst) {
  if (!size) return 0;
  if (!vm::range_in_guest(src, size) || !vm::range_in_guest(dst, size)) return kKernInvalidAddress;

  // Small, unaligned, or overlapping copies take the bytes.
  if (size < kCowMinSize || ((src | dst | size) & (vm::kPage - 1)) ||
      (src < dst + size && dst < src + size))
    return copy_bytes(src, size, dst, /*dst_checked=*/false);

  CopyTarget target;
  int dst_prot;
  if (int kr = classify_copy_target(dst, size, &target, &dst_prot); kr) return kr;
  if (target == CopyTarget::kBytes) return copy_bytes(src, size, dst, /*dst_checked=*/true);
  // The snapshot keeps the destination's protection, write-protected until it is written.
  const int snap_prot = dst_prot & ~PROT_WRITE;

  ensure_table();

  // Fast path 1: src is already backed by a clean immutable CoW snapshot in LocalMap.
  LocalMap sm;
  if (find_local_covering(src, size, &sm) && sm.cow_ro && sm.immutable) {
    bool imm = false;
    if (retain(sm.entry_id, &imm) && imm) {
      int fd = fd_for(sm.entry_id, /*rdonly=*/true);
      if (fd >= 0) {
        uint64_t foff = sm.file_off + (src - sm.lo);
        bool mapped_ok = false;
        {
          LocalGuard lg;
          remove_overlap_locked(dst, dst + size);
          LocalMap dm{dst, dst + size, sm.entry_id, foff, dst_prot, true, false, true};
          if (insert_slot_locked(dm)) {
            vm::note_ro_cache_write(dst, size);
            void* r = mmap(reinterpret_cast<void*>(dst), size, snap_prot, MAP_PRIVATE | MAP_FIXED,
                           fd, static_cast<off_t>(foff));
            if (r != MAP_FAILED) {
              mapped_ok = true;
            } else {
              remove_overlap_locked(dst, dst + size);
            }
          }
        }
        close(fd);
        port_gone(static_cast<uint64_t>(sm.entry_id));
        if (mapped_ok) {
          ILOG(kVm, "vm_copy zero-copy %#llx+%#llx -> %#llx (entry %d)",
               (unsigned long long)src, (unsigned long long)size, (unsigned long long)dst, sm.entry_id);
          return 0;
        }
      } else {
        port_gone(static_cast<uint64_t>(sm.entry_id));
      }
    }
  }

  // Fast path 2: first large copy of a private readable mapping -> create ONE immutable
  // snapshot entry, remap both src (if private) and dst as MAP_PRIVATE|PROT_READ CoW.
  MapInfo mi;
  if (map_info(src, &mi) && mi.lo <= src && src + size <= mi.hi && (mi.prot & PROT_READ)) {
    int idx = -1;
    int fd = new_backing(size, &idx, /*immutable=*/true);
    if (fd >= 0) {
      bool guarded = !mi.shared && begin_cow_guard(src, size, mi.prot);
      void* tmp = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
      if (tmp != MAP_FAILED) {
        safe_copy_from_guest(tmp, src, size, idx);
        munmap(tmp, size);

        if (guarded) commit_cow_guard(src, size, idx, fd, mi.prot);

        bool dst_ok = false;
        {
          LocalGuard lg;
          remove_overlap_locked(dst, dst + size);
          LocalMap dm{dst, dst + size, idx, 0, dst_prot, true, false, true};
          if (insert_slot_locked(dm)) {
            vm::note_ro_cache_write(dst, size);
            void* r = mmap(reinterpret_cast<void*>(dst), size, snap_prot, MAP_PRIVATE | MAP_FIXED, fd, 0);
            if (r != MAP_FAILED) {
              dst_ok = true;
            } else {
              remove_overlap_locked(dst, dst + size);
            }
          }
        }
        close(fd);
        port_gone(static_cast<uint64_t>(idx));
        if (dst_ok) {
          ILOG(kVm, "vm_copy snapshot %#llx+%#llx -> %#llx (new entry %d)",
               (unsigned long long)src, (unsigned long long)size, (unsigned long long)dst, idx);
          return 0;
        }
      } else {
        if (guarded) abort_cow_guard(src, size);
        close(fd);
        port_gone(static_cast<uint64_t>(idx));
      }
    }
  }

  return copy_bytes(src, size, dst, /*dst_checked=*/true);
}

int make_entry(uint64_t* size, uint64_t offset, uint32_t permission, uint32_t parent, uint32_t* name) {
  ensure_table();
  uint64_t len = vm::round_up(*size);
  if (!len) return 4;
  if (parent) {
    uint64_t pidx = 0;
    if (ipc::kobject_of(parent, &pidx) != mig::Kobj::kMemEntry || !retain(static_cast<int>(pidx))) return 4;
    // A sub-range of an existing entry: share its object (offsets are applied at map).
    *name = port_for(static_cast<int>(pidx));
    return 0;
  }

  const bool named_create = (permission & 0x020000 /*NAMED_CREATE*/) != 0;
  const bool want_copy = (permission & 0x200000 /*VM_COPY*/) != 0;
  uint64_t addr = 0;

  if (!named_create) {
    addr = vm::round_down(offset);
    if (!vm::range_in_guest(addr, len)) return 1;

    // Check LocalMap FIRST (O(1), no /proc/self/maps scan, no throwaway backing file!).
    LocalMap lm;
    if (find_local_covering(addr, len, &lm) && lm.lo == addr && lm.file_off == 0) {
      if (want_copy && lm.cow_ro && lm.immutable) {
        bool imm = false;
        if (retain(lm.entry_id, &imm) && imm) {
          *size = len;
          *name = port_for(lm.entry_id);
          ILOG(kVm, "memory entry from %#llx: zero-copy shares immutable entry %d",
               (unsigned long long)offset, lm.entry_id);
          return 0;
        }
      } else if (!want_copy && lm.shared && !lm.immutable) {
        bool imm = false;
        if (retain(lm.entry_id, &imm) && !imm) {
          *size = len;
          *name = port_for(lm.entry_id);
          ILOG(kVm, "memory entry from %#llx: shares entry %d", (unsigned long long)offset, lm.entry_id);
          return 0;
        }
      }
    }

    // Fallback check only when creating a shared entry from an existing shared entry not in LocalMap.
    if (!want_copy && g_local_count.load(std::memory_order_relaxed) >= kLocalMaps) {
      int shared_id = entry_backing_maps(addr);
      bool imm = false;
      if (shared_id > 0 && retain(shared_id, &imm)) {
        if (!imm) {
          *size = len;
          *name = port_for(shared_id);
          ILOG(kVm, "memory entry from %#llx: shares entry %d", (unsigned long long)offset, shared_id);
          return 0;
        }
        port_gone(static_cast<uint64_t>(shared_id));
      }
    }
  }

  int idx = -1;
  int fd = new_backing(len, &idx, /*immutable=*/!named_create && want_copy);
  if (fd < 0) return 6;  // KERN_RESOURCE_SHORTAGE

  if (!named_create) {
    // If making a large VM_COPY snapshot from a private mapping, also CoW-guard src so any
    // repeat VM_COPY on the same unmodified buffer hits zero-copy too.
    bool guarded = false;
    int orig_prot = PROT_READ | PROT_WRITE;
    if (want_copy && len >= kCowMinSize) {
      MapInfo mi;
      if (map_info(addr, &mi) && mi.lo <= addr && addr + len <= mi.hi && !mi.shared && (mi.prot & PROT_READ)) {
        orig_prot = mi.prot;
        guarded = begin_cow_guard(addr, len, orig_prot);
      }
    }

    void* tmp = mmap(nullptr, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (tmp == MAP_FAILED) {
      if (guarded) abort_cow_guard(addr, len);
      close(fd);
      port_gone(static_cast<uint64_t>(idx));
      return 6;
    }
    safe_copy_from_guest(tmp, addr, len, idx);
    munmap(tmp, len);

    if (want_copy) {
      if (guarded) commit_cow_guard(addr, len, idx, fd, orig_prot);
    } else {
      // Shared extract (VM_SHARE or plain named entry): replace owner's mapping with MAP_SHARED
      // so both sides see the same pages, and record it in LocalMap.
      vm::note_ro_cache_write(addr, len);
      {
        LocalGuard lg;
        remove_overlap_locked(addr, addr + len);
      }
      if (mmap(reinterpret_cast<void*>(addr), len, PROT_READ | PROT_WRITE,
               MAP_SHARED | MAP_FIXED, fd, 0) == MAP_FAILED) {
        close(fd);
        port_gone(static_cast<uint64_t>(idx));
        return 1;
      }
      LocalGuard lg;
      insert_slot_locked({addr, addr + len, idx, 0, PROT_READ | PROT_WRITE, false, true, false});
    }
  }

  close(fd);
  *size = len;
  *name = port_for(idx);  // takes over the reference the entry was made with
  ILOG(kVm, "memory entry %d: %#llx bytes (flags %#x) from %#llx", idx, (unsigned long long)len, permission,
       (unsigned long long)offset);
  return 0;
}

int map_entry(uint64_t index, uint64_t* addr_io, uint64_t size, uint64_t mask, uint32_t flags,
              uint64_t offset, bool copy, int cur_prot) {
  ensure_table();
  Entry e{};
  {
    shm::Hold h(g->lock);
    if (index == 0 || index >= kEntries) return 4;
    e = g->entries[index];
  }
  if (!e.used) return 4;
  if (!size) size = e.size > offset ? e.size - offset : 0;
  uint64_t len = vm::round_up(size);
  if (!len) return 4;

  const bool use_private = copy || e.immutable;
  const bool need_grow = offset + len > e.size;
  int fd = fd_for(static_cast<int>(index), /*rdonly=*/use_private && !need_grow);
  if (fd < 0) return 4;
  // The mapping may reach past the object's end (rounded sizes, offsets into it): grow
  // the file so those pages read as zeros instead of raising SIGBUS.
  if (need_grow) {
    struct stat st;
    if (fstat(fd, &st) == 0 && static_cast<uint64_t>(st.st_size) < offset + len)
      (void)ftruncate(fd, static_cast<off_t>(offset + len));
  }
  uint64_t addr = *addr_io;
  // Reserve the range like an anonymous allocation, then put the object there.
  int kr = vm::map_anon(&addr, len, mask, flags, PROT_NONE);
  if (kr) { close(fd); return kr; }
  int prot = cur_prot ? cur_prot : PROT_READ;
  // For immutable CoW snapshots >= kCowMinSize, map write-protected initially and track in
  // LocalMap so immediate client `mach_vm_copy` (e.g. CSStore moving into a tagged heap
  // range) stays zero-copy; any guest write transparently unprotects via on_write_fault().
  bool track_cow = e.immutable && len >= kCowMinSize && (prot & PROT_READ);
  int map_prot = track_cow ? (prot & ~PROT_WRITE) : prot;
  bool tracked = false;
  if (track_cow) {
    LocalGuard lg;
    remove_overlap_locked(addr, addr + len);
    tracked = insert_slot_locked({addr, addr + len, static_cast<int>(index), offset, prot, true, false, true});
    if (!tracked) map_prot = prot;
  }
  void* r = mmap(reinterpret_cast<void*>(addr), len, map_prot,
                 (use_private ? MAP_PRIVATE : MAP_SHARED) | MAP_FIXED, fd, static_cast<off_t>(offset));
  close(fd);
  if (r == MAP_FAILED) {
    if (tracked) on_unmap(addr, len);
    vm::release(addr, len);
    return 3;
  }
  if (!tracked) {
    LocalGuard lg;
    remove_overlap_locked(addr, addr + len);
    if (!use_private) {
      insert_slot_locked({addr, addr + len, static_cast<int>(index), offset, prot, false, true, false});
    } else if (e.immutable && !(prot & PROT_WRITE)) {
      insert_slot_locked({addr, addr + len, static_cast<int>(index), offset, prot, true, false, true});
    }
  }
  *addr_io = addr;
  ILOG(kVm, "map memory entry %llu at %#llx+%#llx", (unsigned long long)index, (unsigned long long)addr,
       (unsigned long long)len);
  return 0;
}

namespace {

// mach_vm_remap without copy: the pages at [start, start + len) at dst too, so that a
// write at either address is read at the other (AttributeGraph grows its table so and keeps
// using pointers into the old one: with a copy, every SwiftUI program stopped at
// "attribute failed to set an initial value" once its table had grown). Shared memory is
// mapped again; private anonymous memory first becomes shared memory of this process. False,
// with dst to be filled another way, where part of the range is neither.
bool share_range(uint64_t start, uint64_t len, uint64_t dst, const MapInfo* first_mi) {
  for (uint64_t p = start; p < start + len;) {
    MapInfo mi;
    if (p == start && first_mi) {
      mi = *first_mi;
    } else if (!map_info(p, &mi)) {
      return false;
    }
    const uint64_t n = (mi.hi < start + len ? mi.hi : start + len) - p;
    if (!mi.shared) {
      const bool anonymous = mi.path[0] == 0 || mi.path[0] == '[';
      if (!anonymous || (mi.prot & PROT_EXEC) || !vm::make_shareable(p, n, mi.prot)) return false;
    }
    if (!vm::share_at(p, n, dst + (p - start))) return false;
    p += n;
  }
  return true;
}

}  // namespace

int remap(uint64_t* addr_io, uint64_t size, uint64_t mask, uint32_t flags, uint64_t src, bool copy,
          int* cur, int* max) {
  uint64_t off_in_page = src & (vm::kPage - 1);
  uint64_t start = vm::round_down(src);
  uint64_t len = vm::round_up(size + off_in_page);
  if (!vm::range_in_guest(start, len)) return 1;
  // Unprotect CoW src before shared remap so share_range sees the real private/shared state,
  // and preserve logical guest protection for both copy and shared paths.
  if (!copy) prepare_write(start, len);
  MapInfo mi;
  if (!map_info(start, &mi)) return 1;
  mi.prot = logical_prot(start, mi.prot);
  uint64_t addr = *addr_io;
  int kr = vm::map_anon(&addr, len, mask, flags, PROT_NONE);
  if (kr) return kr;
  bool whole = start + len <= mi.hi;
  bool done = false;
  const bool shared = !copy && share_range(start, len, addr, &mi);
  if (shared) {
    done = true;
  } else if (whole && mi.path[0] == '/') {
    // File-backed (shared cache, a memory entry): map the same file pages, shared for a
    // memory entry without copy, private otherwise; code stays executable.
    int fd = open(mi.path, (mi.prot & PROT_WRITE) && mi.shared ? O_RDWR | O_CLOEXEC : O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
      int mf = (mi.shared && !copy ? MAP_SHARED : MAP_PRIVATE) | MAP_FIXED;
      int prot = mi.prot;
      if (!mi.shared) prot |= mi.prot & PROT_WRITE;
      void* r = mmap(reinterpret_cast<void*>(addr), len, prot, mf, fd,
                     static_cast<off_t>(mi.offset + (start - mi.lo)));
      close(fd);
      done = r != MAP_FAILED;
      // Private writable data may differ from the file: copy the current bytes.
      if (done && !mi.shared && (mi.prot & PROT_WRITE)) {
        safe_copy_from_guest(reinterpret_cast<void*>(addr), start, len, -1);
      }
    }
  }
  if (!done) {
    // Anonymous memory: a copy (sharing would need the source moved into a file).
    if (!copy) ILOG(kMissing, "mach_vm_remap %#llx: shared remap of anonymous memory done as a copy",
                    (unsigned long long)src);
    mmap(reinterpret_cast<void*>(addr), len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
    safe_copy_from_guest(reinterpret_cast<void*>(addr), start, len, -1);
    mprotect(reinterpret_cast<void*>(addr), len, mi.prot);
  }
  *addr_io = addr + off_in_page;
  *cur = mi.prot;
  *max = 7;
  ILOG(kVm, "remap %#llx+%#llx -> %#llx (%s)", (unsigned long long)src, (unsigned long long)size,
       (unsigned long long)*addr_io, shared ? "the same pages" : done ? mi.path : "copy");
  return 0;
}

}  // namespace idroid::memobj
