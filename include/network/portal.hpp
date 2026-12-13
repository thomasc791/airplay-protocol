#pragma once

#include "hal/net.hpp"
#include "session.hpp"

class Wifi;

class Portal {
public:
  Portal(Context &ctx, Wifi *wifi);
  bool ok() const { return http_.ok(); }

private:
  struct Request {
    std::string method, path, host, body;
  };

  Context &ctx_;
  Wifi *wifi_;
  std::string hostname_;
  TcpServer http_;

  void serve(int fd);
  std::string route(const Request &r, int &status, std::string &type, std::string &extra);
  std::string state() const;
  std::string networks() const;
  bool setup_mode() const;
};
