#include "stream.hpp"

namespace {

constexpr int16_t kMaxResendGap = 64;
constexpr uint32_t kRealtimeLatencyFix = 11025;

}

AudioStream::AudioStream(Type type, uint64_t format, ByteView key, Player &player)
    : type_(type), player_(player), decoder_(type == Remote ? 0 : format), cipher_(key),
      control_(std::make_unique<UdpServer>([this](ByteView p, auto &from) { on_control(p, from); })) {
  if (type_ == Buffered)
    tcp_ = std::make_unique<TcpServer>([this](int fd) { on_buffered(fd); });
  else if (type_ == Realtime)
    udp_ = std::make_unique<UdpServer>([this](ByteView p, auto &) { on_packet(p, true); });
}

AudioStream::~AudioStream() {
  cancel_ = true;
  player_.wake();
}

void AudioStream::on_packet(ByteView p, bool realtime) {
  if (p.size() < 36 || !decoder_.ok())
    return;
  uint16_t seq = be16(&p[2]);
  uint32_t rtp = be32(&p[4]);
  if (player_.should_drop(seq))
    return;

  std::optional<std::pair<uint16_t, uint16_t>> missing;
  {
    std::lock_guard lock(mutex_);
    if (realtime) {
      int16_t diff = expected_ ? int16_t(seq - *expected_) : 0;
      if (diff > 0 && diff <= kMaxResendGap)
        missing = std::pair(*expected_, uint16_t(diff));
      if (!expected_ || diff >= 0 || diff < -kMaxResendGap)
        expected_ = uint16_t(seq + 1);
    }
    size_t n = p.size() - 36;
    plain_.resize(n);
    Nonce iv{};
    std::copy_n(p.end() - 8, 8, iv.begin() + 4);
    AudioFrame frame{seq, rtp, {}};
    if (!cipher_.open(iv, p.subspan(4, 8), p.subspan(12, n), &p[12 + n], plain_.data()) ||
        !decoder_.decode(plain_, frame.pcm) || frame.pcm.empty())
      return;
    player_.push(std::move(frame), !realtime, cancel_);
  }
  if (missing)
    request_resend(missing->first, missing->second);
}

void AudioStream::on_buffered(int fd) {
  Bytes buf(65536);
  while (!cancel_ && recv_exact(fd, buf.data(), 2)) {
    size_t n = be16(buf.data());
    if (n < 38 || !recv_exact(fd, buf.data() + 2, n - 2))
      break;
    on_packet(ByteView(buf.data() + 2, n - 2), false);
  }
}

void AudioStream::on_control(ByteView p, const sockaddr_storage &from) {
  if (p.size() < 28 || type_ != Realtime)
    return;
  if (p[1] == 0xD7) {
    {
      std::lock_guard lock(mutex_);
      sender_ = from;
    }
    player_.set_anchor(be32(&p[4]) - kRealtimeLatencyFix, int64_t(be64(&p[8])));
  } else if (p[1] == 0xD6) {
    on_packet(p.subspan(4), true);
  }
}

void AudioStream::request_resend(uint16_t first, uint16_t count) {
  sockaddr_storage to;
  {
    std::lock_guard lock(mutex_);
    if (!sender_)
      return;
    to = *sender_;
  }
  uint8_t req[8] = {0x80, 0xD5, 0x00, 0x01};
  put_be(req + 4, first, 2);
  put_be(req + 6, count, 2);
  control_->send_to(req, to);
  DLOG("Stream", "Resend requested: %u packet(s) from %u", unsigned(count), unsigned(first));
}
