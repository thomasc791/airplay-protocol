#pragma once

#include "bytes.hpp"

#include <algorithm>
#include <array>
#include <utility>

namespace tlv {

enum Type : uint8_t {
  Method = 0x00,
  Identifier = 0x01,
  Salt = 0x02,
  PublicKey = 0x03,
  Proof = 0x04,
  EncryptedData = 0x05,
  State = 0x06,
  Error = 0x07,
  Signature = 0x0a,
};

using Map = std::array<Bytes, 16>;

inline Map decode(ByteView in) {
  Map m;
  for (size_t i = 0; i + 2 <= in.size();) {
    uint8_t type = in[i], len = in[i + 1];
    size_t n = std::min<size_t>(len, in.size() - i - 2);
    if (type < m.size())
      m[type].insert(m[type].end(), in.begin() + i + 2, in.begin() + i + 2 + n);
    i += 2 + n;
  }
  return m;
}

inline Bytes encode(std::initializer_list<std::pair<Type, ByteView>> items) {
  Bytes out;
  for (auto [type, value] : items) {
    do {
      size_t n = std::min<size_t>(value.size(), 255);
      out.push_back(type);
      out.push_back(uint8_t(n));
      out.insert(out.end(), value.begin(), value.begin() + n);
      value = value.subspan(n);
    } while (!value.empty());
  }
  return out;
}

}
