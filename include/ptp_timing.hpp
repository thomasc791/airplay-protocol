#pragma once

#include "socket.hpp"

#include <cstdint>
#include <memory>
#include <set>
#include <sys/socket.h>
#include <vector>

class PTPEventHandler {
public:
  PTPEventHandler();
  ~PTPEventHandler();

  uint64_t get_port() { return listener_->get_port(); }

  void start();
  void set_peers(std::vector<uint8_t> peer);

private:
  std::unique_ptr<UDPServer> listener_;
  std::atomic<bool> running_{false};

  std::set<std::vector<uint8_t>> peers;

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

  void set_peers(std::vector<uint8_t> peer);

private:
  std::unique_ptr<UDPServer> listener_;
  std::atomic<bool> running_{false};

  std::set<std::vector<uint8_t>> peers;

  void handle_ptp_general(const char *data, size_t length,
                          const sockaddr_storage &sender);
};

std::shared_ptr<PTPGeneralHandler> create_ptp_general_handler();

std::string addr_to_string(const sockaddr_storage &sender,
                           uint16_t *port = nullptr);
