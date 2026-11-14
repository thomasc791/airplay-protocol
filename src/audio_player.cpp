#include "audio_player.hpp"
#include "audio_decoder.hpp"
#include "utils.hpp"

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

      dataCV_.wait(lock, [this] {
        return (!jitterBuffer_.empty() && (!paused_ || !synced_)) || !running_;
      });

      if (!running_) {
        break;
      }

      auto it = jitterBuffer_.find(liveSequence_);
      if (it == jitterBuffer_.end() && (paused_ || !synced_)) {
        continue;
      }

      hardwareChunk_ = std::move(it->second.pcm);
      jitterBuffer_.erase(it);

      liveSequence_ += 1;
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
