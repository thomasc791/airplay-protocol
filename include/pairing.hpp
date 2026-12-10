#pragma once

#include "crypto.hpp"
#include "srp.hpp"

class Pairing {
public:
  Pairing(const Identity &identity, PairingStore &store, std::string id);

  Bytes setup(ByteView body);
  Bytes verify(ByteView body);
  std::optional<Bytes> session_key() const { return verified_ ? std::optional(shared_) : std::nullopt; }

private:
  const Identity &identity_;
  PairingStore &store_;
  Bytes id_;
  std::unique_ptr<SrpServer> srp_;
  std::unique_ptr<X25519> eph_;
  Bytes clientEph_, shared_;
  bool verified_ = false;
};
