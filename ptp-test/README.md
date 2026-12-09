# PTP loopback test (no iPhone needed)

`fake_ptp_master.py` acts as a PTP master whose clock runs `--offset` seconds
(default 5) ahead of the receiver's CLOCK_MONOTONIC_RAW. A correct slave reports
an offset of about -5000 ms. It sends from 127.0.0.2 so the receiver's Delay_Req
doesn't loop back to the receiver itself.

    g++ -std=c++23 -O2 -Iinclude ptp-test/ptp_harness.cpp src/ptp_timing.cpp \
        src/socket.cpp src/utils.cpp -o ptp_harness -pthread
    sudo ./ptp_harness 127.0.0.2 8 &
    sudo python3 ptp-test/fake_ptp_master.py --delay 2 --answer

Scenarios worth running:

    --delay 2                  one-way: offset ~ -4998 ms (error = the 2 ms delay)
    --delay 2 --answer         two-way: offset ~ -5000 ms, pathDelay ~ 2 ms
    --jitter 10 --drop 0.3 --answer   filter should hold within ~1 ms
    --seq 65500                sequenceId wrap
    a second run with --clock 0xAABB... --offset 9   master change, relock at -9000 ms

Ports 319/320 need root (or cap_net_bind_service) and must not be held by nqptp.
