#include "network/wifi.hpp"

#include "crypto.hpp"
#include "hal/net.hpp"

#include <NetworkManager.h>
#include <condition_variable>
#include <cstring>
#include <sys/socket.h>
#include <utility>

namespace {

constexpr const char *kApId = "airplay-setup-ap";
constexpr const char *kApSsid = "Linux Airplay Receiver";
const std::filesystem::path kDnsFile = "/etc/NetworkManager/dnsmasq-shared.d/captive.conf";

struct Credentials {
  std::string ssid, password;
};

template <class Done> bool pump(Done done, int timeoutMs) {
  auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
  while (!done()) {
    if (std::chrono::steady_clock::now() > end)
      return false;
    g_main_context_iteration(nullptr, FALSE);
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return true;
}

std::string url_decode(std::string_view s) {
  std::string out;
  for (size_t i = 0; i < s.size(); i++) {
    if (s[i] == '+')
      out += ' ';
    else if (s[i] == '%' && i + 2 < s.size() && !from_hex(s.substr(i + 1, 2)).empty())
      out += char(from_hex(s.substr(i + 1, 2))[0]), i += 2;
    else
      out += s[i];
  }
  return out;
}

std::string html_escape(std::string_view s) {
  std::string out;
  for (char c : s) {
    switch (c) {
    case '&': out += "&amp;"; break;
    case '<': out += "&lt;"; break;
    case '>': out += "&gt;"; break;
    case '"': out += "&quot;"; break;
    default: out += c;
    }
  }
  return out;
}

std::string form_field(std::string_view body, std::string_view key) {
  for (size_t at = 0; at <= body.size();) {
    size_t end = std::min(body.find('&', at), body.size());
    std::string_view pair = body.substr(at, end - at);
    if (pair.size() > key.size() && pair.substr(0, key.size()) == key && pair[key.size()] == '=')
      return url_decode(pair.substr(key.size() + 1));
    at = end + 1;
  }
  return {};
}

class CaptivePortal {
public:
  explicit CaptivePortal(std::vector<std::string> ssids)
      : ssids_(std::move(ssids)), http_([this](int fd) { serve(fd); }, 80) {
    if (!http_.ok())
      LOG("WiFi", "Cannot listen on port 80 for the setup page (are you root?)");
  }

  std::optional<Credentials> wait(std::chrono::milliseconds t) {
    std::unique_lock lock(mutex_);
    cv_.wait_for(lock, t, [this] { return creds_.has_value(); });
    return std::exchange(creds_, std::nullopt);
  }

private:
  std::vector<std::string> ssids_;
  std::mutex mutex_;
  std::condition_variable cv_;
  std::optional<Credentials> creds_;
  TcpServer http_;

  void serve(int fd) {
    std::string req;
    char buf[2048];
    size_t need = std::string::npos;
    while (req.size() < 16384 && (need == std::string::npos || req.size() < need)) {
      ssize_t n = recv(fd, buf, sizeof buf, 0);
      if (n <= 0)
        break;
      req.append(buf, size_t(n));
      if (size_t head = req.find("\r\n\r\n"); head != std::string::npos && need == std::string::npos) {
        size_t cl = req.find("Content-Length:");
        need = head + 4 + (cl < head ? size_t(std::atoi(req.c_str() + cl + 15)) : 0);
      }
    }
    std::string html;
    if (req.starts_with("POST /configure")) {
      std::string_view body = std::string_view(req).substr(std::min(req.find("\r\n\r\n") + 4, req.size()));
      Credentials c{form_field(body, "ssid"), form_field(body, "password")};
      if (!c.ssid.empty()) {
        LOG("WiFi", "Received credentials for \"%s\"", c.ssid.c_str());
        html = "<h3>Saved. Connecting to " + html_escape(c.ssid) + "&hellip;</h3>";
        std::lock_guard lock(mutex_);
        creds_ = std::move(c);
        cv_.notify_one();
      }
    }
    if (html.empty()) {
      html = "<h2>AirPlay Receiver Setup</h2><form action=\"/configure\" method=\"POST\"><label>Network</label>"
             "<select name=\"ssid\">";
      for (auto &s : ssids_)
        html += "<option value=\"" + html_escape(s) + "\">" + html_escape(s) + "</option>";
      html += "</select><label>Password</label><input type=\"password\" name=\"password\">"
              "<input type=\"submit\" value=\"Connect\"></form>";
    }
    html = "<!DOCTYPE html><html><head><meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
           "<style>body{font-family:sans-serif;padding:20px}select,input{display:block;width:100%;padding:10px;"
           "margin:6px 0 15px;box-sizing:border-box}</style></head><body>" +
           html + "</body></html>";
    std::string resp =
        "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nContent-Length: " + std::to_string(html.size()) +
        "\r\nConnection: close\r\n\r\n" + html;
    send_all(fd, view(resp));
  }
};

NMDevice *wifi_device(NMClient *client) {
  const char *want = std::getenv("AIRPLAY_WIFI_IFACE");
  const GPtrArray *devices = nm_client_get_devices(client);
  for (guint i = 0; devices && i < devices->len; i++) {
    auto *d = NM_DEVICE(g_ptr_array_index(devices, i));
    if (NM_IS_DEVICE_WIFI(d) && (!want || g_strcmp0(nm_device_get_iface(d), want) == 0))
      return d;
  }
  return nullptr;
}

bool connected(NMDevice *device) {
  NMActiveConnection *ac = nm_device_get_active_connection(device);
  return nm_device_get_state(device) == NM_DEVICE_STATE_ACTIVATED && ac &&
         g_strcmp0(nm_active_connection_get_id(ac), kApId) != 0;
}

std::vector<std::string> visible_ssids(NMDevice *device) {
  std::vector<std::string> out;
  const GPtrArray *aps = nm_device_wifi_get_access_points(NM_DEVICE_WIFI(device));
  for (guint i = 0; aps && i < aps->len; i++) {
    gsize n = 0;
    GBytes *raw = nm_access_point_get_ssid(NM_ACCESS_POINT(g_ptr_array_index(aps, i)));
    auto *data = raw ? static_cast<const char *>(g_bytes_get_data(raw, &n)) : nullptr;
    std::string ssid(data ? data : "", n);
    if (!ssid.empty() && std::find(out.begin(), out.end(), ssid) == out.end())
      out.push_back(std::move(ssid));
  }
  return out;
}

void deactivate(NMClient *client, NMActiveConnection *ac) {
  auto done = std::make_shared<bool>(false);
  nm_client_deactivate_connection_async(
      client, ac, nullptr,
      [](GObject *src, GAsyncResult *res, gpointer data) {
        std::unique_ptr<std::shared_ptr<bool>> flag(static_cast<std::shared_ptr<bool> *>(data));
        nm_client_deactivate_connection_finish(NM_CLIENT(src), res, nullptr);
        **flag = true;
      },
      new std::shared_ptr<bool>(done));
  pump([&] { return *done; }, 5000);
}

void cleanup_stale(NMClient *client) {
  std::error_code ec;
  std::filesystem::remove(kDnsFile, ec);
  std::vector<NMActiveConnection *> stale;
  const GPtrArray *conns = nm_client_get_active_connections(client);
  for (guint i = 0; conns && i < conns->len; i++) {
    auto *c = NM_ACTIVE_CONNECTION(g_ptr_array_index(conns, i));
    if (g_strcmp0(nm_active_connection_get_id(c), kApId) == 0)
      stale.push_back(NM_ACTIVE_CONNECTION(g_object_ref(c)));
  }
  for (auto *c : stale) {
    deactivate(client, c);
    g_object_unref(c);
  }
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

NMActiveConnection *activate(NMClient *client, NMDevice *device, NMConnection *conn, bool temporary) {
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
  if (!pump([&] { return p->done; }, 15000) || !p->active) {
    p->abandoned = true;
    return nullptr;
  }
  auto state = [&] { return nm_active_connection_get_state(p->active); };
  pump(
      [&] {
        return state() == NM_ACTIVE_CONNECTION_STATE_ACTIVATED || state() >= NM_ACTIVE_CONNECTION_STATE_DEACTIVATING;
      },
      30000);
  if (state() != NM_ACTIVE_CONNECTION_STATE_ACTIVATED) {
    deactivate(client, p->active);
    g_clear_object(&p->active);
  }
  return p->active;
}

std::string ap_password() {
  auto file = data_dir() / "setup-ap-password";
  auto pw = read_file(file).value_or("");
  if (pw.size() < 8) {
    pw = to_hex(random_bytes(12));
    write_file(file, pw, true);
  }
  return pw;
}

}

bool wifi_onboard(const std::function<bool()> &stopRequested) {
  GError *err = nullptr;
  NMClient *client = nm_client_new(nullptr, &err);
  if (!client) {
    LOG("WiFi", "NetworkManager unavailable: %s", err->message);
    g_error_free(err);
    return true;
  }
  NMDevice *device = wifi_device(client);
  bool keepRunning = true;
  while (device && !connected(device) && (keepRunning = !stopRequested())) {
    cleanup_stale(client);
    auto ssids = visible_ssids(device);
    std::error_code ec;
    std::filesystem::create_directories(kDnsFile.parent_path(), ec);
    if (!write_file(kDnsFile, "address=/#/10.42.0.1\n"))
      LOG("WiFi", "Cannot write %s (are you root?)", kDnsFile.c_str());
    std::string pw = ap_password();
    NMActiveConnection *ap = activate(client, device, wireless(kApId, kApSsid, pw, true), true);
    if (!ap) {
      std::filesystem::remove(kDnsFile, ec);
      break;
    }
    LOG("WiFi", "Setup network \"%s\" is up, password %s", kApSsid, pw.c_str());
    std::optional<Credentials> creds;
    {
      CaptivePortal portal(std::move(ssids));
      while (!creds && (keepRunning = !stopRequested())) {
        creds = portal.wait(std::chrono::milliseconds(100));
        g_main_context_iteration(nullptr, FALSE);
      }
    }
    deactivate(client, ap);
    g_object_unref(ap);
    std::filesystem::remove(kDnsFile, ec);
    if (!creds)
      break;
    if (NMActiveConnection *ac =
            activate(client, device, wireless(creds->ssid.c_str(), creds->ssid, creds->password, false), false)) {
      LOG("WiFi", "Connected to \"%s\"", creds->ssid.c_str());
      g_object_unref(ac);
    }
  }
  g_object_unref(client);
  return keepRunning;
}
