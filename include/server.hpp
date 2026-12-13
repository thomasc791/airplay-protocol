#pragma once

#include "hal/mdns.hpp"
#include "session.hpp"

class AirPlayServer {
public:
  explicit AirPlayServer(std::string name);
  bool ok() const { return rtsp_.ok(); }
  Context &context() { return ctx_; }

private:
  Context ctx_;
  TcpServer rtsp_;
  Mdns mdns_;

  std::vector<Mdns::Service> services() const;
};
