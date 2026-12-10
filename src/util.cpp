#include "util.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netpacket/packet.h>
#include <sys/random.h>
#include <unistd.h>

namespace fs = std::filesystem;

Bytes concat(std::initializer_list<ByteView> parts) {
  Bytes out;
  for (auto p : parts)
    out.insert(out.end(), p.begin(), p.end());
  return out;
}

std::string to_hex(ByteView b) {
  static constexpr char digits[] = "0123456789abcdef";
  std::string s;
  s.reserve(b.size() * 2);
  for (uint8_t c : b) {
    s += digits[c >> 4];
    s += digits[c & 15];
  }
  return s;
}

Bytes from_hex(std::string_view s) {
  auto nibble = [](char c) -> int {
    if (c >= '0' && c <= '9')
      return c - '0';
    c |= 0x20;
    return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
  };
  Bytes out;
  for (size_t i = 0; i + 1 < s.size(); i += 2) {
    int hi = nibble(s[i]), lo = nibble(s[i + 1]);
    if (hi < 0 || lo < 0)
      return {};
    out.push_back(uint8_t(hi << 4 | lo));
  }
  return out;
}

fs::path data_dir() {
  fs::path dir;
  if (const char *d = std::getenv("AIRPLAY_DATA_DIR"))
    dir = d;
  else if (const char *x = std::getenv("XDG_DATA_HOME"))
    dir = fs::path(x) / "airplay-protocol";
  else if (const char *h = std::getenv("HOME"))
    dir = fs::path(h) / "airplay-protocol";
  else
    dir = "/var/lib/airplay-protocol";
  std::error_code ec;
  fs::create_directories(dir, ec);
  return dir;
}

std::optional<std::string> read_file(const fs::path &p) {
  int fd = open(p.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0)
    return std::nullopt;
  std::string s;
  char buf[512];
  for (ssize_t n; (n = read(fd, buf, sizeof buf)) > 0;)
    s.append(buf, size_t(n));
  close(fd);
  return s;
}

bool write_file(const fs::path &p, std::string_view data, bool secret) {
  fs::path tmp = p;
  tmp += ".tmp";
  int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, secret ? 0600 : 0644);
  if (fd < 0)
    return false;
  bool ok = write(fd, data.data(), data.size()) == ssize_t(data.size()) && fsync(fd) == 0;
  close(fd);
  std::error_code ec;
  if (ok)
    fs::rename(tmp, p, ec);
  return ok && !ec;
}

namespace {

std::optional<std::array<uint8_t, 6>> first_mac() {
  ifaddrs *list = nullptr;
  if (getifaddrs(&list) < 0)
    return std::nullopt;
  std::optional<std::array<uint8_t, 6>> mac;
  for (auto *i = list; i && !mac; i = i->ifa_next) {
    if (!i->ifa_addr || i->ifa_addr->sa_family != AF_PACKET || (i->ifa_flags & IFF_LOOPBACK))
      continue;
    auto *ll = reinterpret_cast<sockaddr_ll *>(i->ifa_addr);
    if (ll->sll_halen != 6)
      continue;
    std::array<uint8_t, 6> m;
    std::copy_n(ll->sll_addr, 6, m.begin());
    if (std::any_of(m.begin(), m.end(), [](uint8_t b) { return b; }))
      mac = m;
  }
  freeifaddrs(list);
  return mac;
}

std::string random_uuid() {
  uint8_t r[16];
  if (getrandom(r, sizeof r, 0) != sizeof r)
    return "00000000-0000-4000-8000-000000000000";
  r[6] = (r[6] & 0x0f) | 0x40;
  r[8] = (r[8] & 0x3f) | 0x80;
  std::string h = to_hex(r);
  return h.substr(0, 8) + '-' + h.substr(8, 4) + '-' + h.substr(12, 4) + '-' + h.substr(16, 4) + '-' + h.substr(20);
}

}

DeviceInfo DeviceInfo::load(std::string name) {
  DeviceInfo d{std::move(name), {}, {}, 0};
  fs::path file = data_dir() / "device";
  if (auto s = read_file(file); s && s->size() >= 54) {
    d.id = s->substr(0, 17);
    d.pi = s->substr(18, 36);
  } else {
    std::array<uint8_t, 6> m{0x02, 0, 0, 0, 0, 0};
    if (auto real = first_mac())
      m = *real;
    else if (getrandom(m.data() + 1, 5, 0) != 5)
      m[5] = 1;
    for (size_t i = 0; i < 6; i++) {
      if (i)
        d.id += ':';
      d.id += to_hex(ByteView(&m[i], 1));
    }
    for (auto &c : d.id)
      c = char(std::toupper(c));
    d.pi = random_uuid();
    write_file(file, d.id + '\n' + d.pi + '\n');
  }
  std::string hex;
  std::copy_if(d.id.begin(), d.id.end(), std::back_inserter(hex), [](char c) { return c != ':'; });
  Bytes m = from_hex(hex);
  if (m.size() == 6)
    d.clockId = uint64_t(m[0]) << 56 | uint64_t(m[1]) << 48 | uint64_t(m[2]) << 40 | 0xFFFEull << 24 |
                uint64_t(m[3]) << 16 | uint64_t(m[4]) << 8 | m[5];
  return d;
}
