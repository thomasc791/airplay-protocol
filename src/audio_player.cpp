#include "audio_player.hpp"
#include "audio_decoder.hpp"
#include "utils.hpp"

#include <algorithm>
#include <alsa/asoundlib.h>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <vector>

constexpr std::string tag = "AudioPlayer";

AudioPlayer::AudioPlayer() {
  running_ = true;
  playbackThread_ = std::thread([this]() { this->playback_loop(); });
}

void AudioPlayer::stop() {
  {
    std::lock_guard<std::mutex> lock(jitterMutex_);
    running_ = false;
  }
  spaceCV_.notify_all();
  dataCV_.notify_all();
}

AudioPlayer::~AudioPlayer() {
  stop();

  if (playbackThread_.joinable()) {
    playbackThread_.join();
  }
  log_event(tag, "Deleted handler.");
}

int AudioPlayer::prepare() {
  int err =
      snd_pcm_open(&pcm_handle_, "plughw:0,0", SND_PCM_STREAM_PLAYBACK, 0);
  if (err < 0) {
    std::cerr << "ALSA Error: Could not open audio device: "
              << snd_strerror(err) << std::endl;
    return err;
  }

  switch (audioFormat_) {
  case AAC_LC_44100_2:
    break;
  case AAC_LC_48000_2:
    break;
  case ALAC_44100_2:
    break;
  case ALAC_48000_2:
    break;
  }
  snd_pcm_set_params(pcm_handle_, SND_PCM_FORMAT_S16_LE,
                     SND_PCM_ACCESS_RW_INTERLEAVED, 2, 44100, 1, 500000);

  snd_mixer_open(&mixer_, 0);
  snd_mixer_attach(mixer_, "hw:0");
  snd_mixer_selem_register(mixer_, nullptr, nullptr);
  snd_mixer_load(mixer_);

  return err;
}

void AudioPlayer::push_frame(AudioFrame frame, bool block,
                             std::atomic<bool> &cancel) {
  {
    std::unique_lock<std::mutex> lock(jitterMutex_);

    if (block) {
      spaceCV_.wait(lock, [&] {
        return jitterBuffer_.size() < jitterBufferSize_ || !running_ || cancel;
      });
      if (!running_ || cancel) {
        return;
      }
    } else if (jitterBuffer_.size() >= jitterBufferSize_) {
      return;
    }

    auto seq = frame.sequence;
    jitterBuffer_.emplace(seq, std::move(frame));
  }

  dataCV_.notify_one();
}

void AudioPlayer::playback_loop() {
  if (prepare() < 0) {
    stop();
    return;
  }

  while (running_) {
    uint32_t gen;
    {
      std::unique_lock<std::mutex> lock(jitterMutex_);

      dataCV_.wait_for(lock, std::chrono::milliseconds(20), [this] {
        return (!jitterBuffer_.empty() && !paused_) || !running_;
      });

      if (!running_) {
        break;
      }
      if (paused_ || jitterBuffer_.empty()) {
        continue;
      }

      if (!synced_) {
        if (!start_gate()) {
          // Nothing playable yet. Sleep briefly instead of spinning.
          dataCV_.wait_for(lock, std::chrono::milliseconds(5),
                           [this] { return !running_.load(); });
          continue;
        }
      } else {
        auto it = jitterBuffer_.find(liveSequence_);
        if (it != jitterBuffer_.end()) {
          hardwareChunk_ = std::move(it->second.pcm);
          jitterBuffer_.erase(it);
          liveSequence_ += 1;
        } else {
          switch (handle_gap()) {
          case GapAction::Wait: // the resend may still arrive in time
            dataCV_.wait_for(lock, std::chrono::milliseconds(2),
                             [this] { return !running_.load(); });
            continue;
          case GapAction::Resync:
            synced_ = false;
            continue;
          case GapAction::Conceal: // hardwareChunk_ now holds silence
            break;
          }
        }
      }
      gen = flushGen_.load();
    }

    spaceCV_.notify_one();

    if (gen != seenGen_) {
      snd_pcm_drop(pcm_handle_);
      snd_pcm_prepare(pcm_handle_);
      seenGen_ = gen;
      hardwareChunk_.clear();
    }
    play();
  }
  if (pcm_handle_) {
    snd_pcm_drop(pcm_handle_);
    snd_pcm_close(pcm_handle_);
  }
}

void AudioPlayer::pause() {
  std::lock_guard<std::mutex> lock(jitterMutex_);
  paused_ = true;

  spaceCV_.notify_all();
  dataCV_.notify_all();
}

void AudioPlayer::resume() {
  std::lock_guard<std::mutex> lock(jitterMutex_);
  paused_ = false;

  dataCV_.notify_all();
}

void AudioPlayer::set_anchor(uint32_t rtpTime, int64_t masterNs) {
  {
    std::lock_guard<std::mutex> lock(jitterMutex_);
    // Does the new anchor describe the same timeline as the old one? Then
    // just update it. Realtime streams resend the anchor every second, and
    // re-gating each time would glitch every second.
    bool consistent = false;
    if (anchor_) {
      int64_t frames = int32_t(rtpTime - anchor_->rtpTime);
      int64_t predicted =
          anchor_->masterNs + frames * 1'000'000'000LL / sampleRate_;
      consistent = std::abs(masterNs - predicted) < 1'000'000; // 1 ms
    }
    anchor_ = Anchor{rtpTime, masterNs};
    if (!consistent)
      synced_ = false; // new timeline (start, resume, seek): realign
  }
  dataCV_.notify_all();
}

std::optional<int64_t> AudioPlayer::due_local_ns(uint32_t ts) {
  if (!anchor_ || !clock_)
    return std::nullopt;
  auto anchorLocal = clock_->master_to_local_ns(anchor_->masterNs);
  if (!anchorLocal)
    return std::nullopt;
  int64_t frames = int32_t(ts - anchor_->rtpTime);
  return *anchorLocal + frames * 1'000'000'000LL / sampleRate_;
}

int64_t AudioPlayer::heard_at_local_ns() {
  snd_pcm_sframes_t queued = 0;
  if (snd_pcm_delay(pcm_handle_, &queued) < 0 || queued < 0)
    queued = 0;
  return ptp_local_now_ns() + int64_t(queued) * 1'000'000'000LL / sampleRate_;
}

// Called with jitterMutex_ held. Returns true once hardwareChunk_ holds the
// first frame to play, positioned so it is heard at its due time.
bool AudioPlayer::start_gate() {
  if (!anchor_)
    return false;

  while (!jitterBuffer_.empty()) {
    auto it = std::min_element(
        jitterBuffer_.begin(), jitterBuffer_.end(), [&](auto &a, auto &b) {
          return int32_t(a.second.timestamp - anchor_->rtpTime) <
                 int32_t(b.second.timestamp - anchor_->rtpTime);
        });

    auto due = due_local_ns(it->second.timestamp);
    if (!due)
      return false; // PTP not locked yet

    int64_t lead = *due - heard_at_local_ns();
    int64_t leadFrames = lead * sampleRate_ / 1'000'000'000LL;
    int64_t frames = it->second.pcm.size() / 2;

    if (leadFrames <= -frames) {
      jitterBuffer_.erase(it);
      continue;
    }
    if (lead > 200'000'000LL)
      return false; // more than 200 ms early: look again later

    hardwareChunk_ = std::move(it->second.pcm);
    liveSequence_ = it->first + 1;
    jitterBuffer_.erase(it);

    if (leadFrames < 0)
      hardwareChunk_.erase(hardwareChunk_.begin(),
                           hardwareChunk_.begin() + (-leadFrames) * 2);
    else
      hardwareChunk_.insert(hardwareChunk_.begin(), leadFrames * 2, 0);

    log_event(tag, "Synced, start lead " + std::to_string(lead / 1000) + " us");
    synced_ = true;
    return true;
  }
  return false;
}

// liveSequence_ is missing from the buffer. Called with jitterMutex_ held.
// Wait if it can still arrive (realtime resend), play silence in its place if
// it's too late, and realign through the gate if this isn't a small gap.
AudioPlayer::GapAction AudioPlayer::handle_gap() {
  // Find the next packet after the gap, and drop anything older than
  // liveSequence_ (a resend that arrived after we already gave up on it).
  auto next = jitterBuffer_.end();
  int16_t gap = 0;
  for (auto it = jitterBuffer_.begin(); it != jitterBuffer_.end();) {
    int16_t d = int16_t(it->first - liveSequence_);
    if (d < 0) {
      it = jitterBuffer_.erase(it);
      continue;
    }
    if (next == jitterBuffer_.end() || d < gap) {
      next = it;
      gap = d;
    }
    ++it;
  }

  if (next == jitterBuffer_.end() || gap > kMaxConcealGap)
    return GapAction::Resync; // underrun or a jump (seek/flush)

  // When the missing packet should be heard: the next packet's due time,
  // moved back by `gap` packets of the same length.
  int64_t frames = next->second.pcm.size() / 2;
  auto due = due_local_ns(uint32_t(next->second.timestamp - gap * frames));
  if (!due)
    return GapAction::Resync;

  if (*due - heard_at_local_ns() > kGapDeadlineNs)
    return GapAction::Wait;

  log_event(tag, "Packet " + std::to_string(liveSequence_) +
                     " missing, playing silence");
  hardwareChunk_.assign(frames * 2, 0);
  liveSequence_ += 1;
  return GapAction::Conceal;
}

void AudioPlayer::flush(uint16_t untilSeq) {
  {
    std::lock_guard<std::mutex> lock(jitterMutex_);
    dropUntilSeq_ = untilSeq;
    drain_jitterbuffer();
    synced_ = false;
  }

  liveSequence_ = 0;

  spaceCV_.notify_all();
  dataCV_.notify_all();
}

void AudioPlayer::reset() {
  {
    std::lock_guard<std::mutex> lock(jitterMutex_);
    dropUntilSeq_ = -1;
    synced_ = false;
    paused_ = false;
    anchor_.reset();
    drain_jitterbuffer();
  }
  spaceCV_.notify_all();
  dataCV_.notify_all();
}

void AudioPlayer::drain_jitterbuffer() {
  for (auto it = jitterBuffer_.begin(); it != jitterBuffer_.end();) {
    auto buffer = std::move(it->second);
    it = jitterBuffer_.erase(it);
  }

  flushGen_++;
}

bool AudioPlayer::should_drop(uint16_t seq) {
  int32_t until = dropUntilSeq_.load();
  if (until < 0) {
    return false;
  }
  if (int16_t(seq - uint16_t(until)) <= 0) {
    return true;
  }
  dropUntilSeq_ = -1;
  return false;
}

void AudioPlayer::wake_waiters() {
  std::lock_guard<std::mutex> lock(jitterMutex_);
  spaceCV_.notify_all();
}

void AudioPlayer::play() {
  snd_pcm_sframes_t left = hardwareChunk_.size() / 2;
  int16_t offset = 0;

  while (left > 0 && running_) {
    snd_pcm_sframes_t n =
        snd_pcm_writei(pcm_handle_, hardwareChunk_.data() + offset, left);

    if (n < 0) {
      if (snd_pcm_recover(pcm_handle_, n, 1) < 0) {
        std::cerr << "ALSA unrecoverable: " << snd_strerror(n) << std::endl;
        return;
      }
      continue;
    }
    offset += n * 2;
    left -= n;
  }
}

std::shared_ptr<AudioPlayer> create_audio_player() {
  return std::make_shared<AudioPlayer>();
}
