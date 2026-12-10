#include "crypto.hpp"

#include <cstring>
#include <openssl/evp.h>
#include <openssl/kdf.h>
#include <openssl/rand.h>

Nonce nonce(std::string_view label) {
  Nonce n{};
  std::memcpy(n.data() + 4, label.data(), std::min<size_t>(label.size(), 8));
  return n;
}

Nonce nonce(uint64_t counter) {
  Nonce n{};
  for (int i = 0; i < 8; i++)
    n[4 + i] = uint8_t(counter >> (8 * i));
  return n;
}

Bytes random_bytes(size_t n) {
  Bytes b(n);
  RAND_bytes(b.data(), int(n));
  return b;
}

Bytes sha512(std::initializer_list<ByteView> parts) {
  Bytes out(64);
  EVP_MD_CTX *ctx = EVP_MD_CTX_new();
  EVP_DigestInit_ex(ctx, EVP_sha512(), nullptr);
  for (auto p : parts)
    EVP_DigestUpdate(ctx, p.data(), p.size());
  EVP_DigestFinal_ex(ctx, out.data(), nullptr);
  EVP_MD_CTX_free(ctx);
  return out;
}

Bytes hkdf(ByteView key, std::string_view salt, std::string_view info) {
  Bytes out(32);
  size_t len = out.size();
  EVP_PKEY_CTX *ctx = EVP_PKEY_CTX_new_id(EVP_PKEY_HKDF, nullptr);
  bool ok = ctx && EVP_PKEY_derive_init(ctx) > 0 && EVP_PKEY_CTX_set_hkdf_md(ctx, EVP_sha512()) > 0 &&
            EVP_PKEY_CTX_set1_hkdf_salt(ctx, reinterpret_cast<const uint8_t *>(salt.data()), int(salt.size())) > 0 &&
            EVP_PKEY_CTX_set1_hkdf_key(ctx, key.data(), int(key.size())) > 0 &&
            EVP_PKEY_CTX_add1_hkdf_info(ctx, reinterpret_cast<const uint8_t *>(info.data()), int(info.size())) > 0 &&
            EVP_PKEY_derive(ctx, out.data(), &len) > 0;
  EVP_PKEY_CTX_free(ctx);
  return ok ? out : Bytes{};
}

bool ed25519_verify(ByteView pub, ByteView msg, ByteView sig) {
  EVP_PKEY *key = EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519, nullptr, pub.data(), pub.size());
  EVP_MD_CTX *ctx = EVP_MD_CTX_new();
  bool ok = key && sig.size() == 64 && EVP_DigestVerifyInit(ctx, nullptr, nullptr, nullptr, key) == 1 &&
            EVP_DigestVerify(ctx, sig.data(), sig.size(), msg.data(), msg.size()) == 1;
  EVP_MD_CTX_free(ctx);
  EVP_PKEY_free(key);
  return ok;
}

ChaCha::ChaCha(ByteView key) : ctx_(EVP_CIPHER_CTX_new()) {
  std::memcpy(key_.data(), key.data(), std::min(key.size(), key_.size()));
}

ChaCha::~ChaCha() {
  EVP_CIPHER_CTX_free(ctx_);
  OPENSSL_cleanse(key_.data(), key_.size());
}

bool ChaCha::open(const Nonce &n, ByteView aad, ByteView cipher, const uint8_t *tag, uint8_t *out) {
  int len = 0;
  return EVP_DecryptInit_ex(ctx_, EVP_chacha20_poly1305(), nullptr, key_.data(), n.data()) == 1 &&
         (aad.empty() || EVP_DecryptUpdate(ctx_, nullptr, &len, aad.data(), int(aad.size())) == 1) &&
         EVP_DecryptUpdate(ctx_, out, &len, cipher.data(), int(cipher.size())) == 1 &&
         EVP_CIPHER_CTX_ctrl(ctx_, EVP_CTRL_AEAD_SET_TAG, 16, const_cast<uint8_t *>(tag)) == 1 &&
         EVP_DecryptFinal_ex(ctx_, out + len, &len) == 1;
}

void ChaCha::seal(const Nonce &n, ByteView aad, ByteView plain, uint8_t *out) {
  int len = 0;
  EVP_EncryptInit_ex(ctx_, EVP_chacha20_poly1305(), nullptr, key_.data(), n.data());
  if (!aad.empty())
    EVP_EncryptUpdate(ctx_, nullptr, &len, aad.data(), int(aad.size()));
  EVP_EncryptUpdate(ctx_, out, &len, plain.data(), int(plain.size()));
  EVP_EncryptFinal_ex(ctx_, out + len, &len);
  EVP_CIPHER_CTX_ctrl(ctx_, EVP_CTRL_AEAD_GET_TAG, 16, out + plain.size());
}

std::optional<Bytes> ChaCha::open(const Nonce &n, ByteView sealed) {
  if (sealed.size() < 16)
    return std::nullopt;
  Bytes out(sealed.size() - 16);
  if (!open(n, {}, sealed.first(out.size()), sealed.data() + out.size(), out.data()))
    return std::nullopt;
  return out;
}

Bytes ChaCha::seal(const Nonce &n, ByteView plain) {
  Bytes out(plain.size() + 16);
  seal(n, {}, plain, out.data());
  return out;
}

namespace {

EVP_PKEY *generate(int type) {
  EVP_PKEY *key = nullptr;
  EVP_PKEY_CTX *ctx = EVP_PKEY_CTX_new_id(type, nullptr);
  if (ctx && EVP_PKEY_keygen_init(ctx) > 0)
    EVP_PKEY_keygen(ctx, &key);
  EVP_PKEY_CTX_free(ctx);
  return key;
}

Bytes raw_key(EVP_PKEY *key, bool priv) {
  Bytes out(32);
  size_t len = out.size();
  if (!key || (priv ? EVP_PKEY_get_raw_private_key(key, out.data(), &len)
                    : EVP_PKEY_get_raw_public_key(key, out.data(), &len)) != 1)
    return {};
  return out;
}

}

X25519::X25519() : key_(generate(EVP_PKEY_X25519)), pub_(raw_key(key_, false)) {}

X25519::~X25519() { EVP_PKEY_free(key_); }

std::optional<Bytes> X25519::shared(ByteView peer) const {
  EVP_PKEY *other = EVP_PKEY_new_raw_public_key(EVP_PKEY_X25519, nullptr, peer.data(), peer.size());
  EVP_PKEY_CTX *ctx = EVP_PKEY_CTX_new(key_, nullptr);
  Bytes out(32);
  size_t len = out.size();
  bool ok = other && ctx && EVP_PKEY_derive_init(ctx) > 0 && EVP_PKEY_derive_set_peer(ctx, other) > 0 &&
            EVP_PKEY_derive(ctx, out.data(), &len) > 0;
  EVP_PKEY_CTX_free(ctx);
  EVP_PKEY_free(other);
  return ok ? std::optional(out) : std::nullopt;
}

Identity::Identity(const std::filesystem::path &dir) {
  auto privPath = dir / "identity.priv";
  if (auto hex = read_file(privPath)) {
    Bytes priv = from_hex(hex->substr(0, 64));
    if (priv.size() == 32)
      key_ = EVP_PKEY_new_raw_private_key(EVP_PKEY_ED25519, nullptr, priv.data(), priv.size());
    OPENSSL_cleanse(priv.data(), priv.size());
  }
  if (!key_) {
    LOG("Identity", "Generating a new long-term key pair");
    key_ = generate(EVP_PKEY_ED25519);
    Bytes priv = raw_key(key_, true);
    write_file(privPath, to_hex(priv), true);
    OPENSSL_cleanse(priv.data(), priv.size());
  }
  pub_ = raw_key(key_, false);
  write_file(dir / "identity.pub", to_hex(pub_));
}

Identity::~Identity() { EVP_PKEY_free(key_); }

Bytes Identity::sign(ByteView msg) const {
  Bytes sig(64);
  size_t len = sig.size();
  EVP_MD_CTX *ctx = EVP_MD_CTX_new();
  if (EVP_DigestSignInit(ctx, nullptr, nullptr, nullptr, key_) != 1 ||
      EVP_DigestSign(ctx, sig.data(), &len, msg.data(), msg.size()) != 1)
    sig.clear();
  EVP_MD_CTX_free(ctx);
  return sig;
}

PairingStore::PairingStore(std::filesystem::path file) : file_(std::move(file)) {
  auto text = read_file(file_).value_or("");
  for (size_t at = 0; at < text.size();) {
    size_t end = std::min(text.find('\n', at), text.size());
    std::string_view line(text.data() + at, end - at);
    if (size_t comma = line.find(','); comma != line.npos) {
      Bytes id = from_hex(line.substr(0, comma)), ltpk = from_hex(line.substr(comma + 1));
      if (!id.empty() && ltpk.size() == 32)
        pairs_.emplace_back(std::move(id), std::move(ltpk));
    }
    at = end + 1;
  }
}

void PairingStore::add(const Bytes &id, const Bytes &ltpk) {
  std::lock_guard lock(mutex_);
  std::erase_if(pairs_, [&](auto &p) { return p.first == id; });
  pairs_.emplace_back(id, ltpk);
  std::string text;
  for (auto &[i, k] : pairs_)
    text += to_hex(i) + ',' + to_hex(k) + '\n';
  write_file(file_, text);
}

std::optional<Bytes> PairingStore::find(const Bytes &id) const {
  std::lock_guard lock(mutex_);
  for (auto &[i, k] : pairs_)
    if (i == id)
      return k;
  return std::nullopt;
}
