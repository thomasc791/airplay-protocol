# Portable C++ AirPlay 2 Receiver (Linux / Raspberry Pi)

An AirPlay 2 audio receiver: HomeKit pairing, encrypted RTSP, PTP clock sync, realtime (UDP) and buffered (TCP) streams, ALAC/AAC decoding and ALSA output.

## Build

```bash
sudo apt install build-essential cmake pkg-config libssl-dev libavahi-client-dev libavcodec-dev libasound2-dev libnm-dev
cmake -S . -B build
cmake --build build -j
```

The default build type is `MinSizeRel` with LTO and section garbage collection. Pass `-DAIRPLAY_WIFI_SETUP=OFF` to drop the NetworkManager setup access point (and the libnm/GLib dependency) on devices with wired or preconfigured Wi-Fi.

## Run

```bash
sudo ./build/AirPlayReceiver "Living Room"
```

Root (or `cap_net_bind_service`) is needed for the PTP ports 319/320 and the settings page on port 80.

## Settings page

The receiver serves a settings page at `http://<hostname>.local` with:

- speaker volume (combined with the volume set on the iPhone),
- the audio output, chosen from the sound cards ALSA reports,
- the Wi-Fi network: current connection, nearby networks and joining a new one.

If the device has no network connection for 20 seconds, it opens a setup network called `<name> Setup` (password in `setup-ap-password` in the data directory, also printed in the log). Joining it shows the same page as a captive portal; choose a network there and the device joins it.

On Raspberry Pi OS (Bookworm or later), NetworkManager is the default and nothing else needs configuring.

| Variable | Default | Purpose |
| --- | --- | --- |
| `AIRPLAY_ALSA_DEVICE` | `default` | ALSA output used until one is chosen on the settings page |
| `AIRPLAY_DATA_DIR` | `$XDG_DATA_HOME/airplay-protocol`, `$HOME/airplay-protocol` or `/var/lib/airplay-protocol` | Identity, pairings, device id |
| `AIRPLAY_WIFI_IFACE` | first Wi-Fi device | Interface used for onboarding |

The data directory holds `device` (device id and pairing UUID, generated on first run), `identity.priv`/`identity.pub` (Ed25519 long-term key) `paired.info` (paired controllers) and `settings` (volume and output).

## Test

`test/fake_sender.py` plays the part of an iPhone against a running receiver: pair-setup, pair-verify, encrypted RTSP, a fake PTP master, realtime audio with a dropped packet and resend, buffered streams, teardown cycles and malformed input.

```bash
AIRPLAY_ALSA_DEVICE=null AIRPLAY_DATA_DIR=/tmp/airplay ./build/AirPlayReceiver &
python3 test/fake_sender.py
```

It needs Python's `cryptography` package.
