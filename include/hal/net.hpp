#pragma once

#include "util.hpp"

#include <array>
#include <atomic>
#include <functional>
#include <list>
#include <mutex>
#include <netinet/in.h>
#include <string>
#include <thread>

using AddrKey = std::array<uint8_t, 16>;

AddrKey addr_key(const sockaddr_storage &a);
std::optional<AddrKey> addr_key(std::string_view text);
std::string addr_string(const sockaddr_storage &a);
std::vector<std::string> local_addresses();
bool send_all(int fd, ByteView data);
bool recv_exact(int fd, uint8_t *dst, size_t n);

class UdpServer {
public:
  using Handler = std::function<void(ByteView, const sockaddr_storage &)>;
  UdpServer(Handler handler, uint16_t port = 0);
  ~UdpServer();

  bool ok() const { return fd_ >= 0; }
  uint16_t port() const { return port_; }
  bool send_to(ByteView data, const sockaddr_storage &to) const;

private:
  uint16_t port_ = 0;
  int fd_;
  std::atomic<bool> stopping_{false};
  Handler handler_;
  std::thread thread_;
};

class TcpServer {
public:
  using Handler = std::function<void(int fd)>;
  TcpServer(Handler handler, uint16_t port = 0);
  ~TcpServer();

  bool ok() const { return fd_ >= 0; }
  uint16_t port() const { return port_; }

private:
  struct Client {
    int fd;
    std::atomic<bool> done{false};
    std::thread thread;
  };

  uint16_t port_ = 0;
  int fd_;
  std::atomic<bool> stopping_{false};
  Handler handler_;
  std::mutex mutex_;
  std::list<Client> clients_;
  std::thread thread_;

  void accept_loop();
  void reap(bool all);
};
