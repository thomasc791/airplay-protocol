#pragma once

#include "crypto.hpp"

class HapChannel {
public:
  explicit HapChannel(ByteView shared)
      : rx_(hkdf(shared, "Control-Salt", "Control-Write-Encryption-Key")),
        tx_(hkdf(shared, "Control-Salt", "Control-Read-Encryption-Key")) {}

  bool open(ByteView in, Bytes &plain) {
    pending_.insert(pending_.end(), in.begin(), in.end());
    size_t at = 0;
    while (pending_.size() - at >= 2) {
      size_t n = pending_[at] | pending_[at + 1] << 8;
      if (pending_.size() - at < n + 18)
        break;
      size_t old = plain.size();
      plain.resize(old + n);
      const uint8_t *frame = pending_.data() + at;
      if (!rx_.open(nonce(rxCount_++), ByteView(frame, 2), ByteView(frame + 2, n), frame + 2 + n, plain.data() + old))
        return false;
      at += n + 18;
    }
    pending_.erase(pending_.begin(), pending_.begin() + at);
    return true;
  }

  Bytes seal(ByteView plain) {
    Bytes out;
    do {
      size_t n = std::min<size_t>(plain.size(), 1024), at = out.size();
      out.resize(at + n + 18);
      out[at] = uint8_t(n);
      out[at + 1] = uint8_t(n >> 8);
      tx_.seal(nonce(txCount_++), ByteView(out.data() + at, 2), plain.first(n), out.data() + at + 2);
      plain = plain.subspan(n);
    } while (!plain.empty());
    return out;
  }

private:
  ChaCha rx_, tx_;
  uint64_t rxCount_ = 0, txCount_ = 0;
  Bytes pending_;
};
