#pragma once

#include "util.hpp"

#include <array>
#include <memory>
#include <mutex>

using Nonce = std::array<uint8_t, 12>;

Nonce nonce(std::string_view label);
Nonce nonce(uint64_t counter);
Bytes random_bytes(size_t n);
Bytes sha512(std::initializer_list<ByteView> parts);
Bytes hkdf(ByteView key, std::string_view salt, std::string_view info);
bool ed25519_verify(ByteView pub, ByteView msg, ByteView sig);

class ChaCha {
public:
  explicit ChaCha(ByteView key);
  ~ChaCha();
  ChaCha(const ChaCha &) = delete;
  ChaCha &operator=(const ChaCha &) = delete;

  bool open(const Nonce &n, ByteView aad, ByteView cipher, const uint8_t *tag, uint8_t *out);
  void seal(const Nonce &n, ByteView aad, ByteView plain, uint8_t *out);
  std::optional<Bytes> open(const Nonce &n, ByteView sealed);
  Bytes seal(const Nonce &n, ByteView plain);

private:
  std::array<uint8_t, 32> key_{};
  struct evp_cipher_ctx_st *ctx_;
};

class X25519 {
public:
  X25519();
  ~X25519();
  const Bytes &pub() const { return pub_; }
  std::optional<Bytes> shared(ByteView peer) const;

private:
  struct evp_pkey_st *key_;
  Bytes pub_;
};

class Identity {
public:
  explicit Identity(const std::filesystem::path &dir);
  ~Identity();
  const Bytes &pub() const { return pub_; }
  Bytes sign(ByteView msg) const;

private:
  struct evp_pkey_st *key_ = nullptr;
  Bytes pub_;
};

class PairingStore {
public:
  explicit PairingStore(std::filesystem::path file);
  void add(const Bytes &id, const Bytes &ltpk);
  std::optional<Bytes> find(const Bytes &id) const;

private:
  std::filesystem::path file_;
  mutable std::mutex mutex_;
  std::vector<std::pair<Bytes, Bytes>> pairs_;
};
