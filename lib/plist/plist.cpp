#include "plist.hpp"

#include <bit>
#include <cstring>
#include <utility>

namespace {

const Plist kNone;

struct Writer {
  Bytes out;
  std::vector<uint64_t> offsets;
  uint8_t refSize = 1;

  static size_t count(const Plist &p) {
    size_t n = 1;
    if (auto *a = std::get_if<Plist::Array>(&p.v))
      for (auto &e : *a)
        n += count(e);
    else if (auto *d = std::get_if<Plist::Dict>(&p.v))
      for (auto &[k, e] : *d)
        n += 1 + count(e);
    return n;
  }

  void put(uint64_t v, int width) {
    size_t at = out.size();
    out.resize(at + width);
    put_be(out.data() + at, v, width);
  }

  static int width(uint64_t v) { return v <= 0xff ? 1 : v <= 0xffff ? 2 : v <= 0xffffffff ? 4 : 8; }

  void integer(uint64_t v) {
    int w = width(v);
    out.push_back(uint8_t(0x10 | std::countr_zero(unsigned(w))));
    put(v, w);
  }

  void head(uint8_t type, size_t n) {
    out.push_back(uint8_t(type << 4 | (n < 15 ? n : 15)));
    if (n >= 15)
      integer(n);
  }

  void blob(uint8_t type, ByteView b) {
    head(type, b.size());
    out.insert(out.end(), b.begin(), b.end());
  }

  void write(const Plist &p, uint64_t idx) {
    offsets.push_back(out.size());
    std::visit(
        [&](auto &x) {
          using T = std::decay_t<decltype(x)>;
          if constexpr (std::is_same_v<T, bool>)
            out.push_back(x ? 0x09 : 0x08);
          else if constexpr (std::is_same_v<T, uint64_t>)
            integer(x);
          else if constexpr (std::is_same_v<T, double>) {
            out.push_back(0x23);
            put(std::bit_cast<uint64_t>(x), 8);
          } else if constexpr (std::is_same_v<T, std::string>)
            blob(5, view(x));
          else if constexpr (std::is_same_v<T, Bytes>)
            blob(4, x);
          else if constexpr (std::is_same_v<T, Plist::Array>) {
            head(0xA, x.size());
            uint64_t next = idx + 1;
            for (auto &e : x)
              put(std::exchange(next, next + count(e)), refSize);
            next = idx + 1;
            for (auto &e : x)
              write(e, std::exchange(next, next + count(e)));
          } else if constexpr (std::is_same_v<T, Plist::Dict>) {
            head(0xD, x.size());
            uint64_t next = idx + 1;
            for (size_t i = 0; i < x.size(); i++)
              put(next++, refSize);
            for (auto &[k, e] : x)
              put(std::exchange(next, next + count(e)), refSize);
            for (auto &[k, e] : x) {
              offsets.push_back(out.size());
              blob(5, view(k));
            }
            next = idx + 1 + x.size();
            for (auto &[k, e] : x)
              write(e, std::exchange(next, next + count(e)));
          } else
            out.push_back(0x00);
        },
        p.v);
  }
};

struct Reader {
  ByteView in;
  std::vector<uint64_t> offsets;
  size_t refSize = 0;

  bool uint_at(size_t pos, size_t n, uint64_t &v) const {
    if (n == 0 || n > 8 || pos > in.size() || in.size() - pos < n)
      return false;
    v = 0;
    for (size_t i = 0; i < n; i++)
      v = v << 8 | in[pos + i];
    return true;
  }

  Plist object(uint64_t idx, int depth) const {
    if (idx >= offsets.size() || depth > 16 || offsets[idx] >= in.size())
      return {};
    size_t p = offsets[idx];
    uint8_t hi = in[p] >> 4, lo = in[p] & 15;
    p++;
    uint64_t u;
    if (hi == 0)
      return lo == 8 ? Plist(false) : lo == 9 ? Plist(true) : Plist();
    if (hi == 1) {
      size_t n = size_t(1) << lo;
      return lo <= 4 && uint_at(p + (n > 8 ? n - 8 : 0), std::min<size_t>(n, 8), u) ? Plist(u) : Plist();
    }
    if (hi == 2) {
      Plist r;
      if (lo == 2 && uint_at(p, 4, u))
        r.v = double(std::bit_cast<float>(uint32_t(u)));
      else if (lo == 3 && uint_at(p, 8, u))
        r.v = std::bit_cast<double>(u);
      return r;
    }
    size_t n = lo;
    if (lo == 15) {
      if (p >= in.size() || (in[p] >> 4) != 1 || !uint_at(p + 1, size_t(1) << (in[p] & 15), u))
        return {};
      p += 1 + (size_t(1) << (in[p] & 15));
      n = size_t(u);
    }
    size_t unit = hi == 6 ? 2 : hi == 0xA ? refSize : hi == 0xD ? 2 * refSize : 1;
    if (n > in.size() || n * unit > in.size() - p)
      return {};
    auto bytes = in.subspan(p, n * unit);
    switch (hi) {
    case 4: return Bytes(bytes.begin(), bytes.end());
    case 5: return std::string(bytes.begin(), bytes.end());
    case 6: {
      std::string s;
      for (size_t i = 0; i < n; i++)
        s += char(bytes[2 * i] == 0 && bytes[2 * i + 1] < 0x80 ? bytes[2 * i + 1] : '?');
      return s;
    }
    case 0xA: {
      Plist::Array a;
      for (size_t i = 0; i < n; i++)
        if (uint_at(p + i * refSize, refSize, u))
          a.push_back(object(u, depth + 1));
      return a;
    }
    case 0xD: {
      Plist::Dict d;
      uint64_t k;
      for (size_t i = 0; i < n; i++)
        if (uint_at(p + i * refSize, refSize, k) && uint_at(p + (n + i) * refSize, refSize, u))
          d.emplace_back(object(k, depth + 1).str(), object(u, depth + 1));
      return d;
    }
    }
    return {};
  }
};

}

Bytes Plist::encode() const {
  Writer w;
  size_t objects = Writer::count(*this);
  w.refSize = uint8_t(Writer::width(objects));
  w.out.assign({'b', 'p', 'l', 'i', 's', 't', '0', '0'});
  w.write(*this, 0);
  uint64_t table = w.out.size();
  int offSize = Writer::width(table);
  for (uint64_t o : w.offsets)
    w.put(o, offSize);
  w.out.insert(w.out.end(), 6, 0);
  w.out.push_back(uint8_t(offSize));
  w.out.push_back(w.refSize);
  w.put(objects, 8);
  w.put(0, 8);
  w.put(table, 8);
  return std::move(w.out);
}

Plist Plist::decode(ByteView in) {
  if (in.size() < 40 || std::memcmp(in.data(), "bplist00", 8) != 0)
    return {};
  const uint8_t *t = in.data() + in.size() - 32;
  size_t offSize = t[6];
  Reader r{in, {}, t[7]};
  uint64_t count = be64(t + 8), top = be64(t + 16), table = be64(t + 24);
  if (!offSize || offSize > 8 || !r.refSize || r.refSize > 8 || top >= count || count > in.size() ||
      table > in.size() - 32 || count * offSize > in.size() - 32 - table)
    return {};
  r.offsets.resize(count);
  for (size_t i = 0; i < count; i++)
    r.uint_at(table + i * offSize, offSize, r.offsets[i]);
  return r.object(top, 0);
}

const Plist &Plist::operator[](std::string_view key) const {
  if (auto *d = std::get_if<Dict>(&v))
    for (auto &[k, e] : *d)
      if (k == key)
        return e;
  return kNone;
}

bool Plist::has(std::string_view key) const { return &(*this)[key] != &kNone; }

uint64_t Plist::num() const {
  if (auto *u = std::get_if<uint64_t>(&v))
    return *u;
  if (auto *b = std::get_if<bool>(&v))
    return *b;
  if (auto *d = std::get_if<double>(&v))
    return *d > 0 ? uint64_t(*d) : 0;
  return 0;
}

template <class T> static const T &get_or_empty(const auto &v) {
  static const T empty{};
  auto *p = std::get_if<T>(&v);
  return p ? *p : empty;
}

const std::string &Plist::str() const { return get_or_empty<std::string>(v); }
const Bytes &Plist::data() const { return get_or_empty<Bytes>(v); }
const Plist::Array &Plist::array() const { return get_or_empty<Array>(v); }
