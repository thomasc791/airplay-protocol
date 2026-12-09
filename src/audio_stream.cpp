#include "audio_stream.hpp"
#include "utils.hpp"
#include "ptp_timing.hpp"

#include <cstddef>
#include <cstring>
#include <iostream>
#include <unistd.h>
#include <vector>

constexpr std::string tag = "AudioHandler";
constexpr size_t BUFFER_SIZE = 0x400000;

AudioSetup::AudioSetup(const PlistEncoder::Value::Dict &dictionary) {
  for (const auto &entry : dictionary) {
    if (entry.first == "audioFormat") {
      this->audioFormat = entry.second.uintVal;
    } else if (entry.first == "supportsDynamicStreamID") {
      this->supportsDynamicStreamID = entry.second.boolVal;
    } else if (entry.first == "streamConnectionID") {
      this->streamConnectionID = entry.second.uintVal;
    } else if (entry.first == "ct") {
      this->ct = entry.second.uintVal;
    } else if (entry.first == "audioMode") {
      this->audioMode = entry.second.stringVal;
    } else if (entry.first == "spf") {
      this->spf = static_cast<uint32_t>(entry.second.uintVal);
    } else if (entry.first == "controlPort") {
      this->controlPort = static_cast<uint16_t>(entry.second.uintVal);
    } else if (entry.first == "latencyMax") {
      this->latencyMax = static_cast<uint32_t>(entry.second.uintVal);
    } else if (entry.first == "isMedia") {
      this->isMedia = entry.second.boolVal;
    } else if (entry.first == "type") {
      this->type = static_cast<uint8_t>(entry.second.uintVal);
    } else if (entry.first == "sr") {
      this->sr = entry.second.uintVal;
    } else if (entry.first == "shk") {
      this->shk = entry.second.dataVal;
    } else if (entry.first == "latencyMin") {
      this->latencyMin = static_cast<uint32_t>(entry.second.uintVal);
    }
  }
}

AudioDataHandler::AudioDataHandler(
    const std::shared_ptr<AudioPlayer> &audioPlayer, uint64_t format,
    u8Vec_t shk, Protocol protocol)
    : protocol_(protocol), tag_(16), audioPlayer_(audioPlayer), format_(format),
      shk_(shk) {
  switch (protocol_) {
  case Protocol::UDP:
    udpListener_ = std::make_unique<UDPServer>(
        [this](const char *data, size_t length, sockaddr_storage sender) {
          this->handle_udp_data(data, length, sender);
        },
        "AudioDataHandler", 0);
    log_event(tag, "Created UDP Listener");
    break;
  case Protocol::TCP:
    receiveBuffer_.resize(BUFFER_SIZE);
    tcpListener_ = std::make_unique<TCPServer>(
        [this](int id) { this->handle_tcp_data(id); }, "AudioDataHandler", 0,
        timeval{1, 0});
    log_event(tag, "Created TCP Listener");
    break;
  }

  cipher_ = create_cipher_transporter(shk_);
  cipher_->set_decryption_key(shk_);

  audioDecoder_ = create_audio_decoder(format_);
  correctContext_ = audioDecoder_->create_context();
}

AudioDataHandler::~AudioDataHandler() {
  cancel_ = true;

  audioPlayer_->wake_waiters();
  tcpListener_.reset();
  udpListener_.reset();
  log_event(tag, "Deleting handler.");
}

void AudioDataHandler::start() {
  switch (protocol_) {
  case Protocol::UDP:
    udpListener_->start();
    break;
  case Protocol::TCP:
    tcpListener_->start();
    break;
  }
};

void AudioDataHandler::handle_tcp_data(int id) {
  running_ = tcpListener_->is_running();

  if (correctContext_ < 0) {
    shutdown(id, SHUT_RDWR);
    close(id);
    return;
  }

  size_t audioSize = 0;

  while (running_) {
    int offset = read_exact_bytes(id, receiveBuffer_, 2, 0);
    if (0 >= offset)
      break;

    uint16_t payload_size = (static_cast<uint16_t>(receiveBuffer_[0]) << 8) |
                            static_cast<uint16_t>(receiveBuffer_[1]);

    if (payload_size < 38) {
      break;
    }

    audioSize = payload_size - 38;

    offset = read_exact_bytes(id, receiveBuffer_, payload_size - 2, 2);
    if (0 >= offset)
      break;

    uint16_t sequence = (static_cast<uint16_t>(receiveBuffer_[4]) << 8 |
                         static_cast<uint16_t>(receiveBuffer_[5]));
    uint32_t timestamp = (static_cast<uint32_t>(receiveBuffer_[6]) << 24 |
                          static_cast<uint32_t>(receiveBuffer_[7]) << 16 |
                          static_cast<uint32_t>(receiveBuffer_[8]) << 8 |
                          static_cast<uint32_t>(receiveBuffer_[9]));

    if (audioPlayer_->should_drop(sequence)) {
      continue;
    }

    std::memcpy(tag_.data(), receiveBuffer_.data() + payload_size - 24, 16);
    std::memcpy(nonce.data() + 4, receiveBuffer_.data() + payload_size - 8, 8);

    cipher_->decrypt(result, receiveBuffer_.data() + 14, audioSize,
                     receiveBuffer_.data() + 6, 8, nonce,
                     receiveBuffer_.data() + payload_size - 24);

    if (!result.success) {
      std::cerr << "Did not decrypt properly" << std::endl;
      continue;
    }

    pcm = std::vector<int16_t>();

    if (audioDecoder_->play_audio(result.plaintext.data(), result.size, pcm) <
        0) {
      continue;
    }

    audioPlayer_->push_frame(AudioFrame(sequence, timestamp, std::move(pcm)),
                             true, cancel_);

    result.plaintext.clear();
  }
}

int AudioDataHandler::read_exact_bytes(int fd, u8Vec_t &recvBuffer,
                                       size_t exact_amount, size_t offset) {
  size_t total_read = 0;

  while (total_read < exact_amount) {
    int bytes = recv(fd, recvBuffer.data() + offset + total_read,
                     exact_amount - total_read, 0);

    if (bytes > 0) {
      total_read += bytes;
    } else if (bytes == 0) {
      return 0;
    } else {
      return -1;
    }
  }
  return 1;
}

uint32_t AudioDataHandler::extract_size_from_header(const u8Vec_t &header) {
  if (header.size() < 4)
    return 0;

  uint32_t payload_size = (static_cast<uint32_t>(header[0]) << 24) |
                          (static_cast<uint32_t>(header[1]) << 16) |
                          (static_cast<uint32_t>(header[2]) << 8) |
                          static_cast<uint32_t>(header[3]);

  return payload_size;
}

void AudioDataHandler::handle_udp_data(const char *data, size_t length,
                                       sockaddr_storage) {
  process_rtp_packet(reinterpret_cast<const uint8_t *>(data), length);
}

void AudioDataHandler::set_resend_requester(ResendRequester f) {
  std::lock_guard<std::mutex> lock(packetMutex_);
  requestResend_ = std::move(f);
}

// Gaps bigger than this are a jump (seek/flush), not packet loss.
constexpr int16_t kMaxResendGap = 64;

void AudioDataHandler::process_rtp_packet(const uint8_t *p, size_t length) {
  if (correctContext_ < 0 || length < 38 || length > BUFFER_SIZE)
    return;

  uint16_t sequence = uint16_t(p[2] << 8 | p[3]);
  uint32_t timestamp = uint32_t(p[4]) << 24 | uint32_t(p[5]) << 16 |
                       uint32_t(p[6]) << 8 | uint32_t(p[7]);

  std::optional<std::pair<uint16_t, uint16_t>> missing;
  ResendRequester requester;
  {
    std::lock_guard<std::mutex> lock(packetMutex_);

    // Gap detection. Resent packets are older than expectedSeq_ (diff < 0)
    // and never trigger a new request.
    if (!expectedSeq_) {
      expectedSeq_ = uint16_t(sequence + 1);
    } else {
      int16_t diff = int16_t(sequence - *expectedSeq_);
      if (diff > 0 && diff <= kMaxResendGap)
        missing = {*expectedSeq_, uint16_t(diff)};
      // Move on for normal and newer packets, and for big backwards jumps
      // (new sequence after a flush). Small negative diff = a resend.
      if (diff >= 0 || diff < -kMaxResendGap)
        expectedSeq_ = uint16_t(sequence + 1);
    }
    requester = requestResend_;

    std::memcpy(tag_.data(), p + length - 24, 16);
    std::memcpy(nonce.data() + 4, p + length - 8, 8);

    int audioSize = length - 36;
    cipher_->decrypt(result, p + 12, audioSize, p + 4, 8, nonce,
                     p + length - 24);
    if (!result.success) {
      std::cerr << "Did not decrypt properly" << std::endl;
      return;
    }

    pcm = std::vector<int16_t>();
    if (audioDecoder_->play_audio(result.plaintext.data(), result.size, pcm) <
        0)
      return;

    audioPlayer_->push_frame(AudioFrame(sequence, timestamp, std::move(pcm)),
                             false, cancel_);
    result.plaintext.clear();
  }

  // Outside the lock: sending must never wait on packet processing.
  if (missing && requester)
    requester(missing->first, missing->second);
}

int get_key(StreamSlotArray streams, size_t key) {
  for (size_t i = 0; i < streams.size(); i++) {
    if (streams[i].active && streams[i].streamID == key) {
      return i;
    }
  }
  return -1;
}

int available_stream(StreamSlotArray streams) {
  for (size_t i = 0; i < streams.size(); i++) {
    if (!streams[i].active) {
      return i;
    }
  }

  return -1;
}

uint64_t AudioDataHandler::get_port() {
  switch (protocol_) {
  case (Protocol::TCP):
    return tcpListener_->get_port();
    break;
  case (Protocol::UDP):
    return udpListener_->get_port();
    break;
  default:
    return 0;
  }
}

std::shared_ptr<AudioDataHandler>
create_audio_handler(const std::shared_ptr<AudioPlayer> &audioPlayer,
                     uint64_t format, u8Vec_t shk, Protocol protocol) {
  return std::make_shared<AudioDataHandler>(audioPlayer, format, shk, protocol);
}
