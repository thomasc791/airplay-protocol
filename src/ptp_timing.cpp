#include "ptp_timing.hpp"
#include "utils.hpp"

#include <arpa/inet.h>
#include <cstring>
#include <memory>
#include <netinet/in.h>
#include <sys/socket.h>

constexpr const char *tagEvent = "PTPEventHandler";
constexpr const char *tagGeneral = "PTPGeneralHandler";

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

void PTPEventHandler::handle_ptp_event(const char *data, size_t length,
                                       const sockaddr_storage &sender) {
  std::string address = addr_to_string(sender, nullptr);
  log_event(tagEvent, data);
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

void PTPGeneralHandler::handle_ptp_general(const char *data, size_t length,
                                           const sockaddr_storage &sender) {
  std::string addr = addr_to_string(sender, nullptr);
  log_event(tagGeneral, addr);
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
