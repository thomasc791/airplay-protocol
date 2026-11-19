#include "timing.hpp"
#include "utils.hpp"

#include <iostream>
#include <memory>

constexpr std::string tag = "TimingHandler";

TimingHandler::TimingHandler() {
  auto callback = [this](const char *data, size_t length,
                         sockaddr_storage sender) {
    this->handle_ptp_timing(data, length, sender);
  };
  listener_ = std::make_unique<UDPServer>(callback, "TimingHandler", 0);
}

TimingHandler::~TimingHandler() {
  listener_.reset();
  log_event(tag, "Deleting handler.");
}

void TimingHandler::start() { listener_->start(); };

void TimingHandler::handle_ptp_timing(const char *data, size_t length,
                                      sockaddr_storage sender) {
  log_event(tag, data);
}

std::unique_ptr<TimingHandler> create_timing_handler() {
  return std::make_unique<TimingHandler>();
}
