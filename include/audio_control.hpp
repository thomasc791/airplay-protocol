#pragma once

#include "audio_player.hpp"
#include "audio_stream.hpp"
#include "socket.hpp"

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>

class AudioControlHandler {
public:
  AudioControlHandler(Protocol protocol, std::shared_ptr<AudioPlayer> player);
  ~AudioControlHandler();

  uint64_t get_port();

  void start();

  // Where resent packets (0xD6) are delivered.
  void set_data_handler(std::weak_ptr<AudioDataHandler> h) { dataHandler_ = h; }
  // Ask the sender to resend `count` packets starting at sequence `first`.
  void request_resend(uint16_t first, uint16_t count);

private:
  Protocol protocol_;
  int fd_;
  std::unique_ptr<UDPServer> udpListener_;
  std::unique_ptr<TCPServer> tcpListener_;
  std::atomic<bool> running_{false};
  std::shared_ptr<AudioPlayer> audioPlayer_; // null for remote-control streams
  bool loggedAnchor_ = false;

  std::weak_ptr<AudioDataHandler> dataHandler_;
  std::mutex senderMutex_;
  std::optional<sockaddr_storage> senderAddr_; // from 0xD7 packets

  void handle_udp_controls(const char *data, size_t length,
                           sockaddr_storage sender);
  void handle_tcp_controls(int id);
};

std::shared_ptr<AudioControlHandler>
create_audio_control_handler(Protocol protocol,
                             std::shared_ptr<AudioPlayer> player);

struct ControlSlot {
  uint64_t streamID = -1;
  bool active = false;
  std::shared_ptr<AudioControlHandler> stream;

  int reset() {
    this->stream.reset();
    this->active = false;
    this->streamID = -1;

    return this->stream ? -1 : 1;
  }
  std::shared_ptr<AudioControlHandler> &
  create(Protocol protocol, uint64_t id,
         std::shared_ptr<AudioPlayer> player = nullptr) {
    this->stream = create_audio_control_handler(protocol, std::move(player));
    this->stream->start();
    this->active = true;
    this->streamID = id;

    return this->stream;
  }
};

typedef std::array<ControlSlot, MAX_STREAMS> ControlSlotArray;

int get_key(ControlSlotArray streams, size_t key);
int available_stream(ControlSlotArray streams);
