#pragma once

#include "bytes.hpp"

#include <concepts>
#include <variant>

struct Plist {
  using Array = std::vector<Plist>;
  using Dict = std::vector<std::pair<std::string, Plist>>;
  std::variant<std::monostate, bool, uint64_t, double, std::string, Bytes, Array, Dict> v;

  Plist() = default;
  Plist(bool b) : v(b) {}
  template <std::integral T> Plist(T u) : v(uint64_t(u)) {}
  Plist(const char *s) : v(std::string(s)) {}
  Plist(std::string s) : v(std::move(s)) {}
  Plist(Bytes b) : v(std::move(b)) {}
  Plist(Array a) : v(std::move(a)) {}
  Plist(Dict d) : v(std::move(d)) {}

  const Plist &operator[](std::string_view key) const;
  bool has(std::string_view key) const;
  uint64_t num() const;
  const std::string &str() const;
  const Bytes &data() const;
  const Array &array() const;

  Bytes encode() const;
  static Plist decode(ByteView in);
};
