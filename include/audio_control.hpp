#pragma once

#include "audio_stream.hpp"
#include "socket.hpp"

#include <atomic>
#include <cstdint>
#include <memory>

class AudioControlHandler {
public:
  AudioControlHandler(Protocol protocol, std::shared_ptr<AudioPlayer>);
  ~AudioControlHandler();

  uint64_t get_port();

  void start();

private:
  std::shared_ptr<AudioPlayer> audioPlayer_;
  bool loggedAnchor_ = false;
  Protocol protocol_;
  int fd_;
  std::unique_ptr<UDPServer> udpListener_;
  std::unique_ptr<TCPServer> tcpListener_;
  std::atomic<bool> running_{false};

  void handle_udp_controls(const char *data, size_t length,
                           sockaddr_storage sender);
  void handle_tcp_controls(int id);
};

std::shared_ptr<AudioControlHandler>
create_audio_control_handler(Protocol protocol, std::shared_ptr<AudioPlayer>);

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
