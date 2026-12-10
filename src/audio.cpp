#include "audio.hpp"

#include <algorithm>
#include <alsa/asoundlib.h>
#include <cmath>
#include <cstring>

extern "C" {
#include <libavcodec/avcodec.h>
}

namespace {

constexpr uint64_t kAacLc44100 = 1ull << 22, kAacLc48000 = 1ull << 24, kAlac44100 = 1ull << 18, kAlac48000 = 1ull << 20;

constexpr uint8_t kAlacConfig[24] = {0, 0, 1, 0x60, 0, 16, 40, 10, 14, 2, 0,    255,
                                     0, 0, 0, 0,    0, 0,  0,  0,  0,  0, 0xac, 0x44};

template <class T> int16_t to_s16(T v) {
  if constexpr (std::is_same_v<T, int16_t>)
    return v;
  else if constexpr (std::is_same_v<T, int32_t>)
    return int16_t(v >> 16);
  else
    return int16_t(std::lrintf(std::clamp(v, -1.0f, 1.0f) * 32767.0f));
}

template <class T> void interleave(const AVFrame *f, std::vector<int16_t> &out) {
  int channels = f->ch_layout.nb_channels;
  if (channels < 1)
    return;
  bool planar = av_sample_fmt_is_planar(AVSampleFormat(f->format));
  size_t at = out.size();
  out.resize(at + size_t(f->nb_samples) * 2);
  for (int i = 0; i < f->nb_samples; i++)
    for (int c = 0; c < 2; c++) {
      int src = std::min(c, channels - 1);
      auto *base = reinterpret_cast<const T *>(f->extended_data[planar ? src : 0]);
      out[at++] = to_s16(base[planar ? i : i * channels + src]);
    }
}

}

Decoder::Decoder(uint64_t format) {
  bool aac = format == kAacLc44100 || format == kAacLc48000;
  bool alac = format == kAlac44100 || format == kAlac48000;
  int rate = format == kAacLc48000 || format == kAlac48000 ? 48000 : 44100;
  const AVCodec *codec = avcodec_find_decoder(aac ? AV_CODEC_ID_AAC : AV_CODEC_ID_ALAC);
  if ((!aac && !alac) || !codec) {
    if (format)
      LOG("Decoder", "Unsupported audio format %llu", (unsigned long long)format);
    return;
  }
  ctx_ = avcodec_alloc_context3(codec);
  ctx_->sample_rate = rate;
  av_channel_layout_default(&ctx_->ch_layout, 2);
  uint8_t aacConfig[2] = {uint8_t(rate == 48000 ? 0x11 : 0x12), uint8_t(rate == 48000 ? 0x90 : 0x10)};
  uint8_t alacConfig[36] = {0, 0, 0, 36, 'a', 'l', 'a', 'c', 0, 0, 0, 0};
  std::memcpy(alacConfig + 12, kAlacConfig, sizeof kAlacConfig);
  if (rate == 48000)
    alacConfig[34] = 0xbb, alacConfig[35] = 0x80;
  size_t size = aac ? sizeof aacConfig : sizeof alacConfig;
  ctx_->extradata = static_cast<uint8_t *>(av_mallocz(size + AV_INPUT_BUFFER_PADDING_SIZE));
  std::memcpy(ctx_->extradata, aac ? aacConfig : alacConfig, size);
  ctx_->extradata_size = int(size);
  packet_ = av_packet_alloc();
  frame_ = av_frame_alloc();
  if (avcodec_open2(ctx_, codec, nullptr) < 0) {
    LOG("Decoder", "Cannot open decoder");
    avcodec_free_context(&ctx_);
  }
}

Decoder::~Decoder() {
  av_frame_free(&frame_);
  av_packet_free(&packet_);
  avcodec_free_context(&ctx_);
}

bool Decoder::decode(ByteView in, std::vector<int16_t> &pcm) {
  packet_->data = const_cast<uint8_t *>(in.data());
  packet_->size = int(in.size());
  int ret = avcodec_send_packet(ctx_, packet_);
  packet_->data = nullptr;
  packet_->size = 0;
  while (ret >= 0 && (ret = avcodec_receive_frame(ctx_, frame_)) >= 0) {
    switch (av_get_packed_sample_fmt(AVSampleFormat(frame_->format))) {
    case AV_SAMPLE_FMT_S16: interleave<int16_t>(frame_, pcm); break;
    case AV_SAMPLE_FMT_S32: interleave<int32_t>(frame_, pcm); break;
    case AV_SAMPLE_FMT_FLT: interleave<float>(frame_, pcm); break;
    default: break;
    }
    av_frame_unref(frame_);
  }
  return ret == AVERROR(EAGAIN) || ret == AVERROR_EOF;
}

Player::Player(const PtpClock &clock) : clock_(clock), thread_(&Player::loop, this) {}

Player::~Player() {
  {
    std::lock_guard lock(mutex_);
    running_ = false;
  }
  space_.notify_all();
  data_.notify_all();
  thread_.join();
  if (pcm_)
    snd_pcm_close(pcm_);
}

bool Player::open_device() {
  const char *name = std::getenv("AIRPLAY_ALSA_DEVICE");
  if (!name)
    name = "plughw:0,0";
  if (snd_pcm_open(&pcm_, name, SND_PCM_STREAM_PLAYBACK, 0) < 0) {
    pcm_ = nullptr;
    return false;
  }
  if (snd_pcm_set_params(pcm_, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED, 2, kRate, 1, 500000) < 0) {
    snd_pcm_close(pcm_);
    pcm_ = nullptr;
    return false;
  }
  LOG("Player", "Opened ALSA device %s", name);
  return true;
}

void Player::push(AudioFrame frame, bool block, const std::atomic<bool> &cancel) {
  {
    std::unique_lock lock(mutex_);
    if (block)
      space_.wait(lock, [&] { return buffer_.size() < kCapacity || !running_ || cancel; });
    if (!running_ || cancel || buffer_.size() >= kCapacity)
      return;
    buffer_.insert_or_assign(frame.seq, std::move(frame));
  }
  data_.notify_one();
}

bool Player::should_drop(uint16_t seq) {
  int32_t until = dropUntil_;
  if (until < 0)
    return false;
  if (int16_t(seq - uint16_t(until)) <= 0)
    return true;
  dropUntil_ = -1;
  return false;
}

void Player::clear() {
  buffer_.clear();
  synced_ = false;
  generation_++;
}

void Player::flush(uint16_t untilSeq) {
  {
    std::lock_guard lock(mutex_);
    dropUntil_ = untilSeq;
    clear();
  }
  space_.notify_all();
  data_.notify_all();
}

void Player::reset() {
  {
    std::lock_guard lock(mutex_);
    dropUntil_ = -1;
    paused_ = false;
    anchor_.reset();
    clear();
  }
  space_.notify_all();
  data_.notify_all();
}

void Player::pause() {
  std::lock_guard lock(mutex_);
  paused_ = true;
}

void Player::resume() {
  {
    std::lock_guard lock(mutex_);
    paused_ = false;
  }
  data_.notify_all();
}

void Player::wake() {
  std::lock_guard lock(mutex_);
  space_.notify_all();
}

void Player::set_anchor(uint32_t rtp, int64_t masterNs) {
  {
    std::lock_guard lock(mutex_);
    bool same = false;
    if (anchor_) {
      int64_t predicted = anchor_->masterNs + int64_t(int32_t(rtp - anchor_->rtp)) * 1'000'000'000 / kRate;
      same = std::abs(masterNs - predicted) < 1'000'000;
    }
    anchor_ = Anchor{rtp, masterNs};
    if (!same)
      synced_ = false;
  }
  data_.notify_all();
}

std::optional<int64_t> Player::due(uint32_t rtp) const {
  if (!anchor_)
    return std::nullopt;
  auto local = clock_.to_local(anchor_->masterNs);
  if (!local)
    return std::nullopt;
  return *local + int64_t(int32_t(rtp - anchor_->rtp)) * 1'000'000'000 / kRate;
}

int64_t Player::heard_at() const {
  snd_pcm_sframes_t queued = 0;
  if (snd_pcm_delay(pcm_, &queued) < 0 || queued < 0)
    queued = 0;
  return now_ns() + int64_t(queued) * 1'000'000'000 / kRate;
}

bool Player::gate() {
  while (anchor_ && !buffer_.empty()) {
    auto it = std::min_element(buffer_.begin(), buffer_.end(), [&](auto &a, auto &b) {
      return int32_t(a.second.rtp - anchor_->rtp) < int32_t(b.second.rtp - anchor_->rtp);
    });
    auto when = due(it->second.rtp);
    if (!when)
      return false;
    int64_t lead = *when - heard_at();
    int64_t leadFrames = lead * kRate / 1'000'000'000;
    int64_t frames = int64_t(it->second.pcm.size() / 2);
    if (leadFrames <= -frames) {
      buffer_.erase(it);
      continue;
    }
    if (lead > 200'000'000)
      return false;
    chunk_ = std::move(it->second.pcm);
    next_ = uint16_t(it->first + 1);
    buffer_.erase(it);
    if (leadFrames < 0)
      chunk_.erase(chunk_.begin(), chunk_.begin() + (-leadFrames) * 2);
    else
      chunk_.insert(chunk_.begin(), size_t(leadFrames) * 2, 0);
    LOG("Player", "Synced, start lead %lld us", (long long)(lead / 1000));
    synced_ = true;
    return true;
  }
  return false;
}

Player::Gap Player::gap() {
  auto next = buffer_.end();
  int16_t distance = 0;
  for (auto it = buffer_.begin(); it != buffer_.end();) {
    int16_t d = int16_t(it->first - next_);
    if (d < 0) {
      it = buffer_.erase(it);
      continue;
    }
    if (next == buffer_.end() || d < distance)
      next = it, distance = d;
    ++it;
  }
  if (next == buffer_.end() || distance > kMaxConcealGap)
    return Gap::Resync;
  int64_t frames = int64_t(next->second.pcm.size() / 2);
  auto when = due(uint32_t(next->second.rtp - distance * frames));
  if (!when)
    return Gap::Resync;
  if (*when - heard_at() > kGapDeadline)
    return Gap::Wait;
  LOG("Player", "Packet %u missing, playing silence", unsigned(next_));
  chunk_.assign(size_t(frames) * 2, 0);
  next_++;
  return Gap::Conceal;
}

void Player::loop() {
  std::unique_lock lock(mutex_);
  while (running_) {
    if (!pcm_) {
      lock.unlock();
      bool opened = open_device();
      lock.lock();
      if (!opened) {
        data_.wait_for(lock, std::chrono::seconds(2), [this] { return !running_; });
        continue;
      }
    }
    data_.wait_for(lock, std::chrono::milliseconds(20), [this] { return (!buffer_.empty() && !paused_) || !running_; });
    if (!running_ || paused_ || buffer_.empty())
      continue;
    if (generation_ != played_) {
      snd_pcm_drop(pcm_);
      snd_pcm_prepare(pcm_);
      played_ = generation_;
    }
    if (!synced_) {
      if (!gate()) {
        data_.wait_for(lock, std::chrono::milliseconds(5), [this] { return !running_; });
        continue;
      }
    } else if (auto it = buffer_.find(next_); it != buffer_.end()) {
      chunk_ = std::move(it->second.pcm);
      buffer_.erase(it);
      next_++;
    } else {
      Gap g = gap();
      if (g == Gap::Wait) {
        data_.wait_for(lock, std::chrono::milliseconds(2), [this] { return !running_; });
        continue;
      }
      if (g == Gap::Resync) {
        synced_ = false;
        continue;
      }
    }
    lock.unlock();
    space_.notify_one();
    write_chunk();
    lock.lock();
  }
}

void Player::write_chunk() {
  size_t offset = 0, left = chunk_.size() / 2;
  while (left > 0) {
    snd_pcm_sframes_t n = snd_pcm_writei(pcm_, chunk_.data() + offset, left);
    if (n < 0) {
      if (snd_pcm_recover(pcm_, int(n), 1) < 0) {
        LOG("Player", "ALSA error: %s", snd_strerror(int(n)));
        return;
      }
      continue;
    }
    offset += size_t(n) * 2;
    left -= size_t(n);
  }
}
