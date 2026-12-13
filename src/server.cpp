#include "server.hpp"

namespace {

enum Feature : int {
  Audio = 9,
  FairPlaySoftware = 14,
  MetaProgress = 16,
  MetaText = 17,
  ReceivePcm = 18,
  ReceiveAlac = 19,
  ReceiveAac = 20,
  AudioUnencrypted = 22,
  UnifiedAdvertising = 30,
  BufferedAudio = 40,
  PtpClockSync = 41,
  HomeKitPairing = 46,
  PeerManagement = 47,
};

constexpr uint64_t mask(std::initializer_list<int> bits) {
  uint64_t m = 0;
  for (int b : bits)
    m |= 1ull << b;
  return m;
}

constexpr uint64_t kFeatures =
    mask({Audio, FairPlaySoftware, MetaProgress, MetaText, ReceivePcm, ReceiveAlac, ReceiveAac, AudioUnencrypted,
          UnifiedAdvertising, BufferedAudio, PtpClockSync, HomeKitPairing, PeerManagement});
constexpr uint64_t kStatusAudioLink = 1 << 2;
constexpr uint16_t kPort = 7000;

std::string flags_hex(uint64_t v) {
  char buf[32];
  if (v >> 32)
    std::snprintf(buf, sizeof buf, "0x%x,0x%x", unsigned(v), unsigned(v >> 32));
  else
    std::snprintf(buf, sizeof buf, "0x%x", unsigned(v));
  return buf;
}

}

Context::Context(std::string name)
    : device(DeviceInfo::load(std::move(name))), identity(data_dir()), pairings(data_dir() / "paired.info"),
      settings(data_dir() / "settings"), clock(device.clockId), player(clock, settings.output(), settings.volume()),
      features(kFeatures), status(kStatusAudioLink) {}

AirPlayServer::AirPlayServer(std::string name)
    : ctx_(std::move(name)), rtsp_([this](int fd) { Session(fd, ctx_).run(); }, kPort), mdns_(services()) {
  if (rtsp_.ok())
    LOG("Server", "%s (%s) listening on port %u", ctx_.device.name.c_str(), ctx_.device.id.c_str(), unsigned(kPort));
  else
    LOG("Server", "Cannot listen on port %u", unsigned(kPort));
}

std::vector<Mdns::Service> AirPlayServer::services() const {
  std::string pk = to_hex(ctx_.identity.pub()), features = flags_hex(ctx_.features), status = flags_hex(ctx_.status);
  std::string raopName;
  for (char c : ctx_.device.id)
    if (c != ':')
      raopName += c;
  raopName += '@' + ctx_.device.name;
  return {
      {ctx_.device.name,
       "_airplay._tcp",
       kPort,
       {"acl=0", "deviceid=" + ctx_.device.id, "features=" + features, "flags=" + status, "gid=" + ctx_.device.pi,
        "gcgl=0", "model=AudioAccessory6,1", "pi=" + ctx_.device.pi, "pk=" + pk, "protovers=1.1", "rsf=0x0",
        "serialNumber=" + ctx_.device.id, "srcvers=366.0"}},
      {raopName,
       "_raop._tcp",
       kPort,
       {"ch=2", "cn=0,1", "pi=" + ctx_.device.pi, "pk=" + pk, "pw=true", "ft=" + features, "sf=" + status}},
  };
}
