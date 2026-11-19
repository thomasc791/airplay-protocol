#pragma once

#include "audio_player.hpp"
#include "flags.hpp"
#include "hal/mdns_service.hpp"
#include "pairing_manager.hpp"
#include "ptp_timing.hpp"
#include "socket.hpp"

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>

class AirPlayServer {
private:
  uint16_t port_;
  std::string deviceName_;
  std::string deviceID_, pi_;
  std::atomic<bool> running_{false};
  std::thread server_thread_;

  std::unique_ptr<IMDnsService> mdns_;
  std::shared_ptr<FeatureFlags> featureFlags_;
  std::shared_ptr<StatusFlags> statusFlags_;
  std::shared_ptr<PairingManager> pairingManager_;
  std::unique_ptr<TCPServer> airplayServer_;
  std::shared_ptr<AudioPlayer> audioPlayer_;
  std::shared_ptr<PTPEventHandler> ptpEventHandler_;
  std::shared_ptr<PTPGeneralHandler> ptpGeneralHandler_;

  int create_airplay_service();
  int publish_airplay_service();
  int publish_raop_service();
  void handle_client(int client_fd);

public:
  AirPlayServer(const std::string &device_name = "Portable AirPlay Receiver",
                uint16_t port = 7000);
  ~AirPlayServer();

  bool start();
  void stop();
};

std::string get_system_mac_address();
