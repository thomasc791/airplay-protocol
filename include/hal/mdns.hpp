#pragma once

#include "util.hpp"

struct AvahiThreadedPoll;
struct AvahiClient;
struct AvahiEntryGroup;

class Mdns {
public:
  struct Service {
    std::string name, type;
    uint16_t port;
    std::vector<std::string> txt;
  };

  explicit Mdns(std::vector<Service> services);
  ~Mdns();

private:
  std::vector<Service> services_;
  AvahiThreadedPoll *poll_;
  AvahiClient *client_ = nullptr;
  AvahiEntryGroup *group_ = nullptr;

  void publish(AvahiClient *client);
};
