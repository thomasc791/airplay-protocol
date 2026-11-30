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
  uint16_t length;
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

enum PTPMsg : uint8_t {
  Sync = 0x0,
  DelayReq = 0x1,
  FollowUp = 0x8,
  DelayResp = 0x9,
  Announce = 0xb
};

struct PTPContext {
  std::mutex stateMutex;

  std::map<uint64_t, PeerInfo> peers;
  std::map<uint16_t, int64_t> t2TS;
  std::map<uint16_t, int64_t> t3TS;

  int64_t s2mDelay = 0;
  int64_t m2sDelay = 0;
  int64_t current_clock_offset = 0;
};

struct PeerState {
  int64_t time;
  uint16_t sequenceId;
};

class PTPEventHandler {
public:
  PTPEventHandler(std::shared_ptr<PTPContext> context);
  ~PTPEventHandler();

  uint64_t get_port() { return listener_->get_port(); }

  void start();
  void set_peers(PeerInfo peer);

private:
  std::unique_ptr<UDPServer> listener_;
  std::atomic<bool> running_{false};
  uint64_t clockID_;

  struct timespec time_;
  std::shared_ptr<PTPContext> context_;
  std::map<AddrKey, uint64_t> addrToClock_;
  std::set<AddrKey> trustedAddrs_;
  std::mutex peersMutex_;

  void handle_ptp_event(const char *data, size_t length,
                        const sockaddr_storage &sender);
};

std::shared_ptr<PTPEventHandler>
create_ptp_event_handler(std::shared_ptr<PTPContext> context);

class PTPGeneralHandler {
public:
  PTPGeneralHandler(std::shared_ptr<PTPContext> context);
  ~PTPGeneralHandler();

  uint64_t get_port() { return listener_->get_port(); }

  void start();

  void set_peers(PeerInfo peer);

private:
  std::unique_ptr<UDPServer> listener_;
  std::atomic<bool> running_{false};
  uint64_t clockID_;

  struct timespec time_;
  std::shared_ptr<PTPContext> context_;
  std::map<AddrKey, uint64_t> addrToClock_;
  std::set<AddrKey> trustedAddrs_;
  std::mutex peersMutex_;

  void handle_ptp_general(const char *data, size_t length,
                          const sockaddr_storage &sender);
};

std::shared_ptr<PTPGeneralHandler>
create_ptp_general_handler(std::shared_ptr<PTPContext> context);

std::string addr_to_string(const sockaddr_storage &sender,
                           uint16_t *port = nullptr);

int parse_ptp_header(std::span<const uint8_t> pkt, PTPHeader &out);
int parse_origin_timestamp(std::span<const uint8_t> pkt, PTPTimestamp &out);

static inline uint16_t rd16(const uint8_t *p);
static inline uint64_t rd64(const uint8_t *p);

std::optional<AddrKey> key_from_string(const char *text);
AddrKey key_from_sockaddr(const sockaddr_storage &ss);

uint64_t mac_to_clock_id(const std::string &mac_str);
