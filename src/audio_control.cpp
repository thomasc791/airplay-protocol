#include "audio_control.hpp"
#include "utils.hpp"

#include <cstdio>
#include <iostream>
#include <memory>
#include <net/if.h>
#include <sys/socket.h>
#include <unistd.h>

constexpr std::string tag = "AudioControl";

AudioControlHandler::AudioControlHandler(Protocol protocol,
                                         std::shared_ptr<AudioPlayer> player)
    : protocol_(protocol), audioPlayer_(std::move(player)) {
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
  return -1;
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

namespace {
uint32_t rd32(const uint8_t *p) {
  return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 |
         uint32_t(p[3]);
}
uint64_t rd64(const uint8_t *p) {
  return uint64_t(rd32(p)) << 32 | rd32(p + 4);
}

// shairport-sync found realtime streams need 11025 extra frames (0.25 s at
// 44.1 kHz) of delay to line up. Empirical, not documented: verify by ear.
constexpr uint32_t kRealtimeFudgeFrames = 11025;
} // namespace

void AudioControlHandler::request_resend(uint16_t first, uint16_t count) {
  sockaddr_storage dest;
  {
    std::lock_guard<std::mutex> lock(senderMutex_);
    if (!senderAddr_ || !udpListener_)
      return; // no 0xD7 yet: we don't know where to send
    dest = *senderAddr_;
  }
  // 0x80, 0xD5 (AirPlay 2 resend), our request number, first seq, count.
  uint8_t req[8] = {0x80,
                    0xD5,
                    0x00,
                    0x01,
                    uint8_t(first >> 8),
                    uint8_t(first),
                    uint8_t(count >> 8),
                    uint8_t(count)};
  udpListener_->send_to(req, sizeof(req), dest);
  log_event(tag, "Resend requested: " + std::to_string(count) +
                     " packet(s) from seq " + std::to_string(first));
}

void AudioControlHandler::handle_udp_controls(const char *data, size_t length,
                                              sockaddr_storage sender) {
  running_ = udpListener_->is_running();
  auto *p = reinterpret_cast<const uint8_t *>(data);
  if (!audioPlayer_ || length < 28)
    return;

  switch (p[1]) {
  case 0xD7: { // anchor announcement, sent about once a second
    uint32_t frameWithLatency = rd32(p + 4); // = frameAtTime - stream latency
    uint64_t masterNs = rd64(p + 8);         // PTP time in plain nanoseconds

    uint32_t anchorRtp = frameWithLatency - kRealtimeFudgeFrames;
    {
      std::lock_guard<std::mutex> lock(senderMutex_);
      senderAddr_ = sender; // resend requests go back to this address
    }
    if (!loggedAnchor_) {
      loggedAnchor_ = true;
    }
    audioPlayer_->set_anchor(anchorRtp, int64_t(masterNs));
    break;
  }
  case 0xD6: // resent audio packet: the original RTP packet starts at byte 4
    if (auto h = dataHandler_.lock())
      h->process_rtp_packet(p + 4, length - 4);
    break;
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
  return std::make_shared<AudioControlHandler>(protocol, std::move(player));
}
