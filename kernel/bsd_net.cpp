// SPDX-License-Identifier: GPL-3.0-or-later

// Darwin Internet sockets and Network.framework's network path queries.
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/tcp.h>
#include <sys/eventfd.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string_view>
#include <vector>

#include "darwin.h"
#include "gen/trap_names.inc"
#include "kevent.h"
#include "log.h"
#include "memobj.h"
#include "trap.h"
#include "vm.h"

namespace idroid { extern char g_exe_path[1024]; }

namespace idroid::trap {
namespace {
using namespace idroid::gen;
namespace d = idroid::darwin;

template <typename T>
T* gp(uint64_t addr) { return reinterpret_cast<T*>(addr); }
Sys host(long r) { return r < 0 ? Sys::fail(d::err(errno)) : Sys::ok(static_cast<uint64_t>(r)); }

constexpr uint32_t kInterfaceIndex = 4;
constexpr int kIpOutIf = 0x25e0;

// IPv4 and IPv6 have the same layout after Darwin's length and family bytes.
struct Address {
  sockaddr_storage storage{};
  socklen_t len = sizeof storage;

  sockaddr* ptr() { return reinterpret_cast<sockaddr*>(&storage); }

  int read(uint64_t addr, uint32_t size) {
    if (size < 2) return d::EINVAL_;
    if (!vm::range_in_guest(addr, size)) return d::EFAULT_;
    auto* src = gp<uint8_t>(addr);
    int family = src[1] == 2 ? AF_INET : src[1] == 30 ? AF_INET6 : AF_UNSPEC;
    if (!family) return d::EAFNOSUPPORT_;
    len = family == AF_INET ? sizeof(sockaddr_in) : sizeof(sockaddr_in6);
    if (size < len) return d::EINVAL_;
    memcpy(&storage, src, len);
    storage.ss_family = family;
    return 0;
  }

  void write(void* dst, uint32_t* size, uint32_t cap) {
    if (storage.ss_family != AF_INET && storage.ss_family != AF_INET6) {
      *size = 0;
      return;
    }
    uint8_t family = storage.ss_family == AF_INET ? 2 : 30;
    auto* bytes = reinterpret_cast<uint8_t*>(&storage);
    bytes[0] = len;
    bytes[1] = family;
    memcpy(dst, bytes, std::min(cap, len));
    *size = len;
  }
};

int message_flags(uint32_t flags) {
  return ((flags & 2) ? MSG_PEEK : 0) | ((flags & 0x40) ? MSG_WAITALL : 0) |
         ((flags & 0x80) ? MSG_DONTWAIT : 0);
}

// Darwin's msghdr has 32-bit vector and control lengths. The iovec array
// itself has the native arm64 layout. No Darwin control messages pass to Linux.
Sys socket_message(int fd, uint64_t addr, int flags, bool receive) {
  struct Header {
    uint64_t name;
    uint32_t name_len;
    iovec* iov;
    int32_t count;
    uint64_t control;
    uint32_t control_len, flags;
  };
  if (!vm::range_in_guest(addr, sizeof(Header))) return Sys::fail(d::EFAULT_);
  Header h;
  memcpy(&h, gp<void>(addr), sizeof h);
  if (h.count < 0 || h.count > 1024) return Sys::fail(d::EINVAL_);
  const uint64_t iov_addr = reinterpret_cast<uint64_t>(h.iov);
  if (h.count && !vm::range_in_guest(iov_addr, static_cast<size_t>(h.count) * sizeof(iovec)))
    return Sys::fail(d::EFAULT_);
  std::vector<iovec> iov(static_cast<size_t>(h.count));
  if (h.count) memcpy(iov.data(), h.iov, iov.size() * sizeof(iovec));
  for (const auto& v : iov) {
    const uint64_t base = reinterpret_cast<uint64_t>(v.iov_base);
    if (v.iov_len && !vm::range_in_guest(base, v.iov_len)) return Sys::fail(d::EFAULT_);
    if (receive && v.iov_len) memobj::prepare_write(base, v.iov_len);
  }
  msghdr msg{};
  msg.msg_iov = iov.data();
  msg.msg_iovlen = iov.size();
  Address peer;
  if (h.name) {
    if (receive) {
      size_t nlen = std::min(h.name_len, 28u);
      if (!vm::range_in_guest(h.name, nlen)) return Sys::fail(d::EFAULT_);
      if (nlen) memobj::prepare_write(h.name, nlen);
    } else if (int e = peer.read(h.name, h.name_len)) {
      return Sys::fail(e);
    }
    msg.msg_name = peer.ptr();
    msg.msg_namelen = peer.len;
  }
  if (!receive) {
    if (h.control_len) return Sys::fail(d::ENOTSUP_);
    return host(sendmsg(fd, &msg, flags | MSG_NOSIGNAL));
  }
  memobj::prepare_write(addr, sizeof(Header));
  ssize_t r = recvmsg(fd, &msg, flags);
  if (r < 0) return Sys::fail(d::err(errno));
  if (h.name) {
    peer.len = msg.msg_namelen;
    peer.write(gp<void>(h.name), &h.name_len, std::min(h.name_len, 28u));
  }
  h.control_len = 0;
  h.flags = ((msg.msg_flags & MSG_TRUNC) ? 0x10 : 0) | ((msg.msg_flags & MSG_CTRUNC) ? 0x20 : 0);
  memcpy(gp<void>(addr), &h, sizeof h);
  return Sys::ok(r);
}

Sys open_socket(int domain, int type, int protocol) {
  if (domain == 2 || domain == 30) {
    if ((type != SOCK_STREAM && type != SOCK_DGRAM) ||
        (protocol && protocol != IPPROTO_TCP && protocol != IPPROTO_UDP))
      return Sys::fail(d::EPROTONOSUPPORT_);
    return host(socket(domain == 2 ? AF_INET : AF_INET6, type, protocol));
  }
  // PF_SYSTEM: configd needs an event socket even when no events arrive.
  if (domain == 32 && protocol == 1) return host(eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK));
  if (domain == 32 && protocol == 2) {
    // Keep the other end of the inert kernel control socket outside the guest's fd range.
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0, pair)) return Sys::fail(d::err(errno));
    int keep = fcntl(pair[1], F_DUPFD_CLOEXEC, 900);
    close(pair[1]);
    if (keep < 0) { close(pair[0]); return Sys::fail(d::EMFILE_); }
    return Sys::ok(pair[0]);
  }
  ILOG(kMissing, "socket domain %d type %d protocol %d", domain, type, protocol);
  return Sys::fail(d::EAFNOSUPPORT_);
}

Sys connect_socket(int fd, Address& dst) {
  Sys result = host(connect(fd, dst.ptr(), dst.len));
  if (!result.err || result.err == d::EINPROGRESS_) kevent::socket_connecting(fd);
  return result;
}

Sys socket_option(int fd, const uint64_t* a, bool get) {
  int level = a[1], opt = a[2];
  int domain;
  socklen_t domain_len = sizeof domain;
  if (getsockopt(fd, SOL_SOCKET, SO_DOMAIN, &domain, &domain_len) ||
      (domain != AF_INET && domain != AF_INET6)) {
    // The event descriptor and local socket pairs have advisory options.
    if (get && a[3] && a[4]) {
      if (!vm::range_in_guest(a[4], sizeof(uint32_t))) return Sys::fail(d::EFAULT_);
      uint32_t cap = std::min(*gp<uint32_t>(a[4]), 4096u);
      if (cap) {
        if (!vm::range_in_guest(a[3], cap)) return Sys::fail(d::EFAULT_);
        memobj::prepare_write(a[3], cap);
        memset(gp<void>(a[3]), 0, cap);
      }
    }
    return Sys::ok();
  }
  const bool out_if = get && level == IPPROTO_IP && opt == kIpOutIf;
  const bool bound_if = (level == IPPROTO_IP && opt == 25) || (level == IPPROTO_IPV6 && opt == 125);
  if (bound_if) {
    if (!get) {
      if (a[4] < sizeof(uint32_t) || !vm::range_in_guest(a[3], sizeof(uint32_t))) return Sys::fail(d::EFAULT_);
      uint32_t idx = *gp<uint32_t>(a[3]);
      return (idx == 0 || idx == kInterfaceIndex) ? Sys::ok() : Sys::fail(d::err(EADDRNOTAVAIL));
    }
    auto* len = gp<socklen_t>(a[4]);
    if (!vm::range_in_guest(a[4], sizeof *len) || !vm::range_in_guest(a[3], sizeof(uint32_t)))
      return Sys::fail(d::EFAULT_);
    if (*len < sizeof(uint32_t)) return Sys::fail(d::EINVAL_);
    memobj::prepare_write(a[3], sizeof(uint32_t));
    memobj::prepare_write(a[4], sizeof *len);
    *len = sizeof(uint32_t);
    *gp<uint32_t>(a[3]) = kInterfaceIndex;
    return Sys::ok();
  }
  if (level == 0xffff) {
    level = SOL_SOCKET;
    switch (opt) {
      case 4: opt = SO_REUSEADDR; break;
      case 8: opt = SO_KEEPALIVE; break;
      case 0x20: opt = SO_BROADCAST; break;
      case 0x80:
      case 0x1080: opt = SO_LINGER; break;
      case 0x200: opt = SO_REUSEPORT; break;
      case 0x1001: opt = SO_SNDBUF; break;
      case 0x1002: opt = SO_RCVBUF; break;
      case 0x1005: opt = SO_SNDTIMEO; break;
      case 0x1006: opt = SO_RCVTIMEO; break;
      case 0x1007: opt = SO_ERROR; break;
      case 0x1008: opt = SO_TYPE; break;
      case 0x1022: {  // SO_NOSIGPIPE: send uses MSG_NOSIGNAL
        if (!get) return Sys::ok();
        auto* len = gp<socklen_t>(a[4]);
        if (!vm::range_in_guest(a[4], sizeof *len) || !vm::range_in_guest(a[3], sizeof(int)))
          return Sys::fail(d::EFAULT_);
        if (*len < sizeof(int)) return Sys::fail(d::EINVAL_);
        memobj::prepare_write(a[3], sizeof(int));
        memobj::prepare_write(a[4], sizeof *len);
        *len = sizeof(int);
        *gp<int>(a[3]) = 1;
        return Sys::ok();
      }
      default: return Sys::fail(d::ENOPROTOOPT_);
    }
  } else if (level == IPPROTO_IP && opt == 3) {
    opt = IP_TOS;
  } else if (level == IPPROTO_TCP) {
    switch (opt) {
      case 1: opt = TCP_NODELAY; break;
      case 0x10: opt = TCP_KEEPIDLE; break;
      case 0x101: opt = TCP_KEEPINTVL; break;
      case 0x102: opt = TCP_KEEPCNT; break;
#ifdef TCP_NOTSENT_LOWAT
      case 0x201: opt = TCP_NOTSENT_LOWAT; break;
#endif
      default: return Sys::fail(d::ENOPROTOOPT_);
    }
  } else if (level == IPPROTO_IPV6 && opt == 27) {
    opt = IPV6_V6ONLY;
  } else if (!out_if) {
    return Sys::fail(d::ENOPROTOOPT_);
  }
  if (level == SOL_SOCKET && (opt == SO_SNDTIMEO || opt == SO_RCVTIMEO)) {
    struct DarwinTimeval { int64_t tv_sec; int32_t tv_usec; int32_t pad; };
    if (!get) {
      if (a[4] < sizeof(DarwinTimeval)) return Sys::fail(d::EINVAL_);
      if (!vm::range_in_guest(a[3], sizeof(DarwinTimeval))) return Sys::fail(d::EFAULT_);
      DarwinTimeval dtv{};
      memcpy(&dtv, gp<void>(a[3]), sizeof dtv);
      if (dtv.tv_sec < 0 || dtv.tv_usec < 0 || dtv.tv_usec >= 1000000) return Sys::fail(d::err(EDOM));
      timeval ltv{static_cast<time_t>(dtv.tv_sec), static_cast<suseconds_t>(dtv.tv_usec)};
      return host(setsockopt(fd, level, opt, &ltv, sizeof ltv));
    }
    auto* len = gp<socklen_t>(a[4]);
    if (!vm::range_in_guest(a[4], sizeof *len) || !vm::range_in_guest(a[3], sizeof(DarwinTimeval)))
      return Sys::fail(d::EFAULT_);
    if (*len < sizeof(DarwinTimeval)) return Sys::fail(d::EINVAL_);
    timeval ltv{};
    socklen_t llen = sizeof ltv;
    if (getsockopt(fd, level, opt, &ltv, &llen) < 0) return Sys::fail(d::err(errno));
    DarwinTimeval dtv{static_cast<int64_t>(ltv.tv_sec), static_cast<int32_t>(ltv.tv_usec), 0};
    memobj::prepare_write(a[3], sizeof dtv);
    memcpy(gp<void>(a[3]), &dtv, sizeof dtv);
    memobj::prepare_write(a[4], sizeof *len);
    *len = sizeof dtv;
    return Sys::ok();
  }
  if (!get) {
    if (a[4] && !vm::range_in_guest(a[3], a[4])) return Sys::fail(d::EFAULT_);
    return host(setsockopt(fd, level, opt, gp<void>(a[3]), a[4]));
  }
  auto* len = gp<socklen_t>(a[4]);
  if (out_if || (level == SOL_SOCKET && opt == SO_ERROR)) {
    if (!vm::range_in_guest(a[4], sizeof *len) || !vm::range_in_guest(a[3], sizeof(int)))
      return Sys::fail(d::EFAULT_);
    if (*len < sizeof(int)) return Sys::fail(d::EINVAL_);
    int value = 0;
    socklen_t vlen = sizeof value;
    if (out_if) {
      // Network.framework associates a connected socket with its NECP path.
      sockaddr_storage peer{};
      socklen_t size = sizeof peer;
      if (!getpeername(fd, reinterpret_cast<sockaddr*>(&peer), &size)) value = kInterfaceIndex;
      else if (errno != ENOTCONN) return Sys::fail(d::err(errno));
    } else {
      if (getsockopt(fd, level, opt, &value, &vlen) < 0) return Sys::fail(d::err(errno));
      if (value) value = d::err(value);
    }
    memobj::prepare_write(a[3], sizeof(int));
    memobj::prepare_write(a[4], sizeof *len);
    *len = vlen;
    *gp<int>(a[3]) = value;
    return Sys::ok();
  }
  if (!vm::range_in_guest(a[4], sizeof(socklen_t))) return Sys::fail(d::EFAULT_);
  socklen_t capacity = *len;
  if (capacity && !vm::range_in_guest(a[3], capacity)) return Sys::fail(d::EFAULT_);
  if (capacity) memobj::prepare_write(a[3], capacity);
  memobj::prepare_write(a[4], sizeof(socklen_t));
  if (getsockopt(fd, level, opt, gp<void>(a[3]), &capacity) < 0) return Sys::fail(d::err(errno));
  *len = capacity;
  return Sys::ok();
}

// A UDP connect selects a route without sending any packets.
bool ipv4_route() {
  int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  if (fd < 0) return false;
  sockaddr_in dst{};
  dst.sin_family = AF_INET;
  dst.sin_port = htons(80);
  dst.sin_addr.s_addr = htonl(0xc0000201);
  bool ok = connect(fd, reinterpret_cast<sockaddr*>(&dst), sizeof dst) == 0;
  close(fd);
  return ok;
}

Sys necp_action(const uint64_t* a) {
  auto* id = gp<uint8_t>(a[2]);
  auto* buf = gp<uint8_t>(a[4]);
  size_t size = a[5];
  if (a[3] && !vm::range_in_guest(a[2], a[3])) return Sys::fail(d::EFAULT_);
  if (size && !vm::range_in_guest(a[4], size)) return Sys::fail(d::EFAULT_);
  if (a[1] == 9) {  // COPY_INTERFACE
    struct Interface {
      char name[16];
      uint32_t index, generation, type, delegate, flags, mtu;
    };
    if (a[3] != 4 || size < sizeof(Interface)) return Sys::fail(d::EINVAL_);
    Interface iface{"en0", kInterfaceIndex, 1, 3, 0, 0x1400, 1500};
    memset(buf, 0, size);
    memcpy(buf, &iface, sizeof iface);
    return Sys::ok();
  }
  if (a[3] != 16) return Sys::fail(d::EINVAL_);
  switch (a[1]) {
    case 1:  // ADD
      if (getrandom(id, 16, 0) != 16) return Sys::fail(d::EIO_);
      id[9] &= ~1;
      return Sys::ok();
    case 2: case 18: return Sys::ok();
    case 4: case 16: case 26: {
      static constexpr uint8_t empty[16]{};
      if (!memcmp(id, empty, 16)) return Sys::fail(d::ENOENT_);
      // NECP results use packed TLVs with a one-byte type and a native 32-bit length.
      struct __attribute__((packed)) Field { uint8_t type; uint32_t length, value; };
      bool up = ipv4_route();
      Field result[] = {{7, 4, up ? 0x24u : 0u}, {2, 4, 1}, {5, 4, kInterfaceIndex}, {10, 4, 1500}};
      if (size < sizeof result) return Sys::fail(d::ERANGE_);
      memcpy(buf, result, sizeof result);
      return Sys::ok(sizeof result);
    }
    case 17:  // ADD_FLOW
      if (size < 36) return Sys::fail(d::EINVAL_);
      if (getrandom(buf + 16, 16, 0) != 16) return Sys::fail(d::EIO_);
      buf[25] |= 1;
      return Sys::ok();
    default: return Sys::fail(d::ENOTSUP_);
  }
}
}  // namespace

// The static NDK resolver cannot query this phone's DNS. Use Android's resolver
// socket for AF_INET / SOCK_STREAM results, with the app's default network.
Sys resolve4(const uint64_t* a) {
  if (!a[5] || a[5] > 254) return Sys::fail(d::EINVAL_);
  if (!vm::range_in_guest(a[4], a[5]) || !vm::range_in_guest(a[3], sizeof(size_t)))
    return Sys::fail(d::EFAULT_);
  const char* name = gp<char>(a[4]);
  for (size_t i = 0; i < a[5]; ++i)
    if (static_cast<unsigned char>(name[i]) <= ' ') return Sys::fail(d::EINVAL_);
  auto* len = gp<size_t>(a[3]);
  size_t cap = *len;
  if (cap && !vm::range_in_guest(a[2], cap)) return Sys::fail(d::EFAULT_);
  memobj::prepare_write(a[3], sizeof(size_t));
  if (cap) memobj::prepare_write(a[2], cap);
  size_t written = 0;
  *len = 0;
  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0) return Sys::fail(d::err(errno));
  timeval tv{5, 0};
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
  sockaddr_un server{AF_UNIX, "/dev/socket/dnsproxyd"};
  char query[320];
  int n = snprintf(query, sizeof query, "getaddrinfo %.*s ^ 0 2 1 6 0", int(a[5]), name) + 1;
  char status[4];
  if (connect(fd, reinterpret_cast<sockaddr*>(&server), sizeof server) == 0 &&
      send(fd, query, n, MSG_NOSIGNAL) == n && recv(fd, status, 4, MSG_WAITALL) == 4 &&
      !memcmp(status, "222", 4)) {
    // Presence, flags, family, type, protocol and address length are big-endian.
    // The sockaddr itself is native. No canonical name was requested.
    uint32_t present;
    struct Result { uint32_t header[5]; sockaddr_in addr; uint32_t canon_len; } result;
    while (written + 4 <= cap && recv(fd, &present, sizeof present, MSG_WAITALL) == sizeof present && present &&
           recv(fd, &result, sizeof result, MSG_WAITALL) == sizeof result &&
           ntohl(result.header[4]) == sizeof(sockaddr_in) &&
           result.addr.sin_family == AF_INET && !result.canon_len) {
      memcpy(gp<uint8_t>(a[2]) + written, &result.addr.sin_addr, 4);
      written += 4;
    }
  }
  *len = written;
  close(fd);
  return Sys::ok();
}

bool net_call(int n, const uint64_t* a, Sys* out) {
  int fd = a[0];
  switch (n) {
    case B_socket: *out = open_socket(a[0], a[1], a[2]); return true;
    case B_socketpair: {
      if (!vm::range_in_guest(a[3], sizeof(int) * 2)) { *out = Sys::fail(d::EFAULT_); return true; }
      memobj::prepare_write(a[3], sizeof(int) * 2);
      int pair[2];
      int domain = a[0] == 1 ? AF_UNIX : int(a[0]);
      *out = host(socketpair(domain, a[1], a[2], pair));
      if (!out->err) memcpy(gp<void>(a[3]), pair, sizeof pair);
      return true;
    }
    case B_connectx: {
      struct Endpoints {
        uint32_t srcif;
        uint64_t src;
        uint32_t src_len;
        uint64_t dst;
        uint32_t dst_len;
      };
      if (!vm::range_in_guest(a[1], sizeof(Endpoints))) { *out = Sys::fail(d::EFAULT_); return true; }
      if ((a[6] && !vm::range_in_guest(a[6], sizeof(uint64_t))) ||
          (a[7] && !vm::range_in_guest(a[7], sizeof(uint32_t)))) {
        *out = Sys::fail(d::EFAULT_);
        return true;
      }
      Endpoints ep;
      memcpy(&ep, gp<void>(a[1]), sizeof ep);
      if ((ep.srcif && ep.srcif != kInterfaceIndex) || a[5]) { *out = Sys::fail(d::ENOTSUP_); return true; }
      Address dst, src;
      int e = dst.read(ep.dst, ep.dst_len);
      // Network.framework retries QUIC path migration indefinitely without NECP flow
      // registrations. Let TCP win for all apps on UDP/443 until QUIC migration is supported.
      if (!e && ((dst.storage.ss_family == AF_INET &&
                  reinterpret_cast<sockaddr_in*>(dst.ptr())->sin_port == htons(443)) ||
                 (dst.storage.ss_family == AF_INET6 &&
                  reinterpret_cast<sockaddr_in6*>(dst.ptr())->sin6_port == htons(443)))) {
        int type;
        socklen_t length = sizeof type;
        if (!getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &length) && type == SOCK_DGRAM)
          e = d::err(ENETUNREACH);
      }
      if (!e && ep.src) {
        e = src.read(ep.src, ep.src_len);
        if (!e && bind(fd, src.ptr(), src.len) < 0) e = d::err(errno);
      }
      *out = e ? Sys::fail(e) : connect_socket(fd, dst);
      if (!out->err || out->err == d::EINPROGRESS_) {
        if (a[6]) {
          memobj::prepare_write(a[6], sizeof(uint64_t));
          *gp<uint64_t>(a[6]) = 0;
        }
        if (a[7]) {
          memobj::prepare_write(a[7], sizeof(uint32_t));
          *gp<uint32_t>(a[7]) = 1;  // single TCP/UDP connection
        }
      }
      return true;
    }
    case B_bind: case B_connect: case B_connect_nocancel: {
      Address addr;
      int e = addr.read(a[1], a[2]);
      if (e == d::EAFNOSUPPORT_ && n != B_bind && gp<uint8_t>(a[1])[1] == 32)
        *out = Sys::ok();  // PF_SYSTEM control socket
      else if (e) *out = Sys::fail(e);
      else *out = n == B_bind ? host(bind(fd, addr.ptr(), addr.len)) : connect_socket(fd, addr);
      return true;
    }
    case B_getsockname: case B_getpeername: case B_recvfrom: case B_recvfrom_nocancel: {
      bool recv = n == B_recvfrom || n == B_recvfrom_nocancel;
      uint64_t dst = a[recv ? 4 : 1], len = a[recv ? 5 : 2];
      uint32_t cap = 0;
      if (!recv || dst) {
        if (!vm::range_in_guest(len, 4)) { *out = Sys::fail(d::EFAULT_); return true; }
        cap = std::min(*gp<uint32_t>(len), 28u);
        if (cap && !vm::range_in_guest(dst, cap)) { *out = Sys::fail(d::EFAULT_); return true; }
        if (cap) memobj::prepare_write(dst, cap);
        memobj::prepare_write(len, 4);
      }
      Address addr;
      ssize_t r;
      if (recv) {
        if (a[2] && !vm::range_in_guest(a[1], a[2])) { *out = Sys::fail(d::EFAULT_); return true; }
        if (a[2]) memobj::prepare_write(a[1], a[2]);
        r = recvfrom(fd, gp<void>(a[1]), a[2], message_flags(a[3]),
                     dst ? addr.ptr() : nullptr, dst ? &addr.len : nullptr);
      } else {
        r = n == B_getpeername ? getpeername(fd, addr.ptr(), &addr.len)
                              : getsockname(fd, addr.ptr(), &addr.len);
      }
      if (r >= 0 && dst) addr.write(gp<void>(dst), gp<uint32_t>(len), cap);
      *out = host(r);
      return true;
    }
    case B_sendto: case B_sendto_nocancel: {
      if (a[2] && !vm::range_in_guest(a[1], a[2])) { *out = Sys::fail(d::EFAULT_); return true; }
      Address addr;
      int e = a[4] ? addr.read(a[4], a[5]) : 0;
      *out = e ? Sys::fail(e) : host(sendto(fd, gp<void>(a[1]), a[2], MSG_NOSIGNAL | message_flags(a[3]),
                                            a[4] ? addr.ptr() : nullptr, a[4] ? addr.len : 0));
      return true;
    }
    case B_sendmsg: case B_sendmsg_nocancel: case B_recvmsg: case B_recvmsg_nocancel:
      *out = socket_message(fd, a[1], message_flags(a[2]), n == B_recvmsg || n == B_recvmsg_nocancel);
      return true;
    case B_shutdown: *out = host(shutdown(fd, a[1])); return true;
    case B_getsockopt: case B_setsockopt:
      *out = socket_option(fd, a, n == B_getsockopt);
      return true;
    case B_necp_open: *out = host(eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)); return true;
    case B_necp_client_action: *out = necp_action(a); return true;
    default: return false;
  }
}
}  // namespace idroid::trap
