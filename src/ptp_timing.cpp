#include "ptp_timing.hpp"
#include "utils.hpp"

#include <arpa/inet.h>
#include <cstring>
#include <ctime>
#include <iostream>
#include <memory>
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

PTPEventHandler::PTPEventHandler() {
  auto callback = [this](const char *data, size_t length,
                         sockaddr_storage sender) {
    this->handle_ptp_event(data, length, sender);
  };
  listener_ = std::make_unique<UDPServer>(callback, "PTPEventHandler", 319);
}

PTPEventHandler::~PTPEventHandler() {
  listener_.reset();
  log_event(tagEvent, "Deleting handler.");
}

void PTPEventHandler::start() { listener_->start(); };

void PTPEventHandler::set_peers(PeerInfo peer) {
  if (peer.clockId.has_value()) {
    peers_.emplace(peer.clockId.value(), peer);
  }
}

void PTPEventHandler::handle_ptp_event(const char *data, size_t length,
                                       const sockaddr_storage &sender) {
  clock_gettime(CLOCK_MONOTONIC, &time_);

  AddrKey addr = key_from_sockaddr(sender);
  if (!trustedAddrs_.contains(addr))
    return;

  PTPHeader header;
  std::span<const uint8_t> pkt(reinterpret_cast<const uint8_t *>(data), length);
  int err = parse_ptp_header(pkt, header);
  if (err < 0) {
    return;
  }
  auto body = pkt.subspan(34);
  PTPTimestamp ts;
  switch (header.messageType) {
  case 0x0:
    err = parse_origin_timestamp(body, ts);
    if (err < 0) {
      return;
    }
    break;
  case 0x1:
    break;
  }
  log_event(tagEvent, peers_[header.clockId].id);
}

std::shared_ptr<PTPEventHandler> create_ptp_event_handler() {
  return std::make_shared<PTPEventHandler>();
}

PTPGeneralHandler::PTPGeneralHandler() {
  auto callback = [this](const char *data, size_t length,
                         sockaddr_storage sender) {
    this->handle_ptp_general(data, length, sender);
  };
  listener_ = std::make_unique<UDPServer>(callback, "PTPGeneralHandler", 320);
}

PTPGeneralHandler::~PTPGeneralHandler() {
  listener_.reset();
  log_event(tagGeneral, "Deleting handler.");
}

void PTPGeneralHandler::start() { listener_->start(); };

void PTPGeneralHandler::set_peers(PeerInfo peer) {
  if (peer.clockId.has_value()) {
    peers_.insert_or_assign(peer.clockId.value(), peer);
  }
}

void PTPGeneralHandler::handle_ptp_general(const char *data, size_t length,
                                           const sockaddr_storage &sender) {
  clock_gettime(CLOCK_MONOTONIC, &time_);

  AddrKey addr = key_from_sockaddr(sender);
  if (!trustedAddrs_.contains(addr))
    return;

  PTPHeader header;
  std::span<const uint8_t> pkt(reinterpret_cast<const uint8_t *>(data), length);
  int err = parse_ptp_header(pkt, header);
  if (err < 0) {
    return;
  }
  auto body = pkt.subspan(34);
  PTPTimestamp ts;
  switch (header.messageType) {
  case 0x0:
    err = parse_origin_timestamp(body, ts);
    if (err < 0) {
      return;
    }
    break;
  case 0x1:
    break;
  }

  std::cout << "Clock id:" << header.clockId << std::endl;
  log_event(tagGeneral, peers_[header.clockId].id);
}

std::shared_ptr<PTPGeneralHandler> create_ptp_general_handler() {
  return std::make_shared<PTPGeneralHandler>();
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
  }
  return k;
}
