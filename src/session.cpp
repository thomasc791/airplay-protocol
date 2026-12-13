#include "session.hpp"

#include "fairplay.hpp"

#include <algorithm>
#include <charconv>
#include <cstring>
#include <sys/socket.h>

namespace {

constexpr std::string_view kBinaryPlist = "application/x-apple-binary-plist";
constexpr std::string_view kOctets = "application/octet-stream";
constexpr size_t kMaxMessage = 1 << 20;
constexpr size_t kMaxStreams = 8;

std::string_view header(std::string_view headers, std::string_view name) {
  for (size_t at = 0; at < headers.size();) {
    size_t end = std::min(headers.find("\r\n", at), headers.size());
    std::string_view line = headers.substr(at, end - at);
    if (line.size() > name.size() && line[name.size()] == ':' &&
        std::equal(name.begin(), name.end(), line.begin(), [](char a, char b) { return (a | 0x20) == (b | 0x20); })) {
      line.remove_prefix(name.size() + 1);
      return line.substr(std::min(line.find_first_not_of(' '), line.size()));
    }
    at = end + 2;
  }
  return {};
}

size_t number(std::string_view s) {
  size_t v = 0;
  std::from_chars(s.data(), s.data() + s.size(), v);
  return v;
}

std::vector<std::string> strings(const Plist &array) {
  std::vector<std::string> out;
  for (auto &e : array.array())
    out.push_back(e.str());
  return out;
}

}

Session::Session(int fd, Context &ctx) : fd_(fd), ctx_(ctx), pairing_(ctx.identity, ctx.pairings, ctx.device.id) {}

Session::~Session() {
  bool audio =
      std::any_of(streams_.begin(), streams_.end(), [](auto &s) { return s.second->type() != AudioStream::Remote; });
  streams_.clear();
  if (audio)
    ctx_.player.reset();
}

void Session::run() {
  uint8_t buf[4096];
  while (open_) {
    ssize_t n = recv(fd_, buf, sizeof buf, 0);
    if (n <= 0)
      break;
    if (hap_) {
      if (!hap_->open(ByteView(buf, size_t(n)), in_)) {
        LOG("Session", "Dropping connection: frame failed authentication");
        break;
      }
    } else {
      in_.insert(in_.end(), buf, buf + n);
    }
    if (!parse())
      break;
    if (!out_.empty() && !send_all(fd_, hap_ ? hap_->seal(out_) : out_))
      break;
    out_.clear();
    if (!hap_)
      if (auto key = pairing_.session_key())
        hap_ = std::make_unique<HapChannel>(*key);
  }
}

bool Session::parse() {
  while (open_) {
    auto end = std::search(in_.begin(), in_.end(), "\r\n\r\n", "\r\n\r\n" + 4);
    if (end == in_.end())
      return in_.size() < kMaxMessage;
    std::string_view head(reinterpret_cast<const char *>(in_.data()), size_t(end - in_.begin()));
    size_t bodyLen = number(header(head, "Content-Length"));
    size_t total = head.size() + 4 + bodyLen;
    if (bodyLen > kMaxMessage)
      return false;
    if (in_.size() < total)
      return true;
    size_t lineEnd = std::min(head.find("\r\n"), head.size());
    std::string_view line = head.substr(0, lineEnd);
    size_t sp1 = line.find(' '), sp2 = line.find(' ', sp1 + 1);
    if (sp1 == line.npos)
      return false;
    Request r{line.substr(0, sp1), line.substr(sp1 + 1, sp2 - sp1 - 1), int(number(header(head, "CSeq"))),
              ByteView(in_.data() + head.size() + 4, bodyLen)};
    DLOG("Session", "%.*s %.*s", int(r.method.size()), r.method.data(), int(r.path.size()), r.path.data());
    handle(r);
    in_.erase(in_.begin(), in_.begin() + ptrdiff_t(total));
  }
  return true;
}

void Session::reply(const Request &r, ByteView body, std::string_view type, std::string_view extra,
                    std::string_view status) {
  char head[512];
  int n = std::snprintf(head, sizeof head, "RTSP/1.0 %.*s\r\nCSeq: %d\r\nServer: AirTunes/366.0\r\n%.*s",
                        int(status.size()), status.data(), r.cseq, int(extra.size()), extra.data());
  if (!type.empty())
    n += std::snprintf(head + n, sizeof head - size_t(n), "Content-Type: %.*s\r\n", int(type.size()), type.data());
  n += std::snprintf(head + n, sizeof head - size_t(n), "Content-Length: %zu\r\n\r\n", body.size());
  out_.insert(out_.end(), head, head + n);
  out_.insert(out_.end(), body.begin(), body.end());
}

void Session::handle(const Request &r) {
  auto is = [&](std::string_view m, std::string_view p = {}) { return r.method == m && (p.empty() || r.path == p); };

  if (is("GET", "/info"))
    return reply(r, info(), kBinaryPlist);
  if (is("POST", "/pair-setup"))
    return reply(r, pairing_.setup(r.body), kOctets);
  if (is("POST", "/pair-verify"))
    return reply(r, pairing_.verify(r.body), kOctets);
  if (is("POST", "/fp-setup")) {
    if (auto out = fairplay_setup(r.body))
      return reply(r, *out, kOctets);
    return reply(r, {}, {}, {}, "400 Bad Request");
  }
  if (is("OPTIONS"))
    return reply(r, {}, {},
                 "Public: ANNOUNCE, SETUP, RECORD, PAUSE, FLUSH, FLUSHBUFFERED, TEARDOWN, OPTIONS, POST, GET, PUT\r\n");
  if (!hap_)
    return reply(r, {}, {}, {}, "470 Connection Authorization Required");

  Plist body = Plist::decode(r.body);
  if (is("SETUP"))
    return reply(r, setup(body), kBinaryPlist);
  if (is("RECORD"))
    return reply(r, {}, {}, "Audio-Latency: 0\r\n");
  if (is("GET_PARAMETER")) {
    char text[32];
    int n = std::snprintf(text, sizeof text, "volume: %f\r\n", double(ctx_.player.airplay_volume()));
    return reply(r, ByteView(reinterpret_cast<uint8_t *>(text), size_t(n)), "text/parameters");
  }
  if (is("SET_PARAMETER")) {
    std::string_view text(reinterpret_cast<const char *>(r.body.data()), r.body.size());
    if (text.starts_with("volume:"))
      ctx_.player.set_airplay_volume(std::strtof(std::string(text.substr(7)).c_str(), nullptr));
    return reply(r);
  }
  if (is("SETPEERS"))
    ctx_.clock.trust(strings(body));
  else if (is("SETPEERSX"))
    for (auto &peer : body.array())
      ctx_.clock.trust(strings(peer["Addresses"]));
  else if (is("SETRATEANCHORTIME"))
    anchor(body);
  else if (is("FLUSHBUFFERED") && body.has("flushUntilSeq"))
    ctx_.player.flush(uint16_t(body["flushUntilSeq"].num()));
  else if (is("TEARDOWN"))
    teardown(body);
  reply(r);
}

Bytes Session::info() const {
  return Plist(
             Plist::Dict{
                 {"deviceID", ctx_.device.id},
                 {"features", ctx_.features},
                 {"model", "AudioAccessory6,1"},
                 {"gcgl", "0"},
                 {"nameIsFactoryDefault", false},
                 {"pi", ctx_.device.pi},
                 {"pk", ctx_.identity.pub()},
                 {"protocolVersion", "1.1"},
                 {"password", true},
                 {"sourceVersion", "366.0"},
                 {"statusFlags", ctx_.status},
                 {"audioFormats", Plist::Array{Plist::Dict{
                                      {"type", 96}, {"audioInputFormats", 0x40000}, {"audioOutputFormats", 0x40000}}}},
             })
      .encode();
}

Bytes Session::setup(const Plist &req) {
  if (!req.has("streams")) {
    if (req["timingProtocol"].str() != "NTP")
      ctx_.clock.trust(strings(req["timingPeerInfo"]["Addresses"]));
    if (!events_)
      events_ = std::make_unique<TcpServer>([](int fd) {
        uint8_t sink[512];
        while (recv(fd, sink, sizeof sink, 0) > 0) {
        }
      });
    Plist::Array ours;
    for (auto &a : local_addresses())
      ours.emplace_back(a);
    std::string id = ours.empty() ? ctx_.device.id : ours.front().str();
    return Plist(Plist::Dict{{"eventPort", events_->port()},
                             {"timingPort", 0},
                             {"timingPeerInfo", Plist::Dict{{"Addresses", std::move(ours)}, {"ID", std::move(id)}}}})
        .encode();
  }

  Plist::Array result;
  for (auto &s : req["streams"].array()) {
    auto type = AudioStream::Type(s["type"].num());
    bool audio = type == AudioStream::Realtime || type == AudioStream::Buffered;
    if ((!audio && type != AudioStream::Remote) || (audio && s["shk"].data().size() != 32) ||
        streams_.size() >= kMaxStreams)
      continue;
    if (audio)
      ctx_.player.reset();
    auto stream = std::make_unique<AudioStream>(type, s["audioFormat"].num(), s["shk"].data(), ctx_.player);
    Plist::Dict d{{"type", int(type)}, {"streamID", ++lastStreamId_}, {"controlPort", stream->control_port()}};
    if (audio) {
      d.emplace_back("dataPort", stream->data_port());
      d.emplace_back("audioBufferSize", 0x400000);
    }
    streams_.emplace_back(lastStreamId_, std::move(stream));
    result.emplace_back(std::move(d));
  }
  return Plist(Plist::Dict{{"streams", std::move(result)}}).encode();
}

void Session::teardown(const Plist &req) {
  if (!req.has("streams")) {
    open_ = false;
    return;
  }
  bool audio = false;
  for (auto &s : req["streams"].array())
    std::erase_if(streams_, [&](auto &entry) {
      bool match = entry.first == s["streamID"].num();
      audio |= match && entry.second->type() != AudioStream::Remote;
      return match;
    });
  if (audio)
    ctx_.player.reset();
}

void Session::anchor(const Plist &req) {
  if (!req.has("rate"))
    return;
  bool playing = req["rate"].num() != 0;
  if (req.has("networkTimeSecs")) {
    int64_t master = network_time_ns(req["networkTimeSecs"].num(), req["networkTimeFrac"].num());
    if (req["networkTimeTimelineID"].num() != ctx_.clock.timeline())
      LOG("Session", "Anchor timeline %016llx does not match PTP master %016llx",
          (unsigned long long)req["networkTimeTimelineID"].num(), (unsigned long long)ctx_.clock.timeline());
    if (auto local = ctx_.clock.to_local(master)) {
      DLOG("Session", "Anchor rtp %llu plays in %lld ms", (unsigned long long)req["rtpTime"].num(),
           (long long)((*local - now_ns()) / 1'000'000));
      if (playing)
        ctx_.player.set_anchor(uint32_t(req["rtpTime"].num()), master);
    } else {
      LOG("Session", "PTP not locked yet, cannot place anchor");
    }
  }
  playing ? ctx_.player.resume() : ctx_.player.pause();
}
