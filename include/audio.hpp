#pragma once

#include "ptp.hpp"

#include <condition_variable>
#include <map>

struct AVCodecContext;
struct AVPacket;
struct AVFrame;
struct _snd_pcm;

class Decoder {
public:
  explicit Decoder(uint64_t format);
  ~Decoder();
  bool ok() const { return ctx_ != nullptr; }
  bool decode(ByteView in, std::vector<int16_t> &pcm);

private:
  AVCodecContext *ctx_ = nullptr;
  AVPacket *packet_ = nullptr;
  AVFrame *frame_ = nullptr;
};

struct AudioOutput {
  std::string id, name;
};

std::vector<AudioOutput> audio_outputs();

struct AudioFrame {
  uint16_t seq;
  uint32_t rtp;
  std::vector<int16_t> pcm;
};

class Player {
public:
  Player(const PtpClock &clock, std::string output, int volume);
  ~Player();

  void push(AudioFrame frame, bool block, const std::atomic<bool> &cancel);
  bool should_drop(uint16_t seq);
  void flush(uint16_t untilSeq);
  void reset();
  void pause();
  void resume();
  void wake();
  void set_anchor(uint32_t rtp, int64_t masterNs);
  void set_output(std::string output);
  void set_volume(int volume);
  void set_airplay_volume(float db);
  float airplay_volume() const { return airplayDb_; }
  bool output_ok() const { return outputOk_; }
  bool playing() const;

private:
  enum class Gap { Wait, Conceal, Resync };
  struct Anchor {
    uint32_t rtp;
    int64_t masterNs;
  };

  static constexpr size_t kCapacity = 1000;
  static constexpr int16_t kMaxConcealGap = 64;
  static constexpr int64_t kGapDeadline = 20'000'000;
  static constexpr int kRate = 44100;

  const PtpClock &clock_;
  std::mutex mutex_;
  std::condition_variable space_, data_;
  std::map<uint16_t, AudioFrame> buffer_;
  std::optional<Anchor> anchor_;
  std::vector<int16_t> chunk_;
  std::atomic<int32_t> dropUntil_{-1};
  uint32_t generation_ = 0, played_ = 0;
  uint16_t next_ = 0;
  bool running_ = true, paused_ = false, synced_ = false;
  std::string output_, failed_;
  bool reopen_ = false;
  std::atomic<int> volume_;
  std::atomic<float> airplayDb_{0};
  std::atomic<bool> outputOk_{false};
  std::atomic<int64_t> lastWrite_{0};
  _snd_pcm *pcm_ = nullptr;
  std::thread thread_;

  void loop();
  bool open_device(const std::string &name);
  float gain() const;
  void write_chunk();
  bool gate();
  Gap gap();
  std::optional<int64_t> due(uint32_t rtp) const;
  int64_t heard_at() const;
  void clear();
};
