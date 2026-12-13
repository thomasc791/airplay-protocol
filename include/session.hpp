#pragma once

#include "hap.hpp"
#include "pairing.hpp"
#include "plist.hpp"
#include "settings.hpp"
#include "stream.hpp"

struct Context {
  explicit Context(std::string name);

  DeviceInfo device;
  Identity identity;
  PairingStore pairings;
  Settings settings;
  PtpClock clock;
  Player player;
  uint64_t features, status;
};

class Session {
public:
  Session(int fd, Context &ctx);
  ~Session();
  void run();

private:
  struct Request {
    std::string_view method, path;
    int cseq;
    ByteView body;
  };

  int fd_;
  Context &ctx_;
  Pairing pairing_;
  std::unique_ptr<HapChannel> hap_;
  std::unique_ptr<TcpServer> events_;
  std::vector<std::pair<uint64_t, std::unique_ptr<AudioStream>>> streams_;
  uint64_t lastStreamId_ = 0;
  bool open_ = true;
  Bytes in_, out_;

  bool parse();
  void handle(const Request &r);
  void reply(const Request &r, ByteView body = {}, std::string_view type = {}, std::string_view extra = {},
             std::string_view status = "200 OK");
  Bytes info() const;
  Bytes setup(const Plist &req);
  void teardown(const Plist &req);
  void anchor(const Plist &req);
};
