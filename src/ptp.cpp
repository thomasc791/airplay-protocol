#include "ptp.hpp"

#include <arpa/inet.h>
#include <ctime>

namespace {

enum : uint8_t { Sync = 0x0, DelayReq = 0x1, FollowUp = 0x8, DelayResp = 0x9, Announce = 0xb };

constexpr int64_t kSecond = 1'000'000'000;
constexpr int64_t kMaxPathDelay = 100'000'000;
constexpr int64_t kStale = 10 * kSecond;

struct Header {
  uint8_t transport, type, domain;
  uint16_t length, flags, seq;
  int64_t correction;
  uint64_t clock;
};

std::optional<Header> parse(ByteView p) {
  if (p.size() < 34 || (p[1] & 0x0f) != 2)
    return std::nullopt;
  Header h{uint8_t(p[0] >> 4), uint8_t(p[0] & 0x0f),       p[4],        be16(&p[2]), be16(&p[6]),
           be16(&p[30]),       int64_t(be64(&p[8])) >> 16, be64(&p[20])};
  if (h.length < 34 || h.length > p.size())
    return std::nullopt;
  return h;
}

std::optional<int64_t> timestamp(ByteView b) {
  if (b.size() < 10)
    return std::nullopt;
  uint64_t secs = uint64_t(be16(&b[0])) << 32 | be32(&b[2]);
  return int64_t(secs) * kSecond + be32(&b[6]);
}

}

int64_t now_ns() {
  timespec ts;
  clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
  return int64_t(ts.tv_sec) * kSecond + ts.tv_nsec;
}

int64_t network_time_ns(uint64_t secs, uint64_t frac) {
  return int64_t(secs) * kSecond + int64_t(((frac >> 32) * uint64_t(kSecond)) >> 32);
}

void PtpClock::Window::add(int64_t now, int64_t v) {
  samples.emplace_back(now, v);
  while (now - samples.front().first > span)
    samples.pop_front();
}

std::optional<int64_t> PtpClock::Window::min(int64_t now) const {
  std::optional<int64_t> best;
  for (auto [t, v] : samples)
    if (now - t <= span && (!best || v < *best))
      best = v;
  return best;
}

PtpClock::PtpClock(uint64_t clockId)
    : clockId_(clockId), event_([this](ByteView p, auto &from) { on_event(p, from); }, 319),
      general_([this](ByteView p, auto &from) { on_general(p, from); }, 320) {
  if (!event_.ok() || !general_.ok())
    LOG("PTP", "Cannot bind UDP 319/320: run as root, grant cap_net_bind_service, or stop nqptp");
}

void PtpClock::trust(const std::vector<std::string> &addresses) {
  std::lock_guard lock(mutex_);
  for (auto &a : addresses)
    if (auto k = addr_key(a))
      trusted_.insert(*k);
}

std::optional<int64_t> PtpClock::to_local(int64_t masterNs) const {
  std::lock_guard lock(mutex_);
  if (!locked_ || now_ns() - lastSample_ > kStale)
    return std::nullopt;
  return masterNs + offset_;
}

uint64_t PtpClock::timeline() const {
  std::lock_guard lock(mutex_);
  return grandmaster_ ? grandmaster_ : master_;
}

bool PtpClock::trusted(const sockaddr_storage &from) {
  std::lock_guard lock(mutex_);
  return trusted_.contains(addr_key(from));
}

bool PtpClock::accept_master(uint64_t clock, bool sync, const sockaddr_storage &from) {
  if (clock == master_)
    return true;
  if (!sync)
    return false;
  if (master_)
    LOG("PTP", "Master changed %016llx -> %016llx", (unsigned long long)master_, (unsigned long long)clock);
  else
    LOG("PTP", "Locking to master %016llx at %s", (unsigned long long)clock, addr_string(from).c_str());
  t1_ = t2_ = t3_ = Ring{};
  m2s_.samples.clear();
  s2m_.samples.clear();
  locked_ = twoWay_ = false;
  master_ = clock;
  return true;
}

void PtpClock::complete(uint16_t seq) {
  auto &a = t1_[seq & 63], &b = t2_[seq & 63];
  if (!a.set || !b.set || a.seq != seq || b.seq != seq)
    return;
  a.set = b.set = false;
  m2s_.add(b.t, b.t - a.t);
  lastSample_ = b.t;
  recompute(b.t);
}

void PtpClock::recompute(int64_t now) {
  auto m = m2s_.min(now);
  if (!m)
    return;
  auto d = s2m_.min(now);
  int64_t delay = d ? (*m + *d) / 2 : -1;
  twoWay_ = delay >= 0 && delay <= kMaxPathDelay;
  offset_ = twoWay_ ? (*m - *d) / 2 : *m;
  locked_ = true;
}

void PtpClock::on_event(ByteView pkt, const sockaddr_storage &from) {
  const int64_t rx = now_ns();
  auto h = parse(pkt);
  if (!h || h->type != Sync || !trusted(from))
    return;
  {
    std::lock_guard lock(mutex_);
    if (!accept_master(h->clock, true, from))
      return;
    masterAddr_ = from;
    if (h->flags & 0x0200) {
      t2_[h->seq & 63] = {h->seq, rx - h->correction, true};
    } else if (auto t1 = timestamp(pkt.subspan(34))) {
      t1_[h->seq & 63] = {h->seq, *t1 + h->correction, true};
      t2_[h->seq & 63] = {h->seq, rx, true};
    }
    complete(h->seq);
  }
  send_delay_req(h->transport, h->domain);
}

void PtpClock::on_general(ByteView pkt, const sockaddr_storage &from) {
  auto h = parse(pkt);
  if (!h || !trusted(from))
    return;
  auto body = pkt.subspan(34, h->length - 34);
  std::lock_guard lock(mutex_);
  if (h->type == FollowUp) {
    auto t1 = timestamp(body);
    if (t1 && accept_master(h->clock, false, from)) {
      t1_[h->seq & 63] = {h->seq, *t1 + h->correction, true};
      complete(h->seq);
    }
  } else if (h->type == DelayResp && body.size() >= 20 && h->clock == master_ && be64(&body[10]) == clockId_ &&
             be16(&body[18]) == 1) {
    auto &t3 = t3_[h->seq & 63];
    if (!t3.set || t3.seq != h->seq)
      return;
    t3.set = false;
    if (!twoWay_)
      LOG("PTP", "Master answers Delay_Req, using two-way delay");
    s2m_.add(t3.t, *timestamp(body) - h->correction - t3.t);
    recompute(now_ns());
  } else if (h->type == Announce && body.size() >= 27 && (h->clock == master_ || !master_)) {
    uint64_t gm = be64(&body[19]);
    if (gm != grandmaster_)
      LOG("PTP", "Grandmaster is %016llx", (unsigned long long)gm);
    grandmaster_ = gm;
  }
}

void PtpClock::send_delay_req(uint8_t transport, uint8_t domain) {
  sockaddr_storage to;
  uint16_t seq;
  {
    std::lock_guard lock(mutex_);
    int64_t now = now_ns();
    if (!masterAddr_ || now - lastDelayReq_ < kSecond)
      return;
    lastDelayReq_ = now;
    to = *masterAddr_;
    seq = delayReqSeq_++;
  }
  if (to.ss_family == AF_INET6)
    reinterpret_cast<sockaddr_in6 *>(&to)->sin6_port = htons(319);
  else
    reinterpret_cast<sockaddr_in *>(&to)->sin_port = htons(319);

  std::array<uint8_t, 44> p{};
  p[0] = uint8_t(transport << 4 | DelayReq);
  p[1] = 2;
  put_be(&p[2], p.size(), 2);
  p[4] = domain;
  put_be(&p[20], clockId_, 8);
  put_be(&p[28], 1, 2);
  put_be(&p[30], seq, 2);
  p[32] = 1;
  p[33] = 0x7f;
  bool sent = event_.send_to(p, to);
  int64_t t3 = now_ns();
  if (sent) {
    std::lock_guard lock(mutex_);
    t3_[seq & 63] = {seq, t3, true};
  }
}
