#pragma once

#include "audio.hpp"
#include "crypto.hpp"

class AudioStream {
public:
  enum Type : uint8_t { Realtime = 96, Buffered = 103, Remote = 130 };

  AudioStream(Type type, uint64_t format, ByteView key, Player &player);
  ~AudioStream();

  Type type() const { return type_; }
  uint16_t data_port() const { return tcp_ ? tcp_->port() : udp_ ? udp_->port() : 0; }
  uint16_t control_port() const { return control_ ? control_->port() : 0; }

private:
  const Type type_;
  Player &player_;
  std::atomic<bool> cancel_{false};
  std::mutex mutex_;
  Decoder decoder_;
  ChaCha cipher_;
  Bytes plain_;
  std::optional<uint16_t> expected_;
  std::optional<sockaddr_storage> sender_;
  std::unique_ptr<UdpServer> control_;
  std::unique_ptr<TcpServer> tcp_;
  std::unique_ptr<UdpServer> udp_;

  void on_packet(ByteView rtp, bool realtime);
  void on_buffered(int fd);
  void on_control(ByteView pkt, const sockaddr_storage &from);
  void request_resend(uint16_t first, uint16_t count);
};
