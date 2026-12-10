#pragma once

#include "hal/net.hpp"

#include <deque>
#include <set>

int64_t now_ns();
int64_t network_time_ns(uint64_t secs, uint64_t frac);

class PtpClock {
public:
  explicit PtpClock(uint64_t clockId);

  void trust(const std::vector<std::string> &addresses);
  std::optional<int64_t> to_local(int64_t masterNs) const;
  uint64_t timeline() const;

private:
  struct Window {
    int64_t span;
    std::deque<std::pair<int64_t, int64_t>> samples;
    void add(int64_t now, int64_t v);
    std::optional<int64_t> min(int64_t now) const;
  };
  struct Pending {
    uint16_t seq;
    int64_t t = 0;
    bool set = false;
  };
  using Ring = std::array<Pending, 64>;

  const uint64_t clockId_;
  mutable std::mutex mutex_;
  std::set<AddrKey> trusted_;
  uint64_t master_ = 0, grandmaster_ = 0;
  std::optional<sockaddr_storage> masterAddr_;
  Ring t1_{}, t2_{}, t3_{};
  Window m2s_{3'000'000'000, {}}, s2m_{8'000'000'000, {}};
  int64_t offset_ = 0, lastSample_ = 0, lastDelayReq_ = 0;
  bool locked_ = false, twoWay_ = false;
  uint16_t delayReqSeq_ = 0;
  UdpServer event_, general_;

  bool trusted(const sockaddr_storage &from);
  bool accept_master(uint64_t clock, bool sync, const sockaddr_storage &from);
  void complete(uint16_t seq);
  void recompute(int64_t now);
  void on_event(ByteView pkt, const sockaddr_storage &from);
  void on_general(ByteView pkt, const sockaddr_storage &from);
  void send_delay_req(uint8_t transport, uint8_t domain);
};
