#pragma once
// PTP (IEEE 1588 / 802.1AS-flavoured) slave clock for AirPlay 2.
//
// The sender (iPhone/Mac/HomePod) is the master. We listen on the standard PTP
// ports, 319 (event: Sync, Delay_Req) and 320 (general: Follow_Up, Delay_Resp,
// Announce), and estimate
//
//     offset = local_clock - master_clock
//
// so that a master timestamp (e.g. from SETRATEANCHORTIME) converts to our
// clock as `local = master + offset`.
//
// Estimation:
//   * Every Sync (t2 = our rx time) + Follow_Up (t1 = master tx time) pair gives
//     m2s = t2 - t1 = offset + pathDelay. pathDelay >= 0, so the minimum m2s
//     over a short window is the best one-way estimate.
//   * If the master answers our Delay_Req (t3 = our tx, t4 = master rx),
//     s2m = t4 - t3 = pathDelay - offset, and the two-way estimate
//     offset = (min m2s - min s2m) / 2 removes the path delay too.
//     Apple masters may never answer; then we stay on the one-way estimate
//     (error = one-way delay, typically well under 1 ms on a LAN).
//
// The local clock is CLOCK_MONOTONIC_RAW (see ptp_local_now_ns()). The audio
// scheduler MUST use the same function.

#include "socket.hpp"

#include <array>
#include <atomic>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <sys/socket.h>
#include <vector>

struct PTPHeader {
  uint8_t transportSpecific;
  uint8_t messageType;
  uint8_t version;
  uint16_t length;
  uint8_t domain;
  uint16_t flags;
  int64_t correction; // nanoseconds * 2^16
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
  Announce = 0xb,
  Signaling = 0xc
};

// One filter window: (local time the sample was taken, sample value).
class MinWindow {
public:
  explicit MinWindow(int64_t spanNs) : spanNs_(spanNs) {}
  void add(int64_t now, int64_t value);
  std::optional<int64_t> min(int64_t now) const;
  void clear() { samples_.clear(); }
  size_t size() const { return samples_.size(); }

private:
  int64_t spanNs_;
  std::deque<std::pair<int64_t, int64_t>> samples_;
};

// Shared state between the event (319) and general (320) handlers.
struct PTPContext {
  std::mutex stateMutex;

  std::map<uint64_t, PeerInfo> peers;

  // Half-finished measurements, keyed by sequenceId. Whichever half arrives
  // second completes the sample (Sync and Follow_Up arrive on different
  // threads, so either order is possible).
  std::map<uint16_t, int64_t> t1TS; // Follow_Up: master tx time of Sync
  std::map<uint16_t, int64_t> t2TS; // Sync: our rx time
  std::map<uint16_t, int64_t> t3TS; // Delay_Req: our tx time (our seq space)

  MinWindow m2s{3'000'000'000LL}; // t2 - t1 samples, 3 s window
  MinWindow s2m{8'000'000'000LL}; // t4 - t3 samples, 8 s window (sent ~1/s)

  // Master we're locked to (source clock of the Syncs) and the grandmaster
  // timeline it advertises in Announce. SETRATEANCHORTIME's
  // networkTimeTimelineID should match grandmasterId.
  uint64_t masterClockId = 0;
  uint64_t grandmasterId = 0;
  std::optional<sockaddr_storage> masterAddr; // where to send Delay_Req

  // Published result (also readable through the accessors below).
  int64_t m2sDelay = 0; // last raw t2 - t1
  int64_t s2mDelay = 0; // last raw t4 - t3
  int64_t current_clock_offset = 0;
  int64_t meanPathDelay = 0;
  bool twoWay = false;      // true when Delay_Resp data is being used
  bool locked = false;      // at least one valid sample
  int64_t lastSampleLocal = 0;

  // Thread-safe accessors for the rest of the program.
  std::optional<int64_t> offset_ns();               // nullopt if not locked/stale
  std::optional<int64_t> master_to_local_ns(int64_t masterNs);
  uint64_t timeline_id();                            // grandmasterId or master
  void reset();                                      // new session / new master
};

class PTPEventHandler {
public:
  PTPEventHandler(std::shared_ptr<PTPContext> context);
  ~PTPEventHandler();

  uint64_t get_port() { return listener_->get_port(); }

  void start();
  void set_peers(PeerInfo peer);
  std::shared_ptr<PTPContext> context() const { return context_; }

private:
  std::unique_ptr<UDPServer> listener_;
  uint64_t clockID_;
  uint16_t delayReqSeq_ = 0;
  int64_t lastDelayReq_ = 0;

  std::shared_ptr<PTPContext> context_;
  std::set<AddrKey> trustedAddrs_;
  std::mutex peersMutex_;

  void handle_ptp_event(const char *data, size_t length,
                        const sockaddr_storage &sender);
  void maybe_send_delay_req(const PTPHeader &sync);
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
  std::shared_ptr<PTPContext> context() const { return context_; }

private:
  std::unique_ptr<UDPServer> listener_;
  uint64_t clockID_;

  std::shared_ptr<PTPContext> context_;
  std::set<AddrKey> trustedAddrs_;
  std::mutex peersMutex_;

  void handle_ptp_general(const char *data, size_t length,
                          const sockaddr_storage &sender);
};

std::shared_ptr<PTPGeneralHandler>
create_ptp_general_handler(std::shared_ptr<PTPContext> context);

// Local clock used for every PTP timestamp. Use this in the audio scheduler.
int64_t ptp_local_now_ns();

// SETRATEANCHORTIME gives networkTimeSecs + networkTimeFrac (a 64-bit binary
// fraction of a second, NOT nanoseconds). Returns master-clock nanoseconds.
int64_t ptp_network_time_to_ns(uint64_t secs, uint64_t frac);

// Our own addresses, for the timingPeerInfo in the SETUP response.
std::vector<std::string> ptp_local_addresses();

std::string addr_to_string(const sockaddr_storage &sender,
                           uint16_t *port = nullptr);

int parse_ptp_header(std::span<const uint8_t> pkt, PTPHeader &out);
int parse_timestamp(std::span<const uint8_t> body, PTPTimestamp &out);

std::optional<AddrKey> key_from_string(const char *text);
AddrKey key_from_sockaddr(const sockaddr_storage &ss);

uint64_t mac_to_clock_id(const std::string &mac_str);
