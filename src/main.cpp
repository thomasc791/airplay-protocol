#include "server.hpp"

#include <csignal>

#ifdef AIRPLAY_WIFI_SETUP
#include "network/wifi.hpp"
#endif

int main(int argc, char **argv) {
  sigset_t stop;
  sigemptyset(&stop);
  for (int s : {SIGINT, SIGTERM, SIGHUP})
    sigaddset(&stop, s);
  pthread_sigmask(SIG_BLOCK, &stop, nullptr);
  std::signal(SIGPIPE, SIG_IGN);

#ifdef AIRPLAY_WIFI_SETUP
  if (!wifi_onboard([&] {
        timespec zero{};
        return sigtimedwait(&stop, nullptr, &zero) > 0;
      }))
    return 0;
#endif

  AirPlayServer server(argc > 1 ? argv[1] : "Linux AirPlay Receiver");
  if (!server.ok())
    return 1;
  int sig;
  sigwait(&stop, &sig);
  LOG("Server", "Shutting down");
}
