#include "wifi_utils.h"
#include <DNSServer.h>
#include <WiFi.h>
#include <WiFiMulti.h>
#include <mutex>
#include <settings/settings_manager.h>

namespace wifi_utils {

static const char *AP_NAME = "MusicBox-Setup";
static constexpr uint32_t NO_WIFI_GRACE_MS = 25000; // brief dropouts shouldn't open the setup network
static constexpr uint32_t RETRY_MS = 30000, CONNECT_TIMEOUT_MS = 15000;
static constexpr uint32_t AP_LINGER_MS = 15000; // lets the setup page show the new address

static DNSServer g_dns;
static volatile bool g_apOn = false, g_scanRequested = false, g_connectRequested = false;
static std::mutex g_scanLock;
static String g_scanResult = "[]";
static bool g_scanning = false;

bool accessPointActive() { return g_apOn; }
String accessPointIp() { return WiFi.softAPIP().toString(); }

void requestScan() { g_scanRequested = true; }
void connectFirstSaved() { g_connectRequested = true; }

static void startAccessPoint() {
  WiFi.mode(WIFI_AP_STA);
  WiFi.softAP(AP_NAME);
  delay(100);
  g_dns.start(53, "*", WiFi.softAPIP());
  g_apOn = true;
  Serial.printf("[WIFI] Setup network %s open at %s\n", AP_NAME, WiFi.softAPIP().toString().c_str());
}

static void stopAccessPoint() {
  g_dns.stop();
  WiFi.softAPdisconnect(true);
  WiFi.mode(WIFI_STA);
  g_apOn = false;
  Serial.println("[WIFI] Setup network closed");
}

static void doScan() {
  g_scanning = true;
  int n = WiFi.scanNetworks();
  DynamicJsonDocument doc(4096);
  JsonArray list = doc.to<JsonArray>();
  for (int i = 0; i < n && i < 24; i++) {
    JsonObject o = list.createNestedObject();
    o["ssid"] = WiFi.SSID(i);
    o["rssi"] = WiFi.RSSI(i);
    o["open"] = WiFi.encryptionType(i) == WIFI_AUTH_OPEN;
  }
  WiFi.scanDelete();
  String json;
  serializeJson(doc, json);
  std::lock_guard<std::mutex> guard(g_scanLock);
  g_scanResult = json;
  g_scanning = false;
}

void scanJson(JsonObject out) {
  std::lock_guard<std::mutex> guard(g_scanLock);
  out["scanning"] = g_scanning || g_scanRequested;
  out["networks"] = serialized(g_scanResult);
}

void statusJson(JsonObject out) {
  bool up = WiFi.status() == WL_CONNECTED;
  out["connected"] = up;
  out["ap"] = (bool)g_apOn;
  if (up) {
    out["ssid"] = WiFi.SSID();
    out["ip"] = WiFi.localIP().toString();
    out["rssi"] = WiFi.RSSI();
  }
  if (g_apOn) {
    out["apName"] = AP_NAME;
    out["apIp"] = WiFi.softAPIP().toString();
    out["apClients"] = WiFi.softAPgetStationNum();
  }
}

static void waitForConnection() {
  uint32_t start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < CONNECT_TIMEOUT_MS) delay(100);
}

static void connectSaved(bool firstOnly) {
  auto networks = settings::manager.networks();
  if (networks.empty()) return;
  if (firstOnly) {
    WiFi.disconnect(false);
    delay(100);
    Serial.printf("[WIFI] Connecting to %s\n", networks[0].ssid.c_str());
    WiFi.begin(networks[0].ssid.c_str(), networks[0].password.c_str());
    waitForConnection();
    return;
  }
  WiFiMulti multi;
  for (auto &n : networks) multi.addAP(n.ssid.c_str(), n.password.c_str());
  multi.run(CONNECT_TIMEOUT_MS);
}

static void taskWifi(void *parameter) {
  (void)parameter;
  bool wasUp = false;
  uint32_t lastUp = millis(), connectedAt = 0, lastAttempt = 0;
  bool attempted = false;

  for (;;) {
    if (g_scanRequested) {
      g_scanRequested = false;
      doScan();
    }

    uint32_t now = millis();
    bool up = WiFi.status() == WL_CONNECTED;

    if (up) {
      if (!wasUp) {
        connectedAt = now;
        Serial.printf("[WIFI] Connected to %s, %s\n", WiFi.SSID().c_str(), WiFi.localIP().toString().c_str());
        configTzTime(settings::manager.timezone.c_str(), "pool.ntp.org", "time.nist.gov");
      }
      lastUp = now;
      if (g_apOn && now - connectedAt > AP_LINGER_MS) stopAccessPoint();
    } else {
      bool noNetworks = settings::manager.networks().empty();
      if (!g_apOn && (noNetworks || now - lastUp > NO_WIFI_GRACE_MS)) startAccessPoint();

      // Retrying disturbs the access point, so wait while someone is using it.
      bool free = !g_apOn || WiFi.softAPgetStationNum() == 0;
      if (!noNetworks && !g_connectRequested && (!attempted || (free && now - lastAttempt > RETRY_MS))) {
        attempted = true;
        connectSaved(false);
        lastAttempt = millis();
      }
    }
    wasUp = up;

    if (g_connectRequested) {
      g_connectRequested = false;
      connectSaved(true);
      lastAttempt = millis();
    }
    delay(200);
  }
}

void begin() {
  WiFi.setHostname("musicbox");
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false); // keeps the web page and streams responsive
  xTaskCreatePinnedToCore(taskWifi, "taskWifi", 5120, nullptr, 1, nullptr, 0);
}

} // namespace wifi_utils
