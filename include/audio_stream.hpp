#pragma once

#include "audio_decoder.hpp"
#include "audio_player.hpp"
#include "crypto.hpp"
#include "plist_encoder.hpp"
#include "socket.hpp"
#include "transport_crypto.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>

#define MAX_STREAMS 10

struct AudioSetup {
  uint64_t audioFormat = 0;
  bool supportsDynamicStreamID = false;
  uint64_t streamConnectionID = 0;
  uint64_t ct = 0;
  std::string audioMode = "";
  uint32_t spf = 352;
  uint16_t controlPort = 0;
  uint32_t latencyMax = 0;
  bool isMedia = false;
  uint8_t type = 0;
  uint64_t sr = 44100;
  u8Vec_t shk = {};
  uint32_t latencyMin = 0;

  explicit AudioSetup(const PlistEncoder::Value::Dict &dictionary);
  AudioSetup() = default;
};

class AudioDataHandler {
public:
  AudioDataHandler(const std::shared_ptr<AudioPlayer> &audioPlayer,
                   uint64_t format, u8Vec_t shk, Protocol protocol);
  ~AudioDataHandler();

  uint64_t get_port();

  void start();

  // Decrypt, decode and queue one RTP audio packet. Called for packets on the
  // data port and for resent packets (0xD6) from the control port.
  void process_rtp_packet(const uint8_t *p, size_t length);

  // Realtime streams: called with (first missing seq, count) when a gap shows up.
  using ResendRequester = std::function<void(uint16_t, uint16_t)>;
  void set_resend_requester(ResendRequester f);

private:
  Protocol protocol_;
  std::unique_ptr<TCPServer> tcpListener_;
  std::unique_ptr<UDPServer> udpListener_;
  std::atomic<bool> running_{false};
  std::atomic<bool> cancel_{false};
  u8Vec_t receiveBuffer_;

  DecryptionResult result;
  std::vector<int16_t> pcm;
  u8Vec_t tag_;
  std::array<uint8_t, 12> nonce = {0};

  uint32_t spf;
  int correctContext_;

  std::unique_ptr<CipherTransporter> cipher_;
  std::unique_ptr<AudioDecoder> audioDecoder_;

  std::shared_ptr<AudioPlayer> audioPlayer_;

  uint64_t format_;
  u8Vec_t shk_;

  // Two threads call process_rtp_packet (data port + control port), and it
  // uses the shared cipher, decoder and buffers below.
  std::mutex packetMutex_;
  std::optional<uint16_t> expectedSeq_; // next sequence number we expect
  ResendRequester requestResend_;

  void handle_tcp_data(int id);
  void handle_udp_data(const char *data, size_t length,
                       sockaddr_storage sender);
  int read_exact_bytes(int fd, u8Vec_t &recvBuffer, size_t exact_amount,
                       size_t offset);
  uint32_t extract_size_from_header(const u8Vec_t &header);
};

std::shared_ptr<AudioDataHandler>
create_audio_handler(const std::shared_ptr<AudioPlayer> &audioPlayer_,
                     uint64_t format, u8Vec_t shk, Protocol protocol);

struct StreamSlot {
  uint64_t streamID = -1;
  bool active = false;
  std::shared_ptr<AudioDataHandler> stream;

  int reset() {
    this->stream.reset();
    this->active = false;
    this->streamID = -1;

    return this->stream ? -1 : 1;
  }
  std::shared_ptr<AudioDataHandler> &
  create(const std::shared_ptr<AudioPlayer> &audioPlayer, uint64_t id,
         uint64_t format, u8Vec_t shk, Protocol protocol) {
    stream = create_audio_handler(audioPlayer, format, shk, protocol);
    stream->start();
    active = true;
    streamID = id;

    return this->stream;
  }
};

typedef std::array<StreamSlot, MAX_STREAMS> StreamSlotArray;

int get_key(StreamSlotArray streams, size_t key);
int available_stream(StreamSlotArray streams);
