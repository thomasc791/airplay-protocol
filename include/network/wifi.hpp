#pragma once

#include <memory>
#include <string>
#include <vector>

struct WifiNetwork {
  std::string ssid;
  int strength;
  bool secure;
};

struct WifiStatus {
  enum class Mode { Unavailable, Offline, Connecting, Connected, Wired, Setup } mode = Mode::Unavailable;
  std::string ssid, address, error;
};

class Wifi {
public:
  explicit Wifi(std::string setupSsid);
  ~Wifi();

  WifiStatus status() const;
  std::vector<WifiNetwork> networks() const;
  std::string setup_ssid() const;
  void join(std::string ssid, std::string password);
  void rescan();

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};
