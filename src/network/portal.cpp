#include "network/portal.hpp"

#include "web_page.hpp"

#ifdef AIRPLAY_WIFI_SETUP
#include "network/wifi.hpp"
#endif

#include <algorithm>
#include <charconv>
#include <cmath>
#include <sys/socket.h>
#include <unistd.h>

namespace {

constexpr const char *kSetupHost = "10.42.0.1";
constexpr size_t kMaxRequest = 16384;

std::string json(std::string_view s) {
  std::string out = "\"";
  for (unsigned char c : s) {
    if (c == '"' || c == '\\')
      out += '\\', out += char(c);
    else if (c < 0x20) {
      char esc[8];
      std::snprintf(esc, sizeof esc, "\\u%04x", c);
      out += esc;
    } else
      out += char(c);
  }
  return out + '"';
}

std::string url_decode(std::string_view s) {
  std::string out;
  for (size_t i = 0; i < s.size(); i++) {
    Bytes hex = s[i] == '%' && i + 2 < s.size() ? from_hex(s.substr(i + 1, 2)) : Bytes{};
    if (s[i] == '+')
      out += ' ';
    else if (!hex.empty())
      out += char(hex[0]), i += 2;
    else
      out += s[i];
  }
  return out;
}

std::string field(std::string_view body, std::string_view key) {
  for (size_t at = 0; at <= body.size();) {
    size_t end = std::min(body.find('&', at), body.size());
    std::string_view pair = body.substr(at, end - at);
    if (pair.size() > key.size() && pair.starts_with(key) && pair[key.size()] == '=')
      return url_decode(pair.substr(key.size() + 1));
    at = end + 1;
  }
  return {};
}

std::string header(std::string_view head, std::string_view name) {
  for (size_t at = head.find("\r\n"); at < head.size(); at = head.find("\r\n", at + 2)) {
    std::string_view line = head.substr(at + 2, head.find("\r\n", at + 2) - at - 2);
    if (line.size() > name.size() && line[name.size()] == ':' &&
        std::equal(name.begin(), name.end(), line.begin(),
                   [](char a, char b) { return std::tolower(a) == std::tolower(b); })) {
      line.remove_prefix(name.size() + 1);
      while (!line.empty() && line.front() == ' ')
        line.remove_prefix(1);
      return std::string(line);
    }
  }
  return {};
}

int airplay_percent(float db) { return db < -30 ? 0 : int(std::lround((db + 30) / 30 * 100)); }

}

Portal::Portal(Context &ctx, Wifi *wifi) : ctx_(ctx), wifi_(wifi), http_([this](int fd) { serve(fd); }, 80) {
  char name[256] = {};
  gethostname(name, sizeof name - 1);
  hostname_ = name;
  if (!http_.ok())
    LOG("Portal", "Cannot listen on port 80 (are you root?)");
  else
    LOG("Portal", "Settings page at http://%s.local", hostname_.c_str());
}

void Portal::serve(int fd) {
  timeval timeout{5, 0};
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout);
  std::string in;
  char buf[2048];
  size_t head = std::string::npos, need = 0;
  while (in.size() < kMaxRequest && (head == std::string::npos || in.size() < need)) {
    ssize_t n = recv(fd, buf, sizeof buf, 0);
    if (n <= 0)
      return;
    in.append(buf, size_t(n));
    if (head == std::string::npos && (head = in.find("\r\n\r\n")) != std::string::npos) {
      size_t length = 0;
      std::string cl = header(std::string_view(in).substr(0, head), "Content-Length");
      std::from_chars(cl.data(), cl.data() + cl.size(), length);
      need = head + 4 + std::min(length, kMaxRequest);
    }
  }
  if (head == std::string::npos)
    return;
  std::string_view h(in.data(), head);
  Request r;
  size_t sp1 = h.find(' '), sp2 = h.find(' ', sp1 + 1);
  if (sp1 == h.npos || sp2 == h.npos)
    return;
  r.method = h.substr(0, sp1);
  r.path = h.substr(sp1 + 1, std::min(h.find('?', sp1), sp2) - sp1 - 1);
  r.host = header(h, "Host");
  r.body = in.substr(std::min(head + 4, in.size()));

  int status = 200;
  std::string type = "application/json", extra;
  std::string body = route(r, status, type, extra);
  const char *reason = status == 200 ? "OK" : status == 302 ? "Found" : status == 400 ? "Bad Request" : "Not Found";
  std::string out = "HTTP/1.1 " + std::to_string(status) + " " + reason + "\r\nContent-Type: " + type +
                    "\r\nContent-Length: " + std::to_string(body.size()) +
                    "\r\nCache-Control: no-store\r\nConnection: close\r\n" + extra + "\r\n" + body;
  send_all(fd, view(out));
}

std::string Portal::route(const Request &r, int &status, std::string &type, std::string &extra) {
  bool api = r.path.starts_with("/api/");
  if (!api && setup_mode() && r.host != kSetupHost) {
    status = 302;
    extra = std::string("Location: http://") + kSetupHost + "/\r\n";
    return {};
  }
  if (r.method == "GET" && (r.path == "/" || r.path == "/index.html")) {
    type = "text/html; charset=utf-8";
    return std::string(kWebPage);
  }
  if (r.method == "GET" && r.path == "/api/state")
    return state();
  if (r.method == "GET" && r.path == "/api/networks")
    return networks();
  if (r.method == "POST" && r.path == "/api/volume") {
    std::string v = field(r.body, "level");
    int level = -1;
    std::from_chars(v.data(), v.data() + v.size(), level);
    if (level < 0 || level > 100)
      return status = 400, R"({"error":"Volume must be 0 to 100"})";
    ctx_.player.set_volume(level);
    ctx_.settings.set_volume(level);
    return state();
  }
  if (r.method == "POST" && r.path == "/api/output") {
    std::string id = field(r.body, "device");
    auto outputs = audio_outputs();
    bool known = id == ctx_.settings.output() ||
                 std::any_of(outputs.begin(), outputs.end(), [&](auto &o) { return o.id == id; });
    if (!known)
      return status = 400, R"({"error":"Unknown output"})";
    ctx_.player.set_output(id);
    ctx_.settings.set_output(id);
    return state();
  }
#ifdef AIRPLAY_WIFI_SETUP
  if (r.method == "POST" && r.path == "/api/wifi" && wifi_) {
    std::string ssid = field(r.body, "ssid"), password = field(r.body, "password");
    if (ssid.empty() || ssid.size() > 32)
      return status = 400, R"({"error":"Enter a network name of up to 32 characters"})";
    if (!password.empty() && (password.size() < 8 || password.size() > 63))
      return status = 400, R"({"error":"Wi-Fi passwords are 8 to 63 characters"})";
    if (wifi_->status().mode == WifiStatus::Mode::Unavailable)
      return status = 400, R"({"error":"Wi-Fi is not available on this device"})";
    wifi_->join(std::move(ssid), std::move(password));
    return R"({"ok":true})";
  }
#endif
  if (setup_mode() && !api) {
    status = 302;
    extra = std::string("Location: http://") + kSetupHost + "/\r\n";
    return {};
  }
  status = 404;
  return R"({"error":"Not found"})";
}

bool Portal::setup_mode() const {
#ifdef AIRPLAY_WIFI_SETUP
  return wifi_ && wifi_->status().mode == WifiStatus::Mode::Setup;
#else
  return false;
#endif
}

std::string Portal::state() const {
  std::string out = "{\"name\":" + json(ctx_.device.name) + ",\"id\":" + json(ctx_.device.id) +
                    ",\"host\":" + json(hostname_ + ".local") +
                    ",\"playing\":" + (ctx_.player.playing() ? "true" : "false") +
                    ",\"volume\":" + std::to_string(ctx_.settings.volume()) +
                    ",\"airplayVolume\":" + std::to_string(airplay_percent(ctx_.player.airplay_volume())) +
                    ",\"output\":" + json(ctx_.settings.output()) +
                    ",\"outputOk\":" + (ctx_.player.output_ok() ? "true" : "false") + ",\"outputs\":[";
  auto outputs = audio_outputs();
  for (size_t i = 0; i < outputs.size(); i++)
    out += (i ? ",{\"id\":" : "{\"id\":") + json(outputs[i].id) + ",\"name\":" + json(outputs[i].name) + "}";
  out += "],\"wifi\":";
#ifdef AIRPLAY_WIFI_SETUP
  if (wifi_) {
    static constexpr const char *kModes[] = {"unavailable", "offline", "connecting", "connected", "wired", "setup"};
    WifiStatus s = wifi_->status();
    return out + "{\"mode\":\"" + kModes[int(s.mode)] + "\",\"ssid\":" + json(s.ssid) +
           ",\"address\":" + json(s.address) + ",\"error\":" + json(s.error) +
           ",\"setupSsid\":" + json(wifi_->setup_ssid()) + "}}";
  }
#endif
  return out + "null}";
}

std::string Portal::networks() const {
  std::string out = "[";
#ifdef AIRPLAY_WIFI_SETUP
  if (wifi_) {
    wifi_->rescan();
    auto list = wifi_->networks();
    for (size_t i = 0; i < list.size(); i++)
      out += (i ? ",{\"ssid\":" : "{\"ssid\":") + json(list[i].ssid) +
             ",\"strength\":" + std::to_string(list[i].strength) +
             ",\"secure\":" + (list[i].secure ? "true" : "false") + "}";
  }
#endif
  return out + "]";
}
