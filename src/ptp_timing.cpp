#include "ptp_timing.hpp"
#include "utils.hpp"

#include <arpa/inet.h>
#include <cstring>
#include <ctime>
#include <iostream>
#include <memory>
#include <mutex>
#include <netinet/in.h>
#include <sys/socket.h>

constexpr const char *tagEvent = "PTPEventHandler";
constexpr const char *tagGeneral = "PTPGeneralHandler";

static inline uint16_t rd16(const uint8_t *p) {
  return uint16_t(p[0] << 8 | p[1]);
}
static inline uint64_t rd64(const uint8_t *p) {
  uint64_t v = 0;
  for (int i = 0; i < 8; ++i)
    v = (v << 8) | p[i];
  return v;
}

PTPEventHandler::PTPEventHandler(std::shared_ptr<PTPContext> context)
    : context_(context) {
  auto callback = [this](const char *data, size_t length,
                         sockaddr_storage sender) {
    this->handle_ptp_event(data, length, sender);
  };
  clockID_ = mac_to_clock_id(get_system_mac_address());

  listener_ = std::make_unique<UDPServer>(callback, "PTPEventHandler", 319);
}

PTPEventHandler::~PTPEventHandler() {
  listener_.reset();
  log_event(tagEvent, "Deleting handler.");
}

void PTPEventHandler::start() { listener_->start(); };

void PTPEventHandler::set_peers(PeerInfo peer) {
  if (!peer.clockId.has_value()) {
    return;
  }

  {
    std::lock_guard<std::mutex> lock(peersMutex_);

    for (const auto &addr : peer.addrs) {
      trustedAddrs_.insert(addr);
      addrToClock_[addr] = peer.clockId.value();
    }
  }

  {
    std::lock_guard<std::mutex> lock(context_->stateMutex);

    context_->peers.insert_or_assign(peer.clockId.value(), peer);
  }

  log_event(tagEvent, "inserted ID:");
  std::cout << peer.clockId.value() << std::endl;
}

void PTPEventHandler::handle_ptp_event(const char *data, size_t length,
                                       const sockaddr_storage &sender) {
  clock_gettime(CLOCK_MONOTONIC, &time_);

  AddrKey addr = key_from_sockaddr(sender);
  {
    std::lock_guard<std::mutex> lock(peersMutex_);

    if (!trustedAddrs_.contains(addr))
      return;
  }

  PTPHeader header;
  std::span<const uint8_t> pkt(reinterpret_cast<const uint8_t *>(data), length);
  int err = parse_ptp_header(pkt, header);
  if (err < 0) {
    return;
  }
  switch (header.messageType) {
  case Sync: {
    int64_t t2_ns = (int64_t(time_.tv_sec) * 1000000000LL) + time_.tv_nsec;
    {
      std::lock_guard<std::mutex> lock(context_->stateMutex);
      context_->t2TS[header.sequenceId] = t2_ns;
    }
    break;
  }
  case DelayReq:
    break;
  }
}

std::shared_ptr<PTPEventHandler>
create_ptp_event_handler(std::shared_ptr<PTPContext> context) {
  return std::make_shared<PTPEventHandler>(context);
}

PTPGeneralHandler::PTPGeneralHandler(std::shared_ptr<PTPContext> context)
    : context_(context) {
  auto callback = [this](const char *data, size_t length,
                         sockaddr_storage sender) {
    this->handle_ptp_general(data, length, sender);
  };

  clockID_ = mac_to_clock_id(get_system_mac_address());

  listener_ = std::make_unique<UDPServer>(callback, "PTPGeneralHandler", 320);
}

PTPGeneralHandler::~PTPGeneralHandler() {
  listener_.reset();
  log_event(tagGeneral, "Deleting handler.");
}

void PTPGeneralHandler::start() { listener_->start(); };

void PTPGeneralHandler::set_peers(PeerInfo peer) {
  if (!peer.clockId.has_value()) {
    return;
  }

  {
    std::lock_guard<std::mutex> lock(peersMutex_);

    for (const auto &addr : peer.addrs) {
      trustedAddrs_.insert(addr);
      addrToClock_[addr] = peer.clockId.value();
    }
  }

  {
    std::lock_guard<std::mutex> lock(context_->stateMutex);

    context_->peers.insert_or_assign(peer.clockId.value(), peer);
  }

  log_event(tagGeneral, "inserted ID:");
  std::cout << peer.clockId.value() << std::endl;
}

void PTPGeneralHandler::handle_ptp_general(const char *data, size_t length,
                                           const sockaddr_storage &sender) {
  clock_gettime(CLOCK_MONOTONIC, &time_);

  AddrKey addr = key_from_sockaddr(sender);
  {
    std::lock_guard<std::mutex> lock(peersMutex_);

    if (!trustedAddrs_.contains(addr))
      return;
  }

  PTPHeader header;
  std::span<const uint8_t> pkt(reinterpret_cast<const uint8_t *>(data), length);
  int err = parse_ptp_header(pkt, header);
  if (err < 0) {
    return;
  }
  auto body = pkt.subspan(34);
  PTPTimestamp ts;
  err = parse_origin_timestamp(body, ts);
  if (err < 0) {
    return;
  }
  switch (header.messageType) {
  case FollowUp: {
    int64_t t1_ns = (int64_t(ts.seconds) * 1000000000LL) + ts.nanos;
    {
      std::lock_guard<std::mutex> lock(context_->stateMutex);

      auto it = context_->t2TS.find(header.sequenceId);
      if (it == context_->t2TS.end()) {
        return;
      }
      int64_t t2_ns = context_->t2TS[header.sequenceId];

      context_->t2TS.erase(it);
      context_->m2sDelay = t2_ns - t1_ns;
    }
    break;
  }
  case DelayResp: {
    int64_t t4_ns = (int64_t(ts.seconds) * 1000000000LL) + ts.nanos;
    {
      std::lock_guard<std::mutex> lock(context_->stateMutex);

      auto it = context_->t3TS.find(header.sequenceId);
      if (it == context_->t3TS.end()) {
        return;
      }
      int64_t t3_ns = context_->t3TS[header.sequenceId];

      context_->t3TS.erase(it);

      context_->s2mDelay = t4_ns - t3_ns;
      int64_t meanDelay = (context_->m2sDelay + context_->s2mDelay) / 2;
      context_->current_clock_offset = context_->m2sDelay - meanDelay;
    }
    break;
  }
  case Announce:
    break;
  }
}

std::shared_ptr<PTPGeneralHandler>
create_ptp_general_handler(std::shared_ptr<PTPContext> context) {
  return std::make_shared<PTPGeneralHandler>(context);
}

std::string addr_to_string(const sockaddr_storage &sender, uint16_t *port) {
  char buf[INET6_ADDRSTRLEN];

  if (sender.ss_family == AF_INET6) {
    auto *a6 = reinterpret_cast<const sockaddr_in6 *>(&sender);
    if (port) {
      {
        *port = ntohs(a6->sin6_port);
      }
    }
    if (IN6_IS_ADDR_V4MAPPED(&a6->sin6_addr)) {
      in_addr v4;
      memcpy(&v4, &a6->sin6_addr.s6_addr[12], 4);
      inet_ntop(AF_INET, &v4, buf, sizeof(buf));
    } else {
      inet_ntop(AF_INET6, &a6->sin6_addr, buf, sizeof(buf));
    }
  } else if (sender.ss_family == AF_INET) {
    auto *a4 = reinterpret_cast<const sockaddr_in *>(&sender);
    if (port) {
      *port = ntohs(a4->sin_port);
    }
    inet_ntop(AF_INET, &a4->sin_addr, buf, sizeof(buf));
  }
  return buf;
}

int parse_ptp_header(std::span<const uint8_t> pkt, PTPHeader &out) {
  if (pkt.size() < 34) {
    return -1;
  }
  const uint8_t *d = pkt.data();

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

int parse_origin_timestamp(std::span<const uint8_t> body, PTPTimestamp &out) {
  if (body.size() < 10) {
    return -1;
  }

  const uint8_t *p = body.data();

  uint64_t s = 0;
  for (int i = 0; i < 6; ++i)
    s = (s << 8) | p[i];
  uint32_t ns = uint32_t(p[6]) << 24 | p[7] << 16 | p[8] << 8 | p[9];

  out.seconds = s;
  out.nanos = ns;

  return 1;
}

std::optional<AddrKey> key_from_string(const char *text) {
  AddrKey k{};
  in6_addr a6;
  if (inet_pton(AF_INET6, text, &a6) == 1) {
    std::memcpy(k.data(), &a6, 16);
    return k;
  }
  in_addr a4;
  if (inet_pton(AF_INET, text, &a4) == 1) {
    k[10] = k[11] = 0xff;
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
std::array<uint8_t, 44> build_delay_req(uint8_t transportSpecific,
                                        uint8_t domain, uint64_t localClockId,
                                        uint16_t localPortNumber,
                                        uint16_t sequenceId) {
  std::array<uint8_t, 44>
      pkt{}; // Zero-initializes header reserved fields and 10-byte timestamp

  pkt[0] = static_cast<uint8_t>((transportSpecific & 0xF0) |
                                0x01); // Delay_Req = 0x1
  pkt[1] = 0x02;                       // PTPv2

  // messageLength = 44 (big-endian)
  pkt[2] = 0x00;
  pkt[3] = 0x2C;

  pkt[4] = domain;
  pkt[5] = 0x00;

  // flagField = 0x0400 (Unicast)
  pkt[6] = 0x04;
  pkt[7] = 0x00;

  // Bytes 8..19 remain 0 (correctionField + reserved)

  // sourcePortIdentity.clockIdentity (bytes 20..27, big-endian)
  for (int i = 0; i < 8; ++i) {
    pkt[20 + i] = static_cast<uint8_t>((localClockId >> (56 - i * 8)) & 0xFF);
  }

  // sourcePortIdentity.portNumber (bytes 28..29, big-endian)
  pkt[28] = static_cast<uint8_t>((localPortNumber >> 8) & 0xFF);
  pkt[29] = static_cast<uint8_t>(localPortNumber & 0xFF);

  // sequenceId (bytes 30..31, big-endian)
  pkt[30] = static_cast<uint8_t>((sequenceId >> 8) & 0xFF);
  pkt[31] = static_cast<uint8_t>(sequenceId & 0xFF);

  pkt[32] = 0x01; // controlField: 1 = Delay_Req
  pkt[33] = 0x7F; // logMessageInterval: 0x7F for unicast

  // Bytes 34..43 remain 0 (originTimestamp)
  return pkt;
}

uint64_t mac_to_clock_id(const std::string &mac_str) {
  unsigned int mac[6];

  if (std::sscanf(mac_str.c_str(), "%02x:%02x:%02x:%02x:%02x:%02x", &mac[0],
                  &mac[1], &mac[2], &mac[3], &mac[4], &mac[5]) != 6) {
    return 0;
  }

  uint64_t clock_id = 0;

  clock_id |= (static_cast<uint64_t>(mac[0]) << 56);
  clock_id |= (static_cast<uint64_t>(mac[1]) << 48);
  clock_id |= (static_cast<uint64_t>(mac[2]) << 40);

  clock_id |= (static_cast<uint64_t>(0xFF) << 32);
  clock_id |= (static_cast<uint64_t>(0xFE) << 24);

  clock_id |= (static_cast<uint64_t>(mac[3]) << 16);
  clock_id |= (static_cast<uint64_t>(mac[4]) << 8);
  clock_id |= (static_cast<uint64_t>(mac[5]));

  return clock_id;
}
