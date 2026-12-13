#include "network/wifi.hpp"

#include "crypto.hpp"

#include <NetworkManager.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>
#include <optional>
#include <thread>

namespace {

using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

constexpr const char *kApId = "airplay-setup-ap";
constexpr auto kGrace = 20s;
const std::filesystem::path kDnsFile = "/etc/NetworkManager/dnsmasq-shared.d/captive.conf";

struct Request {
  std::string ssid, password;
};

std::string ap_password() {
  auto file = data_dir() / "setup-ap-password";
  auto pw = read_file(file).value_or("");
  if (pw.size() < 8) {
    pw = to_hex(random_bytes(12));
    write_file(file, pw, true);
  }
  return pw;
}

std::string ssid_of(GBytes *raw) {
  gsize n = 0;
  auto *data = raw ? static_cast<const char *>(g_bytes_get_data(raw, &n)) : nullptr;
  return std::string(data ? data : "", n);
}

NMConnection *wireless(const char *id, std::string_view ssid, const std::string &psk, bool ap) {
  NMConnection *conn = nm_simple_connection_new();
  NMSetting *s = nm_setting_connection_new();
  g_object_set(s, NM_SETTING_CONNECTION_ID, id, NM_SETTING_CONNECTION_TYPE, NM_SETTING_WIRELESS_SETTING_NAME,
               NM_SETTING_CONNECTION_AUTOCONNECT, !ap, nullptr);
  nm_connection_add_setting(conn, s);
  s = nm_setting_wireless_new();
  GBytes *raw = g_bytes_new(ssid.data(), ssid.size());
  g_object_set(s, NM_SETTING_WIRELESS_SSID, raw, NM_SETTING_WIRELESS_MODE,
               ap ? NM_SETTING_WIRELESS_MODE_AP : NM_SETTING_WIRELESS_MODE_INFRA, nullptr);
  if (ap)
    g_object_set(s, NM_SETTING_WIRELESS_BAND, "bg", nullptr);
  g_bytes_unref(raw);
  nm_connection_add_setting(conn, s);
  if (!psk.empty()) {
    auto *sec = NM_SETTING_WIRELESS_SECURITY(nm_setting_wireless_security_new());
    g_object_set(sec, NM_SETTING_WIRELESS_SECURITY_KEY_MGMT, "wpa-psk", NM_SETTING_WIRELESS_SECURITY_PSK, psk.c_str(),
                 nullptr);
    if (ap) {
      nm_setting_wireless_security_add_proto(sec, "rsn");
      nm_setting_wireless_security_add_pairwise(sec, "ccmp");
      nm_setting_wireless_security_add_group(sec, "ccmp");
    }
    nm_connection_add_setting(conn, NM_SETTING(sec));
  }
  s = nm_setting_ip4_config_new();
  g_object_set(s, NM_SETTING_IP_CONFIG_METHOD,
               ap ? NM_SETTING_IP4_CONFIG_METHOD_SHARED : NM_SETTING_IP4_CONFIG_METHOD_AUTO, nullptr);
  nm_connection_add_setting(conn, s);
  return conn;
}

}

struct Wifi::Impl {
  std::string setupSsid;
  std::atomic<bool> stop{false};
  mutable std::mutex mutex;
  WifiStatus status;
  std::vector<WifiNetwork> networks;
  std::optional<Request> request;
  bool scanWanted = false;

  NMClient *client = nullptr;
  NMDevice *device = nullptr;
  NMActiveConnection *ap = nullptr;
  Clock::time_point offlineSince = Clock::now(), lastList{}, lastScan{};
  std::thread thread;

  explicit Impl(std::string ssid) : setupSsid(std::move(ssid)), thread(&Impl::run, this) {}

  ~Impl() {
    stop = true;
    thread.join();
  }

  template <class Done> bool pump(Done done, std::chrono::milliseconds timeout) {
    auto end = Clock::now() + timeout;
    while (!done()) {
      if (stop || Clock::now() > end)
        return false;
      g_main_context_iteration(nullptr, FALSE);
      std::this_thread::sleep_for(10ms);
    }
    return true;
  }

  void set(WifiStatus::Mode mode, std::string error = {}) {
    std::lock_guard lock(mutex);
    status.mode = mode;
    status.error = std::move(error);
  }

  void run() {
    GError *err = nullptr;
    client = nm_client_new(nullptr, &err);
    if (!client) {
      LOG("WiFi", "NetworkManager unavailable: %s", err->message);
      g_error_free(err);
      return set(WifiStatus::Mode::Unavailable, "NetworkManager is not running");
    }
    device = find_device();
    if (!device) {
      g_object_unref(client);
      return set(WifiStatus::Mode::Unavailable, "No Wi-Fi adapter found");
    }
    stop_setup(true);
    while (!stop) {
      pump([] { return false; }, 100ms);
      refresh();
      std::optional<Request> req;
      {
        std::lock_guard lock(mutex);
        req = std::exchange(request, std::nullopt);
        if (std::exchange(scanWanted, false) && !ap && Clock::now() - lastScan > 10s) {
          nm_device_wifi_request_scan_async(NM_DEVICE_WIFI(device), nullptr, nullptr, nullptr);
          lastScan = Clock::now();
        }
      }
      if (req)
        connect(*req);
      else if (online())
        offlineSince = Clock::now();
      else if (!ap && Clock::now() - offlineSince > kGrace)
        start_setup();
    }
    stop_setup(false);
    g_object_unref(client);
  }

  NMDevice *find_device() {
    const char *want = std::getenv("AIRPLAY_WIFI_IFACE");
    const GPtrArray *devices = nm_client_get_devices(client);
    for (guint i = 0; devices && i < devices->len; i++) {
      auto *d = NM_DEVICE(g_ptr_array_index(devices, i));
      if (NM_IS_DEVICE_WIFI(d) && (!want || g_strcmp0(nm_device_get_iface(d), want) == 0))
        return d;
    }
    return nullptr;
  }

  bool is_ap(NMActiveConnection *c) const { return c && g_strcmp0(nm_active_connection_get_id(c), kApId) == 0; }

  bool online() const {
    NMActiveConnection *primary = nm_client_get_primary_connection(client);
    return primary && !is_ap(primary);
  }

  static std::string address(NMDevice *d) {
    NMIPConfig *ip = d ? nm_device_get_ip4_config(d) : nullptr;
    GPtrArray *addrs = ip ? nm_ip_config_get_addresses(ip) : nullptr;
    return addrs && addrs->len ? nm_ip_address_get_address(static_cast<NMIPAddress *>(addrs->pdata[0])) : "";
  }

  void refresh() {
    NMActiveConnection *active = nm_device_get_active_connection(device);
    bool wifiUp = nm_device_get_state(device) == NM_DEVICE_STATE_ACTIVATED && active && !is_ap(active);
    std::string ssid, addr;
    WifiStatus::Mode mode = WifiStatus::Mode::Offline;
    if (ap) {
      mode = WifiStatus::Mode::Setup, ssid = setupSsid, addr = address(device);
    } else if (wifiUp) {
      NMAccessPoint *cur = nm_device_wifi_get_active_access_point(NM_DEVICE_WIFI(device));
      mode = WifiStatus::Mode::Connected, ssid = cur ? ssid_of(nm_access_point_get_ssid(cur)) : "",
      addr = address(device);
    } else if (online()) {
      auto *devs = nm_active_connection_get_devices(nm_client_get_primary_connection(client));
      mode = WifiStatus::Mode::Wired, addr = devs && devs->len ? address(NM_DEVICE(devs->pdata[0])) : "";
    }
    std::lock_guard lock(mutex);
    if (status.mode != WifiStatus::Mode::Connecting || mode == WifiStatus::Mode::Connected) {
      if (mode == WifiStatus::Mode::Connected || mode == WifiStatus::Mode::Wired)
        status.error.clear();
      status.mode = mode, status.ssid = ssid, status.address = addr;
    }
    if (!ap && Clock::now() - lastList > 2s) {
      networks = visible();
      lastList = Clock::now();
    }
  }

  std::vector<WifiNetwork> visible() const {
    std::vector<WifiNetwork> out;
    const GPtrArray *aps = nm_device_wifi_get_access_points(NM_DEVICE_WIFI(device));
    for (guint i = 0; aps && i < aps->len; i++) {
      auto *a = NM_ACCESS_POINT(g_ptr_array_index(aps, i));
      std::string ssid = ssid_of(nm_access_point_get_ssid(a));
      if (ssid.empty())
        continue;
      int strength = nm_access_point_get_strength(a);
      bool secure = nm_access_point_get_wpa_flags(a) || nm_access_point_get_rsn_flags(a) ||
                    (nm_access_point_get_flags(a) & NM_802_11_AP_FLAGS_PRIVACY);
      auto it = std::find_if(out.begin(), out.end(), [&](auto &n) { return n.ssid == ssid; });
      if (it == out.end())
        out.push_back({std::move(ssid), strength, secure});
      else
        it->strength = std::max(it->strength, strength);
    }
    std::sort(out.begin(), out.end(), [](auto &a, auto &b) { return a.strength > b.strength; });
    return out;
  }

  void deactivate(NMActiveConnection *ac) {
    auto done = std::make_shared<bool>(false);
    nm_client_deactivate_connection_async(
        client, ac, nullptr,
        [](GObject *src, GAsyncResult *res, gpointer data) {
          std::unique_ptr<std::shared_ptr<bool>> flag(static_cast<std::shared_ptr<bool> *>(data));
          nm_client_deactivate_connection_finish(NM_CLIENT(src), res, nullptr);
          **flag = true;
        },
        new std::shared_ptr<bool>(done));
    pump([&] { return *done; }, 5000ms);
  }

  void forget(std::string_view id) {
    std::vector<NMRemoteConnection *> matches;
    const GPtrArray *conns = nm_client_get_connections(client);
    for (guint i = 0; conns && i < conns->len; i++) {
      auto *c = NM_REMOTE_CONNECTION(g_ptr_array_index(conns, i));
      if (nm_connection_get_id(NM_CONNECTION(c)) == id)
        matches.push_back(NM_REMOTE_CONNECTION(g_object_ref(c)));
    }
    for (auto *c : matches) {
      auto done = std::make_shared<bool>(false);
      nm_remote_connection_delete_async(
          c, nullptr,
          [](GObject *src, GAsyncResult *res, gpointer data) {
            std::unique_ptr<std::shared_ptr<bool>> flag(static_cast<std::shared_ptr<bool> *>(data));
            nm_remote_connection_delete_finish(NM_REMOTE_CONNECTION(src), res, nullptr);
            **flag = true;
          },
          new std::shared_ptr<bool>(done));
      pump([&] { return *done; }, 5000ms);
      g_object_unref(c);
    }
  }

  NMActiveConnection *activate(NMConnection *conn, bool temporary) {
    struct Pending {
      bool done = false, abandoned = false;
      NMActiveConnection *active = nullptr;
    };
    auto p = std::make_shared<Pending>();
    GVariantBuilder opts;
    g_variant_builder_init(&opts, G_VARIANT_TYPE_VARDICT);
    if (temporary)
      g_variant_builder_add(&opts, "{sv}", "persist", g_variant_new_string("volatile"));
    nm_client_add_and_activate_connection2(
        client, conn, device, nullptr, g_variant_builder_end(&opts), nullptr,
        [](GObject *src, GAsyncResult *res, gpointer data) {
          std::unique_ptr<std::shared_ptr<Pending>> h(static_cast<std::shared_ptr<Pending> *>(data));
          Pending &q = **h;
          GError *err = nullptr;
          GVariant *out = nullptr;
          q.active = nm_client_add_and_activate_connection2_finish(NM_CLIENT(src), res, &out, &err);
          if (out)
            g_variant_unref(out);
          if (err) {
            LOG("WiFi", "Activation failed: %s", err->message);
            g_error_free(err);
          }
          if (q.abandoned && q.active)
            g_clear_object(&q.active);
          q.done = true;
        },
        new std::shared_ptr<Pending>(p));
    g_object_unref(conn);
    if (!pump([&] { return p->done; }, 15000ms) || !p->active) {
      p->abandoned = true;
      return nullptr;
    }
    auto state = [&] { return nm_active_connection_get_state(p->active); };
    pump(
        [&] {
          return state() == NM_ACTIVE_CONNECTION_STATE_ACTIVATED || state() >= NM_ACTIVE_CONNECTION_STATE_DEACTIVATING;
        },
        30000ms);
    if (state() != NM_ACTIVE_CONNECTION_STATE_ACTIVATED) {
      deactivate(p->active);
      g_clear_object(&p->active);
    }
    return p->active;
  }

  void start_setup() {
    nm_device_wifi_request_scan_async(NM_DEVICE_WIFI(device), nullptr, nullptr, nullptr);
    pump([] { return false; }, 4000ms);
    {
      std::lock_guard lock(mutex);
      networks = visible();
    }
    std::error_code ec;
    std::filesystem::create_directories(kDnsFile.parent_path(), ec);
    if (!write_file(kDnsFile, "address=/#/10.42.0.1\n"))
      LOG("WiFi", "Cannot write %s (are you root?)", kDnsFile.c_str());
    std::string pw = ap_password();
    ap = activate(wireless(kApId, setupSsid, pw, true), true);
    if (ap) {
      LOG("WiFi", "Setup network \"%s\" is up, password %s", setupSsid.c_str(), pw.c_str());
    } else {
      std::filesystem::remove(kDnsFile, ec);
      offlineSince = Clock::now();
    }
  }

  void stop_setup(bool stale) {
    std::error_code ec;
    std::filesystem::remove(kDnsFile, ec);
    if (ap) {
      deactivate(ap);
      g_clear_object(&ap);
    }
    if (!stale)
      return;
    const GPtrArray *conns = nm_client_get_active_connections(client);
    std::vector<NMActiveConnection *> old;
    for (guint i = 0; conns && i < conns->len; i++)
      if (auto *c = NM_ACTIVE_CONNECTION(g_ptr_array_index(conns, i)); is_ap(c))
        old.push_back(NM_ACTIVE_CONNECTION(g_object_ref(c)));
    for (auto *c : old) {
      deactivate(c);
      g_object_unref(c);
    }
  }

  void connect(const Request &req) {
    set(WifiStatus::Mode::Connecting);
    {
      std::lock_guard lock(mutex);
      status.ssid = req.ssid;
    }
    LOG("WiFi", "Joining \"%s\"", req.ssid.c_str());
    stop_setup(false);
    forget(req.ssid);
    if (NMActiveConnection *ac = activate(wireless(req.ssid.c_str(), req.ssid, req.password, false), false)) {
      LOG("WiFi", "Connected to \"%s\"", req.ssid.c_str());
      g_object_unref(ac);
      offlineSince = Clock::now();
      return set(WifiStatus::Mode::Connected);
    }
    forget(req.ssid);
    set(WifiStatus::Mode::Offline, "Could not join \"" + req.ssid + "\". Check the password and try again.");
    offlineSince = Clock::now() - kGrace;
  }
};

Wifi::Wifi(std::string setupSsid) : impl_(std::make_unique<Impl>(std::move(setupSsid))) {}

Wifi::~Wifi() = default;

WifiStatus Wifi::status() const {
  std::lock_guard lock(impl_->mutex);
  return impl_->status;
}

std::vector<WifiNetwork> Wifi::networks() const {
  std::lock_guard lock(impl_->mutex);
  return impl_->networks;
}

std::string Wifi::setup_ssid() const { return impl_->setupSsid; }

void Wifi::join(std::string ssid, std::string password) {
  std::lock_guard lock(impl_->mutex);
  impl_->request = Request{std::move(ssid), std::move(password)};
}

void Wifi::rescan() {
  std::lock_guard lock(impl_->mutex);
  impl_->scanWanted = true;
}
