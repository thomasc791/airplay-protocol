#include "audio_control.hpp"
#include "utils.hpp"

#include <cstdio>
#include <iostream>
#include <memory>
#include <net/if.h>
#include <sys/socket.h>
#include <unistd.h>

constexpr std::string tag = "AudioControl";

namespace {
uint32_t rd32(const uint8_t *p) {
  return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 |
         uint32_t(p[3]);
}
uint64_t rd64(const uint8_t *p) {
  return uint64_t(rd32(p)) << 32 | rd32(p + 4);
}

// shairport-sync: realtime streams need 11025 extra frames (0.25 s at
// 44.1 kHz) to line up. Empirical, not documented: verify by ear.
constexpr uint32_t kRealtimeFudgeFrames = 11025;
} // namespace

AudioControlHandler::AudioControlHandler(
    Protocol protocol, std::shared_ptr<AudioPlayer> audioPlayer)
    : audioPlayer_(audioPlayer), protocol_(protocol) {
  switch (protocol) {
  case Protocol::UDP:
    udpListener_ = std::make_unique<UDPServer>(
        [this](const char *data, size_t length, sockaddr_storage sender) {
          this->handle_udp_controls(data, length, sender);
        },
        "AudioControlHandler", 0);
    break;
  case Protocol::TCP:
    tcpListener_ = std::make_unique<TCPServer>(
        [this](int id) { this->handle_tcp_controls(id); },
        "AudioControlHandler", 0, timeval{1, 0});
  }
}

uint64_t AudioControlHandler::get_port() {
  switch (protocol_) {
  case (Protocol::UDP):
    return udpListener_->get_port();
    break;
  case (Protocol::TCP):
    return tcpListener_->get_port();
  }
}

AudioControlHandler::~AudioControlHandler() {
  switch (protocol_) {
  case (Protocol::UDP):
    udpListener_.reset();
    break;
  case (Protocol::TCP):
    tcpListener_.reset();
  }
  log_event(tag, "Deleting handler.");
}

void AudioControlHandler::start() {
  switch (protocol_) {
  case (Protocol::UDP):
    udpListener_->start();
    break;
  case (Protocol::TCP):
    tcpListener_->start();
  }
}

void AudioControlHandler::handle_udp_controls(const char *data, size_t length,
                                              sockaddr_storage sender) {
  running_ = udpListener_->is_running();
  auto *p = reinterpret_cast<const uint8_t *>(data);
  if (!audioPlayer_ || length < 28)
    return;

  switch (p[1]) {
  case 0xD7: { // anchor announcement, about once a second
    uint32_t frameWithLatency = rd32(p + 4);
    uint64_t masterNs = rd64(p + 8); // plain nanoseconds, not secs/frac
    uint32_t frameAtTime = rd32(p + 16);
    uint64_t clockId = rd64(p + 20);

    if (!loggedAnchor_) {
      loggedAnchor_ = true;
      log_event(tag,
                "First 0xD7 anchor: clock " + std::to_string(clockId) +
                    ", stream latency " +
                    std::to_string(int32_t(frameAtTime - frameWithLatency)) +
                    " frames");
    }
    audioPlayer_->set_anchor(frameWithLatency - kRealtimeFudgeFrames,
                             int64_t(masterNs));
    break;
  }
  case 0xD6:
  default:
    break;
  }
}

void AudioControlHandler::handle_tcp_controls(int id) {
  fd_ = id;
  running_ = tcpListener_->is_running();

  constexpr size_t BUFFER_SIZE = 4096;
  char buffer[BUFFER_SIZE];

  while (running_) {
    running_ = tcpListener_->is_running();
    ssize_t bytes_read = recv(id, buffer, BUFFER_SIZE, 0);

    if (bytes_read > 0) {
      std::cout << "[" << tag << "]" << std::endl
                << chars_to_hex_c((const uint8_t *)buffer, bytes_read)
                << std::endl;
    } else if (bytes_read == 0) {
      std::cout << "[" << tag << "] TCP Client disconnected." << std::endl;
      break;
    } else {
      break;
    }
  }
}

int get_key(ControlSlotArray streams, size_t key) {
  for (size_t i = 0; i < streams.size(); i++) {
    if (streams[i].active && streams[i].streamID == key) {
      return i;
    }
  }
  return -1;
}

int available_stream(ControlSlotArray streams) {
  for (size_t i = 0; i < streams.size(); i++) {
    if (!streams[i].active) {
      return i;
    }
  }

  return -1;
}

std::shared_ptr<AudioControlHandler>
create_audio_control_handler(Protocol protocol,
                             std::shared_ptr<AudioPlayer> player) {
  return std::make_shared<AudioControlHandler>(protocol, player);
}
