#pragma once

#include "socket.hpp"

#include <cstdint>
#include <map>
#include <memory>
#include <set>
#include <sys/socket.h>

struct PTPHeader {
  uint8_t messageType;
  uint8_t version;
  uint8_t length;
  uint8_t domain;
  uint16_t flags;
  int64_t correction;
  uint64_t clockId;
  uint16_t portNumber;
  uint16_t sequenceId;
  int8_t logInterval;
};

struct PTPTimestamp {
  uint64_t seconds;
  uint32_t nanos;
};

using AddrKey = std::array<uint8_t, 16>;

struct PeerInfo {
  std::string id;
  std::set<AddrKey> addrs;
  std::optional<uint64_t> clockId;
  std::optional<int64_t> deviceType;
  std::optional<bool> portMatchOverride;
};

class PTPEventHandler {
public:
  PTPEventHandler();
  ~PTPEventHandler();

  uint64_t get_port() { return listener_->get_port(); }

  void start();
  void set_peers(PeerInfo peer);

private:
  std::unique_ptr<UDPServer> listener_;
  std::atomic<bool> running_{false};

  struct timespec time_;
  std::map<uint64_t, PeerInfo> peers_;
  std::map<AddrKey, uint64_t> addrToClock_;
  std::set<AddrKey> trustedAddrs_;
  std::mutex peersMutex_;

  void handle_ptp_event(const char *data, size_t length,
                        const sockaddr_storage &sender);
};

std::shared_ptr<PTPEventHandler> create_ptp_event_handler();

class PTPGeneralHandler {
public:
  PTPGeneralHandler();
  ~PTPGeneralHandler();

  uint64_t get_port() { return listener_->get_port(); }

  void start();

  void set_peers(PeerInfo peer);

private:
  std::unique_ptr<UDPServer> listener_;
  std::atomic<bool> running_{false};

  struct timespec time_;
  std::map<uint64_t, PeerInfo> peers_;
  std::map<AddrKey, uint64_t> addrToClock_;
  std::set<AddrKey> trustedAddrs_;
  std::mutex peersMutex_;

  void handle_ptp_general(const char *data, size_t length,
                          const sockaddr_storage &sender);
};

std::shared_ptr<PTPGeneralHandler> create_ptp_general_handler();

std::string addr_to_string(const sockaddr_storage &sender,
                           uint16_t *port = nullptr);

int parse_ptp_header(std::span<const uint8_t> pkt, PTPHeader &out);
int parse_origin_timestamp(std::span<const uint8_t> pkt, PTPTimestamp &out);

static inline uint16_t rd16(const uint8_t *p);
static inline uint64_t rd64(const uint8_t *p);

std::optional<AddrKey> key_from_string(const char *text);
AddrKey key_from_sockaddr(const sockaddr_storage &ss);
