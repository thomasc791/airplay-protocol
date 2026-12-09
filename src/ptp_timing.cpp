#include "ptp_timing.hpp"
#include "utils.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <ifaddrs.h>
#include <iostream>
#include <net/if.h>
#include <netinet/in.h>
#include <sstream>
#include <sys/socket.h>

namespace {

constexpr const char *tagEvent = "PTPEventHandler";
constexpr const char *tagGeneral = "PTPGeneralHandler";

constexpr uint16_t kEventPort = 319;
constexpr uint16_t kGeneralPort = 320;
constexpr uint16_t kOurPortNumber = 1; // sourcePortIdentity.portNumber

// Delay_Req is optional: Apple masters may never answer. We send at most one
// per second and fall back to the one-way estimate if nothing comes back.
constexpr bool kSendDelayReq = true;
constexpr int64_t kDelayReqIntervalNs = 1'000'000'000LL;

// Pending half-measurements older than this many sequence numbers are dropped
// (lost packets). Wrap-safe because the subtraction is done in uint16_t.
constexpr uint16_t kMaxSeqAge = 64;

// Sanity limits for a two-way measurement.
constexpr int64_t kMaxPathDelayNs = 100'000'000LL; // 100 ms
constexpr int64_t kStaleAfterNs = 10'000'000'000LL; // no samples for 10 s

constexpr int64_t kNsPerSec = 1'000'000'000LL;

inline uint16_t rd16(const uint8_t *p) { return uint16_t(p[0] << 8 | p[1]); }

inline uint64_t rd64(const uint8_t *p) {
  uint64_t v = 0;
  for (int i = 0; i < 8; ++i)
    v = (v << 8) | p[i];
  return v;
}

inline void wr16(uint8_t *p, uint16_t v) {
  p[0] = uint8_t(v >> 8);
  p[1] = uint8_t(v);
}

inline void wr64(uint8_t *p, uint64_t v) {
  for (int i = 0; i < 8; ++i)
    p[i] = uint8_t(v >> (56 - 8 * i));
}

inline int64_t ts_to_ns(const PTPTimestamp &ts) {
  return int64_t(ts.seconds) * kNsPerSec + int64_t(ts.nanos);
}

// correctionField is signed nanoseconds scaled by 2^16.
inline int64_t correction_ns(const PTPHeader &h) { return h.correction >> 16; }

void prune(std::map<uint16_t, int64_t> &m, uint16_t newest) {
  std::erase_if(m, [newest](const auto &e) {
    return uint16_t(newest - e.first) > kMaxSeqAge;
  });
}

std::string hex64(uint64_t v) {
  char buf[19];
  std::snprintf(buf, sizeof(buf), "0x%016llx", (unsigned long long)v);
  return buf;
}

// Recompute the published offset from the filter windows. Caller holds the
// state mutex.
void recompute(PTPContext &c, int64_t now) {
  auto m = c.m2s.min(now);
  if (!m)
    return;

  auto d = c.s2m.min(now);
  if (d) {
    int64_t delay = (*m + *d) / 2;
    if (delay >= 0 && delay <= kMaxPathDelayNs) {
      c.current_clock_offset = (*m - *d) / 2;
      c.meanPathDelay = delay;
      c.twoWay = true;
      c.locked = true;
      return;
    }
  }

  // One-way: assume zero path delay. Error = real one-way delay.
  c.current_clock_offset = *m;
  c.meanPathDelay = 0;
  c.twoWay = false;
  c.locked = true;
}

// Called (under the mutex) whenever a Sync or Follow_Up half is stored.
void try_complete_sync(PTPContext &c, uint16_t seq) {
  auto a = c.t2TS.find(seq);
  auto b = c.t1TS.find(seq);
  if (a == c.t2TS.end() || b == c.t1TS.end())
    return;

  int64_t t2 = a->second;
  int64_t sample = t2 - b->second; // offset + pathDelay
  c.t2TS.erase(a);
  c.t1TS.erase(b);
  prune(c.t2TS, seq);
  prune(c.t1TS, seq);

  c.m2sDelay = sample;
  c.m2s.add(t2, sample);
  c.lastSampleLocal = t2;
  recompute(c, t2);
}

// Track which clock we're locked to. A different master invalidates every
// stored sample, because they refer to a different timeline.
// Returns false if the packet should be ignored.
bool accept_master(PTPContext &c, uint64_t clockId, bool isSync,
                   const sockaddr_storage &sender, const char *tag) {
  if (c.masterClockId == clockId)
    return true;
  if (!isSync)
    return false; // only a Sync may switch masters

  if (c.masterClockId != 0) {
    log_event(tag, "Master changed " + hex64(c.masterClockId) + " -> " +
                       hex64(clockId) + ", resetting filter.");
  } else {
    log_event(tag, "Locking to master " + hex64(clockId) + " at " +
                       addr_to_string(sender));
  }
  uint64_t gm = c.grandmasterId;
  auto peers = c.peers;
  c.reset();
  c.peers = std::move(peers);
  c.grandmasterId = gm;
  c.masterClockId = clockId;
  return true;
}

void register_peer(PTPContext &c, const PeerInfo &peer, const char *tag) {
  std::lock_guard<std::mutex> lock(c.stateMutex);
  bool isNew = !c.peers.contains(peer.clockId.value());
  c.peers.insert_or_assign(peer.clockId.value(), peer);
  if (isNew)
    log_event(tag, "Timing peer " + peer.id + " clock " +
                       hex64(peer.clockId.value()) + " (" +
                       std::to_string(peer.addrs.size()) + " addresses)");
}

} // namespace

// ---------------------------------------------------------------- MinWindow

void MinWindow::add(int64_t now, int64_t value) {
  samples_.emplace_back(now, value);
  while (!samples_.empty() && now - samples_.front().first > spanNs_)
    samples_.pop_front();
}

std::optional<int64_t> MinWindow::min(int64_t now) const {
  std::optional<int64_t> best;
  for (const auto &[t, v] : samples_) {
    if (now - t > spanNs_)
      continue;
    if (!best || v < *best)
      best = v;
  }
  return best;
}

// --------------------------------------------------------------- PTPContext

std::optional<int64_t> PTPContext::offset_ns() {
  std::lock_guard<std::mutex> lock(stateMutex);
  if (!locked || ptp_local_now_ns() - lastSampleLocal > kStaleAfterNs)
    return std::nullopt;
  return current_clock_offset;
}

std::optional<int64_t> PTPContext::master_to_local_ns(int64_t masterNs) {
  auto off = offset_ns();
  if (!off)
    return std::nullopt;
  return masterNs + *off;
}

uint64_t PTPContext::timeline_id() {
  std::lock_guard<std::mutex> lock(stateMutex);
  return grandmasterId ? grandmasterId : masterClockId;
}

void PTPContext::reset() {
  // Caller holds stateMutex (or is the only user).
  t1TS.clear();
  t2TS.clear();
  t3TS.clear();
  m2s.clear();
  s2m.clear();
  masterClockId = 0;
  grandmasterId = 0;
  masterAddr.reset();
  m2sDelay = s2mDelay = current_clock_offset = meanPathDelay = 0;
  twoWay = locked = false;
  lastSampleLocal = 0;
}

// ---------------------------------------------------------- PTPEventHandler

PTPEventHandler::PTPEventHandler(std::shared_ptr<PTPContext> context)
    : context_(context) {
  auto callback = [this](const char *data, size_t length,
                         sockaddr_storage sender) {
    this->handle_ptp_event(data, length, sender);
  };
  clockID_ = mac_to_clock_id(get_system_mac_address());

  listener_ = std::make_unique<UDPServer>(callback, tagEvent, kEventPort);
}

PTPEventHandler::~PTPEventHandler() {
  listener_.reset();
  log_event(tagEvent, "Deleting handler.");
}

void PTPEventHandler::start() {
  if (!listener_->start())
    log_event(tagEvent, "Could not bind UDP 319. Run as root, grant "
                        "cap_net_bind_service, or stop nqptp.");
}

void PTPEventHandler::set_peers(PeerInfo peer) {
  if (!peer.clockId.has_value())
    return;
  {
    std::lock_guard<std::mutex> lock(peersMutex_);
    trustedAddrs_.insert(peer.addrs.begin(), peer.addrs.end());
  }
  register_peer(*context_, peer, tagEvent);
}

void PTPEventHandler::handle_ptp_event(const char *data, size_t length,
                                       const sockaddr_storage &sender) {
  // Timestamp first: everything after this adds error to t2.
  const int64_t rx = ptp_local_now_ns();

  {
    std::lock_guard<std::mutex> lock(peersMutex_);
    if (!trustedAddrs_.contains(key_from_sockaddr(sender)))
      return;
  }

  PTPHeader header;
  std::span<const uint8_t> pkt(reinterpret_cast<const uint8_t *>(data), length);
  if (parse_ptp_header(pkt, header) < 0)
    return;

  if (header.messageType != Sync)
    return; // a slave only ever receives Sync on the event port

  {
    std::lock_guard<std::mutex> lock(context_->stateMutex);
    if (!accept_master(*context_, header.clockId, true, sender, tagEvent))
      return;
    context_->masterAddr = sender;

    const bool twoStep = header.flags & 0x0200;
    if (twoStep) {
      // t1 arrives in the Follow_Up. This Sync's correction belongs to t1
      // too; fold it into t2 instead (t2 - (t1 + c) == (t2 - c) - t1).
      context_->t2TS[header.sequenceId] = rx - correction_ns(header);
    } else {
      // One-step clock: originTimestamp in the Sync itself is t1.
      PTPTimestamp ts;
      if (parse_timestamp(pkt.subspan(34), ts) < 0)
        return;
      context_->t1TS[header.sequenceId] = ts_to_ns(ts) + correction_ns(header);
      context_->t2TS[header.sequenceId] = rx;
    }
    try_complete_sync(*context_, header.sequenceId);
  }

  maybe_send_delay_req(header);
}

void PTPEventHandler::maybe_send_delay_req(const PTPHeader &sync) {
  if (!kSendDelayReq)
    return;

  sockaddr_storage dest;
  uint16_t seq;
  {
    std::lock_guard<std::mutex> lock(context_->stateMutex);
    int64_t now = ptp_local_now_ns();
    if (!context_->masterAddr || now - lastDelayReq_ < kDelayReqIntervalNs)
      return;
    lastDelayReq_ = now;
    dest = *context_->masterAddr;
    seq = delayReqSeq_++;
  }

  if (dest.ss_family == AF_INET6)
    reinterpret_cast<sockaddr_in6 *>(&dest)->sin6_port = htons(kEventPort);
  else if (dest.ss_family == AF_INET)
    reinterpret_cast<sockaddr_in *>(&dest)->sin_port = htons(kEventPort);
  else
    return;

  // Delay_Req: 34-byte header + 10-byte (zero) originTimestamp.
  std::array<uint8_t, 44> pkt{};
  pkt[0] = uint8_t((sync.transportSpecific << 4) | DelayReq);
  pkt[1] = 0x02; // PTPv2
  wr16(&pkt[2], pkt.size());
  pkt[4] = sync.domain;
  wr64(&pkt[20], clockID_);
  wr16(&pkt[28], kOurPortNumber);
  wr16(&pkt[30], seq);
  pkt[32] = 0x01; // controlField: Delay_Req
  pkt[33] = 0x7F;

  ssize_t sent = listener_->send_to(pkt.data(), pkt.size(), dest);
  const int64_t t3 = ptp_local_now_ns(); // as close to egress as we can get
  if (sent != ssize_t(pkt.size()))
    return;

  std::lock_guard<std::mutex> lock(context_->stateMutex);
  context_->t3TS[seq] = t3;
  prune(context_->t3TS, seq);
}

std::shared_ptr<PTPEventHandler>
create_ptp_event_handler(std::shared_ptr<PTPContext> context) {
  return std::make_shared<PTPEventHandler>(context);
}

// -------------------------------------------------------- PTPGeneralHandler

PTPGeneralHandler::PTPGeneralHandler(std::shared_ptr<PTPContext> context)
    : context_(context) {
  auto callback = [this](const char *data, size_t length,
                         sockaddr_storage sender) {
    this->handle_ptp_general(data, length, sender);
  };
  clockID_ = mac_to_clock_id(get_system_mac_address());

  listener_ = std::make_unique<UDPServer>(callback, tagGeneral, kGeneralPort);
}

PTPGeneralHandler::~PTPGeneralHandler() {
  listener_.reset();
  log_event(tagGeneral, "Deleting handler.");
}

void PTPGeneralHandler::start() {
  if (!listener_->start())
    log_event(tagGeneral, "Could not bind UDP 320. Run as root, grant "
                          "cap_net_bind_service, or stop nqptp.");
}

void PTPGeneralHandler::set_peers(PeerInfo peer) {
  if (!peer.clockId.has_value())
    return;
  {
    std::lock_guard<std::mutex> lock(peersMutex_);
    trustedAddrs_.insert(peer.addrs.begin(), peer.addrs.end());
  }
  register_peer(*context_, peer, tagGeneral);
}

void PTPGeneralHandler::handle_ptp_general(const char *data, size_t length,
                                           const sockaddr_storage &sender) {
  {
    std::lock_guard<std::mutex> lock(peersMutex_);
    if (!trustedAddrs_.contains(key_from_sockaddr(sender)))
      return;
  }

  PTPHeader header;
  std::span<const uint8_t> pkt(reinterpret_cast<const uint8_t *>(data), length);
  if (parse_ptp_header(pkt, header) < 0)
    return;
  auto body = pkt.subspan(34, header.length - 34);

  switch (header.messageType) {
  case FollowUp: {
    PTPTimestamp ts;
    if (parse_timestamp(body, ts) < 0)
      return;
    // t1 = preciseOriginTimestamp + correctionField (802.1AS 11.4.4.2.1)
    int64_t t1 = ts_to_ns(ts) + correction_ns(header);

    std::lock_guard<std::mutex> lock(context_->stateMutex);
    if (!accept_master(*context_, header.clockId, false, sender, tagGeneral))
      return;
    context_->t1TS[header.sequenceId] = t1;
    try_complete_sync(*context_, header.sequenceId);
    break;
  }

  case DelayResp: {
    // receiveTimestamp (10) + requestingPortIdentity (8 + 2)
    if (body.size() < 20)
      return;
    if (rd64(body.data() + 10) != clockID_ ||
        rd16(body.data() + 18) != kOurPortNumber)
      return; // answer to somebody else's Delay_Req
    PTPTimestamp ts;
    parse_timestamp(body, ts);
    // t4 = receiveTimestamp - correctionField (IEEE 1588 11.3)
    int64_t t4 = ts_to_ns(ts) - correction_ns(header);

    std::lock_guard<std::mutex> lock(context_->stateMutex);
    if (header.clockId != context_->masterClockId)
      return;
    auto it = context_->t3TS.find(header.sequenceId);
    if (it == context_->t3TS.end())
      return;
    int64_t t3 = it->second;
    context_->t3TS.erase(it);

    int64_t sample = t4 - t3; // pathDelay - offset
    context_->s2mDelay = sample;
    if (!context_->twoWay)
      log_event(tagGeneral, "Master answers Delay_Req, using two-way delay.");
    context_->s2m.add(t3, sample);
    recompute(*context_, ptp_local_now_ns());
    break;
  }

  case Announce: {
    // grandmasterIdentity lives at absolute offset 53 (body offset 19).
    if (body.size() < 27)
      return;
    uint64_t gm = rd64(body.data() + 19);
    std::lock_guard<std::mutex> lock(context_->stateMutex);
    if (header.clockId == context_->masterClockId ||
        context_->masterClockId == 0) {
      if (gm != context_->grandmasterId)
        log_event(tagGeneral, "Grandmaster is " + hex64(gm));
      context_->grandmasterId = gm;
    }
    break;
  }

  default:
    break; // Signaling, Management: not needed for a slave
  }
}

std::shared_ptr<PTPGeneralHandler>
create_ptp_general_handler(std::shared_ptr<PTPContext> context) {
  return std::make_shared<PTPGeneralHandler>(context);
}

// ------------------------------------------------------------------ helpers

int64_t ptp_local_now_ns() {
  timespec ts;
  clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
  return int64_t(ts.tv_sec) * kNsPerSec + ts.tv_nsec;
}

int64_t ptp_network_time_to_ns(uint64_t secs, uint64_t frac) {
  // frac / 2^64 seconds. Use the top 32 bits so the multiply can't overflow.
  return int64_t(secs) * kNsPerSec + int64_t(((frac >> 32) * kNsPerSec) >> 32);
}

std::vector<std::string> ptp_local_addresses() {
  std::vector<std::string> out;
  ifaddrs *ifaddr = nullptr;
  if (getifaddrs(&ifaddr) == -1)
    return out;

  for (ifaddrs *ifa = ifaddr; ifa; ifa = ifa->ifa_next) {
    if (!ifa->ifa_addr || !(ifa->ifa_flags & IFF_UP) ||
        (ifa->ifa_flags & IFF_LOOPBACK))
      continue;
    char buf[INET6_ADDRSTRLEN] = {};
    if (ifa->ifa_addr->sa_family == AF_INET) {
      inet_ntop(AF_INET, &reinterpret_cast<sockaddr_in *>(ifa->ifa_addr)->sin_addr,
                buf, sizeof(buf));
    } else if (ifa->ifa_addr->sa_family == AF_INET6) {
      inet_ntop(AF_INET6,
                &reinterpret_cast<sockaddr_in6 *>(ifa->ifa_addr)->sin6_addr, buf,
                sizeof(buf));
    } else {
      continue;
    }
    out.emplace_back(buf);
  }
  freeifaddrs(ifaddr);
  return out;
}

std::string addr_to_string(const sockaddr_storage &sender, uint16_t *port) {
  char buf[INET6_ADDRSTRLEN] = "?";

  if (sender.ss_family == AF_INET6) {
    auto *a6 = reinterpret_cast<const sockaddr_in6 *>(&sender);
    if (port)
      *port = ntohs(a6->sin6_port);
    if (IN6_IS_ADDR_V4MAPPED(&a6->sin6_addr)) {
      in_addr v4;
      memcpy(&v4, &a6->sin6_addr.s6_addr[12], 4);
      inet_ntop(AF_INET, &v4, buf, sizeof(buf));
    } else {
      inet_ntop(AF_INET6, &a6->sin6_addr, buf, sizeof(buf));
    }
  } else if (sender.ss_family == AF_INET) {
    auto *a4 = reinterpret_cast<const sockaddr_in *>(&sender);
    if (port)
      *port = ntohs(a4->sin_port);
    inet_ntop(AF_INET, &a4->sin_addr, buf, sizeof(buf));
  }
  return buf;
}

int parse_ptp_header(std::span<const uint8_t> pkt, PTPHeader &out) {
  if (pkt.size() < 34)
    return -1;
  const uint8_t *d = pkt.data();

  out.transportSpecific = d[0] >> 4;
  out.messageType = d[0] & 0x0F;
  out.version = d[1] & 0x0F;
  if (out.version != 2)
    return -1; // PTPv2 only

  out.length = rd16(d + 2);
  if (out.length < 34 || out.length > pkt.size())
    return -1;

  out.domain = d[4];
  out.flags = rd16(d + 6);
  out.correction = int64_t(rd64(d + 8));
  out.clockId = rd64(d + 20);
  out.portNumber = rd16(d + 28);
  out.sequenceId = rd16(d + 30);
  out.logInterval = int8_t(d[33]);
  return 1;
}

int parse_timestamp(std::span<const uint8_t> body, PTPTimestamp &out) {
  if (body.size() < 10)
    return -1;

  const uint8_t *p = body.data();
  uint64_t s = 0;
  for (int i = 0; i < 6; ++i) // 48-bit seconds
    s = (s << 8) | p[i];
  out.seconds = s;
  out.nanos = uint32_t(p[6]) << 24 | uint32_t(p[7]) << 16 |
              uint32_t(p[8]) << 8 | uint32_t(p[9]);
  return 1;
}

std::optional<AddrKey> key_from_string(const char *text) {
  // Strip an IPv6 zone ("fe80::1%en0"): inet_pton rejects it.
  std::string s(text);
  if (auto pct = s.find('%'); pct != std::string::npos)
    s.resize(pct);

  AddrKey k{};
  in6_addr a6;
  if (inet_pton(AF_INET6, s.c_str(), &a6) == 1) {
    std::memcpy(k.data(), &a6, 16);
    return k;
  }
  in_addr a4;
  if (inet_pton(AF_INET, s.c_str(), &a4) == 1) {
    k[10] = k[11] = 0xff; // IPv4-mapped, matches a dual-stack socket's sender
    std::memcpy(&k[12], &a4, 4);
    return k;
  }
  return std::nullopt;
}

AddrKey key_from_sockaddr(const sockaddr_storage &ss) {
  AddrKey k{};
  if (ss.ss_family == AF_INET6) {
    auto *a6 = reinterpret_cast<const sockaddr_in6 *>(&ss);
    std::memcpy(k.data(), &a6->sin6_addr, 16);
  } else if (ss.ss_family == AF_INET) {
    auto *a4 = reinterpret_cast<const sockaddr_in *>(&ss);
    k[10] = k[11] = 0xff;
    std::memcpy(&k[12], &a4->sin_addr, 4);
  }
  return k;
}

uint64_t mac_to_clock_id(const std::string &mac_str) {
  unsigned int mac[6];
  if (std::sscanf(mac_str.c_str(), "%02x:%02x:%02x:%02x:%02x:%02x", &mac[0],
                  &mac[1], &mac[2], &mac[3], &mac[4], &mac[5]) != 6)
    return 0;

  // EUI-48 -> EUI-64 by inserting FF:FE in the middle.
  return uint64_t(mac[0]) << 56 | uint64_t(mac[1]) << 48 |
         uint64_t(mac[2]) << 40 | uint64_t(0xFF) << 32 | uint64_t(0xFE) << 24 |
         uint64_t(mac[3]) << 16 | uint64_t(mac[4]) << 8 | uint64_t(mac[5]);
}
