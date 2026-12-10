#include "hal/net.hpp"

#include <arpa/inet.h>
#include <cerrno>
#include <cstring>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

namespace {

int bind_socket(int type, uint16_t port, uint16_t &bound) {
  int one = 1, zero = 0;
  int fd = socket(AF_INET6, type | SOCK_CLOEXEC, 0);
  if (fd >= 0) {
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &zero, sizeof zero);
    sockaddr_in6 a{};
    a.sin6_family = AF_INET6;
    a.sin6_port = htons(port);
    if (bind(fd, reinterpret_cast<sockaddr *>(&a), sizeof a) < 0) {
      close(fd);
      return -1;
    }
  } else {
    fd = socket(AF_INET, type | SOCK_CLOEXEC, 0);
    if (fd < 0)
      return -1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    if (bind(fd, reinterpret_cast<sockaddr *>(&a), sizeof a) < 0) {
      close(fd);
      return -1;
    }
  }
  sockaddr_storage a{};
  socklen_t len = sizeof a;
  getsockname(fd, reinterpret_cast<sockaddr *>(&a), &len);
  bound = ntohs(a.ss_family == AF_INET6 ? reinterpret_cast<sockaddr_in6 *>(&a)->sin6_port
                                        : reinterpret_cast<sockaddr_in *>(&a)->sin_port);
  return fd;
}

}

AddrKey addr_key(const sockaddr_storage &a) {
  AddrKey k{};
  if (a.ss_family == AF_INET6) {
    std::memcpy(k.data(), &reinterpret_cast<const sockaddr_in6 *>(&a)->sin6_addr, 16);
  } else if (a.ss_family == AF_INET) {
    k[10] = k[11] = 0xff;
    std::memcpy(&k[12], &reinterpret_cast<const sockaddr_in *>(&a)->sin_addr, 4);
  }
  return k;
}

std::optional<AddrKey> addr_key(std::string_view text) {
  std::string s(text.substr(0, text.find('%')));
  AddrKey k{};
  if (inet_pton(AF_INET6, s.c_str(), k.data()) == 1)
    return k;
  k[10] = k[11] = 0xff;
  if (inet_pton(AF_INET, s.c_str(), &k[12]) == 1)
    return k;
  return std::nullopt;
}

std::string addr_string(const sockaddr_storage &a) {
  AddrKey k = addr_key(a);
  char buf[INET6_ADDRSTRLEN] = "?";
  static constexpr uint8_t mapped[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};
  if (std::memcmp(k.data(), mapped, 12) == 0)
    inet_ntop(AF_INET, &k[12], buf, sizeof buf);
  else
    inet_ntop(AF_INET6, k.data(), buf, sizeof buf);
  return buf;
}

std::vector<std::string> local_addresses() {
  std::vector<std::string> out;
  ifaddrs *list = nullptr;
  if (getifaddrs(&list) < 0)
    return out;
  for (auto *i = list; i; i = i->ifa_next) {
    if (!i->ifa_addr || !(i->ifa_flags & IFF_UP) || (i->ifa_flags & IFF_LOOPBACK))
      continue;
    int family = i->ifa_addr->sa_family;
    if (family != AF_INET && family != AF_INET6)
      continue;
    sockaddr_storage a{};
    std::memcpy(&a, i->ifa_addr, family == AF_INET ? sizeof(sockaddr_in) : sizeof(sockaddr_in6));
    out.push_back(addr_string(a));
  }
  freeifaddrs(list);
  return out;
}

bool send_all(int fd, ByteView data) {
  while (!data.empty()) {
    ssize_t n = send(fd, data.data(), data.size(), MSG_NOSIGNAL);
    if (n < 0 && errno == EINTR)
      continue;
    if (n <= 0)
      return false;
    data = data.subspan(size_t(n));
  }
  return true;
}

bool recv_exact(int fd, uint8_t *dst, size_t n) {
  while (n) {
    ssize_t r = recv(fd, dst, n, 0);
    if (r < 0 && errno == EINTR)
      continue;
    if (r <= 0)
      return false;
    dst += r;
    n -= size_t(r);
  }
  return true;
}

UdpServer::UdpServer(Handler handler, uint16_t port)
    : fd_(bind_socket(SOCK_DGRAM, port, port_)), handler_(std::move(handler)) {
  if (fd_ < 0)
    return;
  thread_ = std::thread([this] {
    uint8_t buf[2048];
    while (!stopping_) {
      sockaddr_storage from{};
      socklen_t len = sizeof from;
      ssize_t n = recvfrom(fd_, buf, sizeof buf, 0, reinterpret_cast<sockaddr *>(&from), &len);
      if (n > 0 && !stopping_)
        handler_(ByteView(buf, size_t(n)), from);
    }
  });
}

UdpServer::~UdpServer() {
  if (fd_ < 0)
    return;
  stopping_ = true;
  shutdown(fd_, SHUT_RDWR);
  thread_.join();
  close(fd_);
}

bool UdpServer::send_to(ByteView data, const sockaddr_storage &to) const {
  socklen_t len = to.ss_family == AF_INET6 ? sizeof(sockaddr_in6) : sizeof(sockaddr_in);
  return fd_ >= 0 &&
         sendto(fd_, data.data(), data.size(), 0, reinterpret_cast<const sockaddr *>(&to), len) == ssize_t(data.size());
}

TcpServer::TcpServer(Handler handler, uint16_t port)
    : fd_(bind_socket(SOCK_STREAM, port, port_)), handler_(std::move(handler)) {
  if (fd_ >= 0 && listen(fd_, 8) < 0) {
    close(fd_);
    fd_ = -1;
  }
  if (fd_ >= 0)
    thread_ = std::thread(&TcpServer::accept_loop, this);
}

TcpServer::~TcpServer() {
  if (fd_ < 0)
    return;
  stopping_ = true;
  shutdown(fd_, SHUT_RDWR);
  thread_.join();
  close(fd_);
  {
    std::lock_guard lock(mutex_);
    for (auto &c : clients_)
      if (c.fd >= 0)
        shutdown(c.fd, SHUT_RDWR);
  }
  reap(true);
}

void TcpServer::accept_loop() {
  while (!stopping_) {
    int fd = accept4(fd_, nullptr, nullptr, SOCK_CLOEXEC);
    if (fd < 0) {
      if (!stopping_ && errno != EINTR && errno != ECONNABORTED)
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
      continue;
    }
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    reap(false);
    std::lock_guard lock(mutex_);
    auto &c = clients_.emplace_back();
    c.fd = fd;
    c.thread = std::thread([this, &c] {
      handler_(c.fd);
      std::lock_guard l(mutex_);
      close(c.fd);
      c.fd = -1;
      c.done = true;
    });
  }
}

void TcpServer::reap(bool all) {
  std::list<Client> finished;
  {
    std::lock_guard lock(mutex_);
    for (auto it = clients_.begin(); it != clients_.end();) {
      auto next = std::next(it);
      if (all || it->done)
        finished.splice(finished.end(), clients_, it);
      it = next;
    }
  }
  for (auto &c : finished)
    c.thread.join();
}
