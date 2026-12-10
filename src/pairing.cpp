#include "pairing.hpp"

#include "tlv8.hpp"

using namespace tlv;

namespace {

ByteView byte(uint8_t n) {
  static constexpr uint8_t values[] = {0, 1, 2, 3, 4, 5, 6, 7};
  return ByteView(values + (n & 7), 1);
}

Bytes failure(uint8_t state) { return encode({{State, byte(state)}, {Error, byte(2)}}); }

uint8_t state_of(const Map &m) { return m[State].size() == 1 ? m[State][0] : 0; }

}

Pairing::Pairing(const Identity &identity, PairingStore &store, std::string id)
    : identity_(identity), store_(store), id_(id.begin(), id.end()) {}

Bytes Pairing::setup(ByteView body) {
  auto in = decode(body);
  uint8_t state = state_of(in);
  if (state == 1) {
    srp_ = std::make_unique<SrpServer>("Pair-Setup", "3939");
    return encode({{State, byte(2)}, {Salt, srp_->salt()}, {PublicKey, srp_->pub()}});
  }
  if (state == 3 && srp_) {
    if (auto proof = srp_->verify(in[PublicKey], in[Proof]))
      return encode({{State, byte(4)}, {Proof, *proof}});
    LOG("Pairing", "Pair-setup proof rejected");
  }
  if (state == 5 && srp_ && !srp_->key().empty()) {
    const Bytes &K = srp_->key();
    ChaCha cipher(hkdf(K, "Pair-Setup-Encrypt-Salt", "Pair-Setup-Encrypt-Info"));
    if (auto plain = cipher.open(nonce("PS-Msg05"), in[EncryptedData])) {
      auto sub = decode(*plain);
      Bytes signed_ = concat({hkdf(K, "Pair-Setup-Controller-Sign-Salt", "Pair-Setup-Controller-Sign-Info"),
                              sub[Identifier], sub[PublicKey]});
      if (sub[PublicKey].size() == 32 && ed25519_verify(sub[PublicKey], signed_, sub[Signature])) {
        store_.add(sub[Identifier], sub[PublicKey]);
        Bytes ours =
            concat({hkdf(K, "Pair-Setup-Accessory-Sign-Salt", "Pair-Setup-Accessory-Sign-Info"), id_, identity_.pub()});
        Bytes inner = encode({{Identifier, id_}, {PublicKey, identity_.pub()}, {Signature, identity_.sign(ours)}});
        srp_.reset();
        LOG("Pairing", "Paired with a new controller");
        return encode({{State, byte(6)}, {EncryptedData, cipher.seal(nonce("PS-Msg06"), inner)}});
      }
    }
    LOG("Pairing", "Pair-setup M5 rejected");
  }
  srp_.reset();
  return failure(uint8_t(state + 1));
}

Bytes Pairing::verify(ByteView body) {
  auto in = decode(body);
  uint8_t state = state_of(in);
  if (state == 1) {
    verified_ = false;
    eph_ = std::make_unique<X25519>();
    clientEph_ = in[PublicKey];
    if (auto shared = eph_->shared(clientEph_)) {
      shared_ = *shared;
      Bytes inner = encode({{Identifier, id_}, {Signature, identity_.sign(concat({eph_->pub(), id_, clientEph_}))}});
      ChaCha cipher(hkdf(shared_, "Pair-Verify-Encrypt-Salt", "Pair-Verify-Encrypt-Info"));
      return encode(
          {{State, byte(2)}, {PublicKey, eph_->pub()}, {EncryptedData, cipher.seal(nonce("PV-Msg02"), inner)}});
    }
  }
  if (state == 3 && eph_) {
    ChaCha cipher(hkdf(shared_, "Pair-Verify-Encrypt-Salt", "Pair-Verify-Encrypt-Info"));
    if (auto plain = cipher.open(nonce("PV-Msg03"), in[EncryptedData])) {
      auto sub = decode(*plain);
      auto ltpk = store_.find(sub[Identifier]);
      if (ltpk && ed25519_verify(*ltpk, concat({clientEph_, sub[Identifier], eph_->pub()}), sub[Signature])) {
        verified_ = true;
        eph_.reset();
        return encode({{State, byte(4)}});
      }
    }
    LOG("Pairing", "Pair-verify rejected: unknown or invalid controller");
  }
  eph_.reset();
  return failure(uint8_t(state + 1));
}
