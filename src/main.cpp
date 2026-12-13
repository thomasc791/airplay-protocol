#include "network/portal.hpp"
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

  AirPlayServer server(argc > 1 ? argv[1] : "Linux AirPlay Receiver");
  if (!server.ok())
    return 1;
#ifdef AIRPLAY_WIFI_SETUP
  Wifi wifi(server.context().device.name + " Setup");
  Portal portal(server.context(), &wifi);
#else
  Portal portal(server.context(), nullptr);
#endif
  int sig;
  sigwait(&stop, &sig);
  LOG("Server", "Shutting down");
}
