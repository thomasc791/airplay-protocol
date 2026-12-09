#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include <alsa/asoundlib.h>
#include <optional>
#include "ptp_timing.hpp"

struct AudioFrame {
  uint16_t sequence;
  uint32_t timestamp;
  std::vector<int16_t> pcm;
};

class AudioPlayer {
public:
  AudioPlayer();
  ~AudioPlayer();

  void stop();

  void flush(uint16_t untilSeq);
  void reset();
  void pause();
  void resume();
  void wake_waiters();

  void set_latency_max(uint32_t latencyMax) { latencyMax_ = latencyMax; }
  void set_flush(uint16_t untilSeq) { dropUntilSeq_ = untilSeq; }
  bool should_drop(uint16_t seq);
  void push_frame(AudioFrame frame, bool block, std::atomic<bool> &cancel);
  void set_clock(std::shared_ptr<PTPContext> ctx) { clock_ = std::move(ctx); }
  void set_anchor(uint32_t rtpTime, int64_t masterNs);

private:
  std::map<uint16_t, AudioFrame> jitterBuffer_;

  std::mutex jitterMutex_;
  std::condition_variable spaceCV_;
  std::condition_variable dataCV_;

  std::atomic<bool> running_{false};
  std::atomic<bool> paused_{false};
  std::atomic<bool> synced_{false};

  std::atomic<int32_t> dropUntilSeq_{-1};
  std::atomic<uint32_t> flushGen_{0};
  uint32_t seenGen_{0};
  std::vector<int16_t> hardwareChunk_;

  snd_pcm_t *pcm_handle_ = nullptr;
  snd_mixer_t *mixer_;

  uint16_t jitterBufferSize_ = 1000;
  uint32_t latencyMax_ = 1000;
  uint64_t audioFormat_ = 0;
  uint16_t liveSequence_ = 0;

  struct Anchor { uint32_t rtpTime; int64_t masterNs; };
  std::shared_ptr<PTPContext> clock_;
  std::optional<Anchor> anchor_;
  uint32_t sampleRate_ = 44100;
  std::optional<int64_t> due_local_ns(uint32_t rtpTimestamp);
  int64_t heard_at_local_ns();
  bool start_gate();

  enum class GapAction { Wait, Conceal, Resync };
  GapAction handle_gap();
  // A gap of more packets than this is a jump, not loss: realign instead.
  static constexpr int16_t kMaxConcealGap = 64;
  // Stop waiting for a missing packet this long before it must be heard.
  static constexpr int64_t kGapDeadlineNs = 20'000'000; // 20 ms

  std::thread playbackThread_;

  int prepare();
  void playback_loop();
  void play();

  void drain_jitterbuffer();
};

std::shared_ptr<AudioPlayer> create_audio_player();
