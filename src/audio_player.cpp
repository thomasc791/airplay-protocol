#include "audio_player.hpp"
#include "audio_decoder.hpp"
#include "utils.hpp"

#include <algorithm>
#include <alsa/asoundlib.h>
#include <atomic>
#include <cstdint>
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
    if (seq % 100 == 0) {
      auto due = due_local_ns(frame.timestamp);
      if (due)
        std::cerr << "due in " << (*due - ptp_local_now_ns()) / 1'000'000
                  << " ms" << std::endl;
    }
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
      if (!running_)
        break;
      if (paused_ || jitterBuffer_.empty())
        continue;

      if (!synced_) {
        if (!start_gate()) {
          dataCV_.wait_for(lock, std::chrono::milliseconds(5),
                           [this] { return !running_.load(); });
          continue;
        }
      } else {
        auto it = jitterBuffer_.find(liveSequence_);
        if (it == jitterBuffer_.end()) {
          synced_ = false;
          continue;
        }
        hardwareChunk_ = std::move(it->second.pcm);
        jitterBuffer_.erase(it);
        liveSequence_ += 1;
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
    bool consistent = false;
    if (anchor_) {
      int64_t frames = int32_t(rtpTime - anchor_->rtpTime);
      int64_t predicted =
          anchor_->masterNs + frames * 1'000'000'000LL / sampleRate_;
      consistent = std::abs(masterNs - predicted) < 1'000'000; // 1 ms
    }
    anchor_ = Anchor{rtpTime, masterNs};
    if (!consistent)
      synced_ = false;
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

bool AudioPlayer::start_gate() {
  static int droppedLate = 0;
  static int64_t lastReport = 0, lastLead = 0;
  static const char *lastReason = "";
  if (int64_t now = ptp_local_now_ns(); now - lastReport > 1'000'000'000LL) {
    log_event(tag, std::string("gate: ") + lastReason + ", buffer " +
                       std::to_string(jitterBuffer_.size()) +
                       ", dropped late " + std::to_string(droppedLate) +
                       ", last lead " + std::to_string(lastLead / 1'000'000) +
                       " ms");
    lastReport = now;
  }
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
      return false;

    int64_t lead = *due - heard_at_local_ns();
    int64_t leadFrames = lead * sampleRate_ / 1'000'000'000LL;
    int64_t frames = it->second.pcm.size() / 2;

    if (leadFrames <= -frames) {
      jitterBuffer_.erase(it);
      continue;
    }
    if (lead > 200'000'000LL)
      return false;

    hardwareChunk_ = std::move(it->second.pcm);
    liveSequence_ = it->first + 1;
    jitterBuffer_.erase(it);

    if (leadFrames < 0) {
      hardwareChunk_.erase(hardwareChunk_.begin(),
                           hardwareChunk_.begin() + (-leadFrames) * 2);
    } else {
      hardwareChunk_.insert(hardwareChunk_.begin(), leadFrames * 2, 0);
    }

    log_event(tag, "Synced, start lead " + std::to_string(lead / 1000) + " us");
    synced_ = true;
    return true;
  }
  return false;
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
  size_t offset = 0;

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
