// Loopback test for the PTP slave. Pretends a SETUP arrived from a sender at
// MASTER_IP, then prints the clock estimate once per second.
#include "ptp_timing.hpp"
#include <cstdio>
#include <cstdlib>
#include <thread>

int main(int argc, char **argv) {
  const char *masterIp = argc > 1 ? argv[1] : "127.0.0.2";
  int seconds = argc > 2 ? std::atoi(argv[2]) : 8;

  auto ctx = std::make_shared<PTPContext>();
  auto ev = create_ptp_event_handler(ctx);
  auto gen = create_ptp_general_handler(ctx);
  ev->start();
  gen->start();

  PeerInfo p;
  p.id = "fake-master";
  p.clockId = 0x1122334455667788ULL;
  p.addrs.insert(*key_from_string(masterIp));
  ev->set_peers(p);
  gen->set_peers(p);

  for (int i = 0; i < seconds; ++i) {
    std::this_thread::sleep_for(std::chrono::seconds(1));
    auto off = ctx->offset_ns();
    std::lock_guard<std::mutex> l(ctx->stateMutex);
    std::printf("offset=%s%.6f ms  mode=%s  pathDelay=%.3f ms  rawM2S=%.3f ms  "
                "samples=%zu  pending t1/t2/t3=%zu/%zu/%zu\n",
                off ? "" : "(unlocked) ", (off ? *off : 0) / 1e6,
                ctx->twoWay ? "two-way" : "one-way", ctx->meanPathDelay / 1e6,
                ctx->m2sDelay / 1e6, ctx->m2s.size(), ctx->t1TS.size(),
                ctx->t2TS.size(), ctx->t3TS.size());
  }
}
