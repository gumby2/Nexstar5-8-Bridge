#include "network_services.h"

#include "bluetooth_services.h"
#include "logging.h"
#include "lx200_protocol.h"
#include "settings.h"

#include <string.h>

#if defined(ESP8266)
ESP8266WebServer *webServer = nullptr;
ESP8266WebServer *alpacaServer = nullptr;
ESP8266WebServer *activeServer = nullptr;
#else
AsyncWebCompatServer *webServer = nullptr;
AsyncWebCompatServer *alpacaServer = nullptr;
thread_local AsyncWebCompatServer *activeServer = nullptr;
#endif

WiFiUDP discoveryUdp;
WiFiServer *lx200ServerPtr = nullptr;
WiFiClient lx200Client;
bool lx200WifiClientConnected = false;

WiFiServer *stellariumServerPtr = nullptr;
WiFiClient stellariumClient;
bool stellariumClientConnected = false;
unsigned long stellariumLastRxMs = 0;
unsigned long stellariumLastTxMs = 0;
uint32_t stellariumRxPackets = 0;
uint32_t stellariumTxPackets = 0;
uint32_t stellariumBadPackets = 0;

WiFiServer *telnetServerPtr = nullptr;
WiFiServer tinySetupServer(80);
WiFiClient telnetClient;
bool telnetClientConnected = false;
bool telnetAuthenticated = false;
String telnetLine = "";
bool telnetLastWasCR = false;
unsigned long telnetLastRxMs = 0;
uint32_t telnetRxCommands = 0;
uint32_t telnetAuthFailures = 0;
bool telnetLiveLogEnabled = true;
uint32_t telnetLiveLogLines = 0;
String telnetPendingConfirmCommand = "";
String telnetPendingConfirmDescription = "";
bool telnetMonitorActive = false;
bool telnetMonitorSavedLiveLog = true;
unsigned long telnetMonitorLastDrawMs = 0;
unsigned long telnetMonitorRefreshMs = 2000;
bool telnetTasksActive = false;
bool telnetTasksSavedLiveLog = true;
unsigned long telnetTasksLastDrawMs = 0;
unsigned long telnetTasksRefreshMs = 5000;
unsigned long telnetTasksLastIdle0 = 0;
unsigned long telnetTasksLastIdle1 = 0;
unsigned long telnetTasksLastRuntimeTotal = 0;
unsigned long telnetTasksLastLoadMs = 0;
int telnetTasksCpuLoadPct = -1;

bool restartPending = false;
unsigned long restartAtMs = 0;
bool apRestartPending = false;
unsigned long apRestartAtMs = 0;
bool staConnected = false;
bool apRunning = false;
bool wifiRuntimeEnabled = true;
String wifiModeText = "AP";
String lastWifiStatus = "AP fallback";
String startupModeSource = "saved settings";
int startupModePinUsed = -1;

const unsigned long WIFI_CONNECT_TIMEOUT_MS = 10000UL;
static const uint8_t STA_RECOVERY_MAX_ATTEMPTS = 5;
static const unsigned long STA_RECOVERY_WINDOW_MS = 60000UL;
static const unsigned long STA_RECOVERY_RETRY_DELAY_MS = 2000UL;
static bool staRecoveryActive = false;
static unsigned long staRecoveryDeadlineMs = 0;
static unsigned long staRecoveryNextRetryMs = 0;
static uint8_t staRecoveryAttempts = 0;
static unsigned long staRecoveryWindowStartedMs = 0;
static bool staInitialConnectPending = false;

#if defined(ESP32)
uint32_t staDisconnectEvents = 0;
uint8_t lastStaDisconnectReason = 0;
unsigned long lastStaDisconnectMs = 0;
static bool wifiEventDiagnosticsRegistered = false;

static void wifiEventDiagnostics(WiFiEvent_t event, WiFiEventInfo_t info) {
  switch (event) {
    case ARDUINO_EVENT_WIFI_STA_DISCONNECTED: {
      const uint8_t reason = info.wifi_sta_disconnected.reason;
      staDisconnectEvents++;
      lastStaDisconnectReason = reason;
      lastStaDisconnectMs = millis();
      Serial.printf("[WIFI_EVENT] STA_DISCONNECTED reason=%u name=%s t=%lu heap=%u min=%u\n",
                    (unsigned)reason,
                    WiFi.STA.disconnectReasonName((wifi_err_reason_t)reason),
                    lastStaDisconnectMs,
                    ESP.getFreeHeap(),
                    ESP.getMinFreeHeap());
      break;
    }
    case ARDUINO_EVENT_WIFI_STA_GOT_IP:
      Serial.printf("[WIFI_EVENT] STA_GOT_IP t=%lu ip=%s heap=%u\n",
                    millis(),
                    WiFi.localIP().toString().c_str(),
                    ESP.getFreeHeap());
      break;
    default:
      break;
  }
}

static void registerWifiEventDiagnostics() {
  if (wifiEventDiagnosticsRegistered) return;
  WiFi.onEvent(wifiEventDiagnostics);
  wifiEventDiagnosticsRegistered = true;
}
#endif

#define GPIO_STARTUP_MODE_ENABLED 1
#define GPIO_STARTUP_ACTIVE_LOW 1
#define GPIO_STARTUP_FULL_WIFI_PIN 32
#define GPIO_STARTUP_BT_WEB_PIN 33
#define GPIO_STARTUP_BT_TELNET_PIN 25
#define GPIO_STARTUP_SAMPLE_DELAY_MS 75

extern const char* FW_NAME;
extern const char* FW_VERSION;
const uint16_t HTTP_WEB_PORT = 80;
const uint16_t ALPACA_DISCOVERY_PORT = 32227;
extern String runtimeApSsid();
extern bool savePersistentSettings();
extern bool syncTimeFromNTP(bool forceLog);
extern void serviceNtpSync();
extern void handleStellariumPacket(uint8_t *pkt, uint16_t len);
extern void sendStellariumPosition();
extern void markPositionDemand(const char* reason);
extern void telnetDrawMonitor(Print &out);
extern void telnetStopMonitor(Print &out);
extern void telnetDrawTasks(Print &out);
extern void telnetStopTasks(Print &out);
extern void telnetExecuteCommand(String line, Print &out);

static WiFiServer& lx200Server() {
  return *lx200ServerPtr;
}

static WiFiServer& stellariumServer() {
  return *stellariumServerPtr;
}

static WiFiServer& telnetServer() {
  return *telnetServerPtr;
}

class TelnetCRLFPrint : public Print {
public:
  explicit TelnetCRLFPrint(Print &wrapped) : out(wrapped), lastWasCR(false) {}

  size_t write(uint8_t b) override {
    size_t n = 0;
    if (b == '\n' && !lastWasCR) {
      n += out.write('\r');
    }
    n += out.write(b);
    lastWasCR = (b == '\r');
    if (b != '\r' && b != '\n') lastWasCR = false;
    return n;
  }

  size_t write(const uint8_t *buffer, size_t size) override {
    size_t n = 0;
    for (size_t i = 0; i < size; i++) n += write(buffer[i]);
    return n;
  }

private:
  Print &out;
  bool lastWasCR;
};

static uint16_t readLE16Network(const uint8_t *p) {
  return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

void serviceHttpServers() {
#if defined(ESP32)
  // PsychicHttp owns the asynchronous listener and request callbacks. The
  // compatibility object keeps the existing route handlers source-compatible
  // while avoiding any main-loop handleClient/read/write work.
  return;
#else
  if (bridgeMode != BRIDGE_MODE_WIFI_FULL) return;

  if (webServer) {
    activeServer = webServer;
    webServer->handleClient();
  }
  if (alpacaServer) {
    activeServer = alpacaServer;
    alpacaServer->handleClient();
  }
#endif
}

void serviceNetworkClients() {
  if (bridgeMode == BRIDGE_MODE_WIFI_FULL) {
    handleAlpacaDiscovery();
    handleLX200Server();
    handleStellariumServer();
    serviceTelnetConsole();
    return;
  }

  serviceTelnetConsole();
}

void serviceNetworkDuringMountWait() {
  // Do not re-enter HTTP, LX200, Stellarium, Alpaca, Telnet, or NTP handlers
  // from inside a serialized UART transaction. Re-entry can nest request
  // handling and turn a bounded mount timeout into a network stall. The main
  // loop services those handlers between mount transactions.
  yield();
}

bool parseIpAddress(const String &s, IPAddress &ip) {
  int parts[4] = {0, 0, 0, 0};
  int part = 0;
  String cur = "";

  for (unsigned int i = 0; i <= s.length(); i++) {
    char c = (i < s.length()) ? s[i] : '.';
    if (c == '.') {
      if (cur.length() == 0 || part > 3) return false;
      int v = cur.toInt();
      if (v < 0 || v > 255) return false;
      parts[part++] = v;
      cur = "";
    } else if (c >= '0' && c <= '9') {
      cur += c;
    } else {
      return false;
    }
  }

  if (part != 4) return false;
  ip = IPAddress(parts[0], parts[1], parts[2], parts[3]);
  return true;
}

String wifiStatusCodeText(wl_status_t st) {
  switch (st) {
    case WL_IDLE_STATUS: return "IDLE";
    case WL_NO_SSID_AVAIL: return "NO_SSID_AVAIL";
    case WL_SCAN_COMPLETED: return "SCAN_COMPLETED";
    case WL_CONNECTED: return "CONNECTED";
    case WL_CONNECT_FAILED: return "CONNECT_FAILED";
    case WL_CONNECTION_LOST: return "CONNECTION_LOST";
    case WL_DISCONNECTED: return "DISCONNECTED";
    default: return "UNKNOWN(" + String((int)st) + ")";
  }
}

void scheduleRestart(const String &reason) {
  restartPending = true;
  restartAtMs = millis() + 1500;
  LOGW("Restart scheduled: %s", reason.c_str());
}

void scheduleApRestart(const String &reason) {
  apRestartPending = true;
  apRestartAtMs = millis() + 1500;
  LOG_WIFI_W("Soft AP restart scheduled: %s", reason.c_str());
}

void serviceRestart() {
  if (apRestartPending && millis() >= apRestartAtMs) {
    apRestartPending = false;
    LOG_WIFI_W("Restarting soft AP now to apply AP settings");
#if defined(ESP32)
    WiFi.softAPdisconnect(true);
    apRunning = false;
    startFallbackAP();
#endif
  }

  if (restartPending && millis() >= restartAtMs) {
    LOGW("Restarting now to apply network/server configuration");
    stopBluetoothService();
    ESP.restart();
  }
}

void runtimeWifiOff() {
#if defined(ESP32)
  setBluetoothTinyWebRuntimeEnabled(false);
  wifiRuntimeEnabled = false;

  if (telnetClient) telnetClient.stop();
  telnetClientConnected = false;
  telnetAuthenticated = false;
  telnetLine = "";
  telnetLastWasCR = false;

  WiFi.disconnect(true, true);
  WiFi.softAPdisconnect(true);
  WiFi.mode(WIFI_OFF);

  apRunning = false;
  staConnected = false;
  wifiModeText = "WiFi runtime OFF";
  lastWifiStatus = "WiFi runtime OFF from serial command";
  Serial.println("WiFi runtime OFF: AP/STA/tiny web stopped. Bluetooth SPP remains active.");
  Serial.printf("Free heap after WiFi off: %u bytes\n", ESP.getFreeHeap());
#if defined(ESP32)
  Serial.printf("Min free heap after WiFi off: %u bytes\n", ESP.getMinFreeHeap());
#endif
#else
  Serial.println("WiFi runtime OFF is only implemented for ESP32 in this build.");
#endif
}

void runtimeWifiOn() {
#if defined(ESP32)
  if (bridgeMode != BRIDGE_MODE_BT_MIN_WEB) {
    Serial.println("wifi on runtime restore is intended for BT mode only.");
    return;
  }

  wifiRuntimeEnabled = true;
  setBluetoothTinyWebRuntimeEnabled(btLiteBootWebEnabled);

  Serial.println("WiFi runtime ON: restoring saved BT WiFi mode...");
  WiFi.persistent(false);
  WiFi.disconnect(true, true);
  WiFi.softAPdisconnect(true);
  WiFi.mode(WIFI_OFF);

  setupWiFiFromSavedConfig();
  if (btLiteBootWebEnabled) {
    tinySetupServer.begin();
    Serial.println("[BT_MIN] tiny setup web server restored by wifi on");
  } else {
    Serial.println("[BT_MIN] tiny setup web server remains disabled by saved Telnet-only option");
  }
  startTelnetConsoleServer("BT wifi on");

  wifiModeText = String("BT runtime WiFi + ") + wifiModeText;
  lastWifiStatus = String("BT runtime WiFi restored. ") + lastWifiStatus;
  Serial.printf("WiFi runtime ON: mode=%s AP=%s APIP=%s STAIP=%s\n",
                wifiModeText.c_str(),
                runtimeApSsid().c_str(),
                WiFi.softAPIP().toString().c_str(),
                WiFi.localIP().toString().c_str());
  Serial.printf("Free heap after WiFi on: %u bytes\n", ESP.getFreeHeap());
#if defined(ESP32)
  Serial.printf("Min free heap after WiFi on: %u bytes\n", ESP.getMinFreeHeap());
#endif
#else
  Serial.println("WiFi runtime ON is only implemented for ESP32 in this build.");
#endif
}

const char* bridgeModeName() {
  return bridgeMode == BRIDGE_MODE_BT_MIN_WEB ? "Bluetooth only" : "Full WiFi web";
}

static bool readStartupModePinActive(int pin) {
#if defined(ESP32)
  if (!GPIO_STARTUP_MODE_ENABLED) return false;
  if (pin < 0) return false;
  pinMode(pin, INPUT_PULLUP);
  delay(GPIO_STARTUP_SAMPLE_DELAY_MS);
  int v = digitalRead(pin);
#if GPIO_STARTUP_ACTIVE_LOW
  return v == LOW;
#else
  return v == HIGH;
#endif
#else
  return false;
#endif
}

void applyGpioStartupModeOverride() {
#if defined(ESP32)
  if (!GPIO_STARTUP_MODE_ENABLED) {
    startupModeSource = "saved settings";
    startupModePinUsed = -1;
    return;
  }

  if (readStartupModePinActive(GPIO_STARTUP_FULL_WIFI_PIN)) {
    bridgeMode = BRIDGE_MODE_WIFI_FULL;
    btLiteBootWebEnabled = true;
    setBluetoothTinyWebRuntimeEnabled(true);
    startupModeSource = "GPIO force Full WiFi";
    startupModePinUsed = GPIO_STARTUP_FULL_WIFI_PIN;
    Serial.printf("[BOOT] GPIO startup override: GPIO%d active -> Full WiFi web mode\n", startupModePinUsed);
    return;
  }

  if (readStartupModePinActive(GPIO_STARTUP_BT_WEB_PIN)) {
    bridgeMode = BRIDGE_MODE_BT_MIN_WEB;
    btLiteBootWebEnabled = true;
    setBluetoothTinyWebRuntimeEnabled(true);
    startupModeSource = "GPIO force BT + web";
    startupModePinUsed = GPIO_STARTUP_BT_WEB_PIN;
    Serial.printf("[BOOT] GPIO startup override: GPIO%d active -> BT + tiny web\n", startupModePinUsed);
    return;
  }

  if (readStartupModePinActive(GPIO_STARTUP_BT_TELNET_PIN)) {
    bridgeMode = BRIDGE_MODE_BT_MIN_WEB;
    btLiteBootWebEnabled = false;
    setBluetoothTinyWebRuntimeEnabled(false);
    startupModeSource = "GPIO force BT Telnet-only";
    startupModePinUsed = GPIO_STARTUP_BT_TELNET_PIN;
    Serial.printf("[BOOT] GPIO startup override: GPIO%d active -> BT Telnet-only\n", startupModePinUsed);
    return;
  }

  startupModeSource = "saved settings";
  startupModePinUsed = -1;
  Serial.println("[BOOT] GPIO startup override: no startup mode pin active; using saved settings");
#else
  startupModeSource = "saved settings";
  startupModePinUsed = -1;
#endif
}

String gpioStartupModeText() {
  String s;
#if defined(ESP32)
  s += "GPIO startup override: ";
  s += GPIO_STARTUP_MODE_ENABLED ? "enabled" : "disabled";
  s += "\n";
  s += "Startup mode source: ";
  s += startupModeSource;
  s += "\n";
  s += "Startup mode pin used: ";
  s += String(startupModePinUsed);
  s += "\n";
  s += "Pins active-low to GND: Full WiFi GPIO";
  s += String(GPIO_STARTUP_FULL_WIFI_PIN);
  s += ", BT+Web GPIO";
  s += String(GPIO_STARTUP_BT_WEB_PIN);
  s += ", BT Telnet-only GPIO";
  s += String(GPIO_STARTUP_BT_TELNET_PIN);
  s += "\n";
  s += "Priority if multiple pins are grounded: Full WiFi, then BT+Web, then BT Telnet-only\n";
#else
  s += "GPIO startup override: unavailable on this board\n";
#endif
  return s;
}

void startFallbackAP(bool apOnly) {
  if (!apRunning) {
#if defined(ESP32)
    WiFi.mode((staRuntimeDisabled || apOnly) ? WIFI_AP : WIFI_AP_STA);
#endif
    IPAddress ip;
    if (!parseIpAddress(apIp, ip)) {
      LOG_WIFI_W("Invalid AP IP '%s', using 192.168.4.1", apIp.c_str());
      ip = IPAddress(192, 168, 4, 1);
      apIp = "192.168.4.1";
    }

    IPAddress gw = ip;
    IPAddress mask(255, 255, 255, 0);
    bool cfgOk = WiFi.softAPConfig(ip, gw, mask);
    bool apOk = WiFi.softAP(runtimeApSsid().c_str(), apPass.length() ? apPass.c_str() : nullptr);
    apRunning = cfgOk && apOk;
    if (!apRunning) {
    LOG_WIFI_E("Fallback AP start FAILED: cfg=%d ap=%d ssid=%s ip=%s", cfgOk ? 1 : 0, apOk ? 1 : 0, runtimeApSsid().c_str(), apIp.c_str());
    }
  }
  LOG_WIFI_I("Fallback AP active: SSID=%s IP=%s running=%d", runtimeApSsid().c_str(), WiFi.softAPIP().toString().c_str(), apRunning ? 1 : 0);
}

bool connectConfiguredSTA() {
  staConnected = false;

  if (!staConfigured || staSsid.length() == 0) {
    lastWifiStatus = "No STA configured; AP fallback active";
    startFallbackAP(true);
    wifiModeText = "AP";
    return false;
  }

#if defined(ESP32)
  WiFi.setSleep(false);
  // Preserve the already-running AP. eraseap=true removes the AP radio
  // configuration on ESP32 even though the caller is only resetting STA
  // association, leaving apRunning true but no longer beaconing.
  WiFi.disconnect(false, false);
#endif

  LOG_WIFI_I("Scheduling STA connection to SSID '%s' passLen=%u", staSsid.c_str(), (unsigned)staPass.length());
  WiFi.begin(staSsid.c_str(), staPass.c_str());
  staInitialConnectPending = true;
  staRecoveryActive = true;
  staRecoveryAttempts = 1;
  staRecoveryWindowStartedMs = millis();
  staRecoveryDeadlineMs = staRecoveryWindowStartedMs + WIFI_CONNECT_TIMEOUT_MS;
  staRecoveryNextRetryMs = 0;
  lastWifiStatus = "STA connection pending";
  wifiModeText = apRunning ? "STA/AP connection pending" : "STA connection pending";
  // The result is reported by serviceWiFiRecovery(); returning false here
  // means only that it is not connected yet, not that the request failed.
  return false;
}

void setupWiFiFromSavedConfig() {
  loadWiFiConfig();

#if defined(ESP32)
  registerWifiEventDiagnostics();
  WiFi.persistent(false);
  WiFi.disconnect(true, true);
  WiFi.softAPdisconnect(true);
#endif

  apRunning = false;
  staConnected = false;
  staRecoveryActive = false;
  staRecoveryAttempts = 0;
  staRecoveryWindowStartedMs = 0;
  staRecoveryNextRetryMs = 0;
  staInitialConnectPending = false;

  if (!staRuntimeDisabled && staSsid.length() > 0) {
#if defined(ESP32)
    // A configured STA starts alone. The setup AP is a recovery network,
    // not a permanent second radio workload.
    WiFi.mode(WIFI_STA);
#endif
    apRunning = false;
    wifiModeText = "STA connection pending";
    lastWifiStatus = "Trying STA connection asynchronously";
    Serial.printf("[WIFI] STA connection scheduled at boot, AP recovery is off, SSID=%s\n", staSsid.c_str());

    connectConfiguredSTA();
    return;
  }

#if defined(ESP32)
  WiFi.mode(WIFI_AP);
#endif
  staConnected = false;
  apRunning = false;
  startFallbackAP(true);
  wifiModeText = "AP only";
  lastWifiStatus = String("AP-only mode: ") + WiFi.softAPIP().toString();
  Serial.printf("[WIFI] AP-only active, IP=%s\n", WiFi.softAPIP().toString().c_str());
}

void serviceWiFiRecovery() {
#if defined(ESP32)
  if (!wifiRuntimeEnabled || !staConfigured || staRuntimeDisabled) return;

  unsigned long nowMs = millis();
  if (staRecoveryActive) {
    if (WiFi.status() == WL_CONNECTED) {
      bool initialConnect = staInitialConnectPending;
      staInitialConnectPending = false;
      staRecoveryActive = false;
      staRecoveryAttempts = 0;
      staRecoveryWindowStartedMs = 0;
      staRecoveryNextRetryMs = 0;
      staConnected = true;
      lastWifiStatus = String(initialConnect ? "STA connected: " : "STA reconnected: ") + WiFi.localIP().toString();
      wifiModeText = apRunning ? "STA/AP" : "STA-only";
      saveLastStaIp(WiFi.localIP().toString());
      LOG_WIFI_I("STA connection succeeded: initial=%d IP=%s",
                 initialConnect ? 1 : 0,
                 WiFi.localIP().toString().c_str());
      if (!ntpEnabled) {
        ntpEnabled = true;
        bool ntpSaveOk = savePersistentSettings();
        LOG_TIME_I("STA connected: NTP automatically enabled and persistent save=%s",
                   ntpSaveOk ? "ok" : "failed");
      }
      syncTimeFromNTP(true);
      return;
    }

    if ((long)(nowMs - staRecoveryDeadlineMs) < 0) return;
    staRecoveryActive = false;
    staConnected = false;
    const bool initialConnect = staInitialConnectPending;
    staInitialConnectPending = false;
    LOG_WIFI_W("STA %s attempt %u/%u timed out; status=%s",
               initialConnect ? "initial" : "recovery",
               (unsigned)staRecoveryAttempts,
               (unsigned)STA_RECOVERY_MAX_ATTEMPTS,
               wifiStatusCodeText(WiFi.status()).c_str());
    if (staRecoveryAttempts >= STA_RECOVERY_MAX_ATTEMPTS &&
        staRecoveryWindowStartedMs != 0 &&
        (unsigned long)(nowMs - staRecoveryWindowStartedMs) <= STA_RECOVERY_WINDOW_MS) {
      // The fifth failed attempt is the threshold. Start the recovery AP,
      // preserve the STA configuration, and continue STA retries in AP+STA
      // mode so the upstream connection can still recover later.
      WiFi.disconnect(false, false);
      if (!apRunning) startFallbackAP(false);
      staRecoveryAttempts = 0;
      staRecoveryWindowStartedMs = nowMs;
      staRecoveryNextRetryMs = nowMs + STA_RECOVERY_RETRY_DELAY_MS;
      wifiModeText = "AP fallback; STA retry pending";
      lastWifiStatus = "STA unavailable after 5 attempts; AP fallback active";
      LOG_WIFI_W("STA fallback AP started after %u attempts in 60 seconds: AP=%s; STA retry continues",
                 (unsigned)STA_RECOVERY_MAX_ATTEMPTS,
                 WiFi.softAPIP().toString().c_str());
    } else {
      // Reset only the STA association. The AP is not involved until the
      // fifth failed attempt within the recovery window.
      WiFi.disconnect(false, false);
      staRecoveryNextRetryMs = nowMs + STA_RECOVERY_RETRY_DELAY_MS;
      lastWifiStatus = "STA retry pending: attempt " + String(staRecoveryAttempts + 1) +
                       "/" + String(STA_RECOVERY_MAX_ATTEMPTS);
    }
    return;
  }

  if (WiFi.status() == WL_CONNECTED) {
    if (!staConnected) {
      staConnected = true;
      staRecoveryAttempts = 0;
      staRecoveryWindowStartedMs = 0;
      staRecoveryNextRetryMs = 0;
      lastWifiStatus = String("STA connected: ") + WiFi.localIP().toString();
    }
    return;
  }

  staConnected = false;
  if (staRecoveryNextRetryMs != 0 && (long)(nowMs - staRecoveryNextRetryMs) < 0) return;

  if (staRecoveryWindowStartedMs == 0 ||
      (unsigned long)(nowMs - staRecoveryWindowStartedMs) > STA_RECOVERY_WINDOW_MS) {
    staRecoveryWindowStartedMs = nowMs;
    staRecoveryAttempts = 0;
  }

  // The AP threshold is evaluated after the fifth attempt times out. If a
  // loop delay pushed a retry beyond the window, start a fresh window.
  if (staRecoveryAttempts >= STA_RECOVERY_MAX_ATTEMPTS) {
    staRecoveryAttempts = 0;
    staRecoveryWindowStartedMs = nowMs;
  }

  if (WiFi.getMode() != (apRunning ? WIFI_AP_STA : WIFI_STA)) {
    WiFi.mode(apRunning ? WIFI_AP_STA : WIFI_STA);
  }
  WiFi.begin(staSsid.c_str(), staPass.c_str());
  staRecoveryAttempts++;
  staRecoveryActive = true;
  staRecoveryDeadlineMs = nowMs + WIFI_CONNECT_TIMEOUT_MS;
  staRecoveryNextRetryMs = 0;
  LOG_WIFI_I("STA recovery attempt %u/%u started for SSID '%s'",
             (unsigned)staRecoveryAttempts,
             (unsigned)STA_RECOVERY_MAX_ATTEMPTS,
             staSsid.c_str());
#endif
}

void allocateNetworkServiceObjects() {
#if defined(ESP8266)
  if (!webServer) webServer = new ESP8266WebServer(HTTP_WEB_PORT);
  if (!alpacaServer) alpacaServer = new ESP8266WebServer(ALPACA_PORT);
  if (!lx200ServerPtr) lx200ServerPtr = new WiFiServer(LX200_PORT);
  if (!stellariumServerPtr) stellariumServerPtr = new WiFiServer(STELLARIUM_PORT);
#else
  if (!webServer) webServer = new AsyncWebCompatServer(HTTP_WEB_PORT);
  if (!alpacaServer) alpacaServer = new AsyncWebCompatServer(ALPACA_PORT);
  if (!lx200ServerPtr) lx200ServerPtr = new WiFiServer(LX200_PORT);
  if (!stellariumServerPtr) stellariumServerPtr = new WiFiServer(STELLARIUM_PORT);
#endif
}

void startFullNetworkListeners() {
  Serial.printf("[BOOT] starting UDP/LX200/Stellarium listeners; Telnet=%s\n",
                telnetEnabled ? "enabled" : "disabled");
  discoveryUdp.begin(ALPACA_DISCOVERY_PORT);
  if (lx200ServerPtr) lx200Server().begin();
  if (stellariumServerPtr) stellariumServer().begin();
  if (telnetEnabled) {
    startTelnetConsoleServer("Full WiFi boot");
    Serial.printf("[BOOT] TCP/UDP listeners started; Telnet console port %u\n", TELNET_PORT);
  } else {
    Serial.println("[BOOT] TCP/UDP listeners started; Telnet console disabled by saved setting");
  }
}

void suspendNormalHttpServersForHttps() {
  if (webServer) {
#if defined(ESP32)
    webServer->end();
#else
    webServer->stop();
#endif
  }
  if (alpacaServer) {
#if defined(ESP32)
    alpacaServer->end();
#else
    alpacaServer->stop();
#endif
  }
  LOG_WEB_I("Normal HTTP and Alpaca listeners suspended for GPS Sync HTTPS handshake");
}

void resumeNormalHttpServersAfterHttps() {
  if (webServer) webServer->begin();
  if (alpacaServer) alpacaServer->begin();
  LOG_WEB_I("Normal HTTP and Alpaca listeners restored after GPS Sync HTTPS");
}

void startTinySetupServer() {
#if defined(ESP32)
  tinySetupServer.begin();
#endif
}

void handleAlpacaDiscovery() {
  int packetSize = discoveryUdp.parsePacket();
  if (!packetSize) return;

  char packet[96];
  int len = discoveryUdp.read(packet, sizeof(packet) - 1);
  if (len < 0) len = 0;
  packet[len] = 0;

  IPAddress remoteIp = discoveryUdp.remoteIP();
  uint16_t remotePort = discoveryUdp.remotePort();

  String response = "{\"AlpacaPort\":";
  response += String(ALPACA_PORT);
  response += "}";

  discoveryUdp.beginPacket(remoteIp, remotePort);
  discoveryUdp.write((const uint8_t*)response.c_str(), response.length());
  discoveryUdp.endPacket();

  LOGI("Alpaca discovery response sent to %s:%u", remoteIp.toString().c_str(), remotePort);
}

void handleLX200Server() {
  if (!lx200ServerPtr) return;

  if (!lx200Client || !lx200Client.connected()) {
    if (lx200WifiClientConnected) {
      LOGI("LX200/SkySafari WiFi client disconnected");
      lx200WifiClientConnected = false;
    }

    WiFiClient newClient = lx200Server().available();
    if (newClient) {
      lx200Client = newClient;
      lx200Client.setNoDelay(true);
      lx200WifiClientConnected = true;
      lx200WifiLastRxMs = 0;
      lx200WifiLastTxMs = 0;
      LOGI("LX200/SkySafari WiFi client connected from %s:%u",
           lx200Client.remoteIP().toString().c_str(),
           lx200Client.remotePort());
    }
    return;
  }

  int avail = lx200Client.available();
  if (avail > 0) {
    LOGD("LX200/SkySafari WiFi has %d byte(s) available", avail);
  }

  // Execute at most one complete command per pass. The parser has its own
  // byte budget so a client flood cannot monopolize the main loop.
  processLX200Stream(lx200Client, LX_SRC_WIFI);
}

void handleStellariumServer() {
  if (!stellariumServerPtr) return;

  if (!stellariumClient || !stellariumClient.connected()) {
    if (stellariumClientConnected) {
      LOG_STEL_I("Stellarium client disconnected");
      stellariumClientConnected = false;
    }

    WiFiClient newClient = stellariumServer().available();
    if (newClient) {
      stellariumClient = newClient;
      stellariumClientConnected = true;
      stellariumLastRxMs = 0;
      stellariumLastTxMs = 0;
      LOG_STEL_I("Stellarium client connected from %s:%u",
           stellariumClient.remoteIP().toString().c_str(),
           stellariumClient.remotePort());
      markPositionDemand("Stellarium connect");
      sendStellariumPosition();
    }
    return;
  }

  int avail = stellariumClient.available();
  if (avail > 0) {
    LOG_STEL_D("Stellarium client has %d byte(s) available", avail);
  }

  static uint8_t stellariumRxBuf[64];
  static uint8_t stellariumRxLen = 0;

  while (stellariumClient.available() > 0 && stellariumRxLen < sizeof(stellariumRxBuf)) {
    int ch = stellariumClient.read();
    if (ch < 0) break;
    stellariumRxBuf[stellariumRxLen++] = (uint8_t)ch;
  }

  uint8_t packetBudget = 1;
  while (packetBudget > 0 && stellariumRxLen >= 2) {
    packetBudget--;
    uint16_t len = readLE16Network(stellariumRxBuf);

    if (len < 4 || len > sizeof(stellariumRxBuf)) {
      stellariumBadPackets++;
      LOGW("Stellarium bad packet length %u; dropping client", len);
      stellariumClient.stop();
      stellariumClientConnected = false;
      stellariumRxLen = 0;
      return;
    }

    if (stellariumRxLen < len) {
      LOGD("Stellarium partial packet: have=%u need=%u", (unsigned)stellariumRxLen, len);
      return;
    }

    uint8_t pkt[64];
    memcpy(pkt, stellariumRxBuf, len);

    if (stellariumRxLen > len) {
      memmove(stellariumRxBuf, stellariumRxBuf + len, stellariumRxLen - len);
      stellariumRxLen -= len;
    } else {
      stellariumRxLen = 0;
    }

    handleStellariumPacket(pkt, len);
  }

  static unsigned long lastStellariumPositionMs = 0;
  if (millis() - lastStellariumPositionMs > 1000) {
    lastStellariumPositionMs = millis();
    sendStellariumPosition();
  }
}

void startTelnetConsoleServer(const char* reason) {
#if defined(ESP32)
  if (!telnetEnabled) {
    Serial.printf("[TELNET] console server not started; disabled by saved setting (%s)\n",
                  reason ? reason : "no reason");
    return;
  }
  if (!telnetServerPtr) telnetServerPtr = new WiFiServer(TELNET_PORT);
  telnetServer().begin();
  Serial.printf("[TELNET] console server started on port %u (%s)\n", TELNET_PORT, reason ? reason : "no reason");
#endif
}

void serviceTelnetConsole() {
#if defined(ESP32)
  if (!wifiRuntimeEnabled) return;
  if (!telnetEnabled) return;
  if (!telnetServerPtr) return;

  if (!telnetClient || !telnetClient.connected()) {
    if (telnetMonitorActive) {
      telnetMonitorActive = false;
      telnetLiveLogEnabled = telnetMonitorSavedLiveLog;
    }
    if (telnetTasksActive) {
      telnetTasksActive = false;
      telnetLiveLogEnabled = telnetTasksSavedLiveLog;
    }
    if (telnetClient) telnetClient.stop();
    WiFiClient nc = telnetServer().available();
    if (nc) {
      telnetClient = nc;
      telnetClientConnected = true;
      telnetAuthenticated = (telnetPassword.length() == 0);
      telnetLine = "";
      telnetLastWasCR = false;
      telnetMonitorActive = false;
      telnetTasksActive = false;
      telnetLastRxMs = millis();
      TelnetCRLFPrint telnetOut(telnetClient);
      telnetOut.println();
      telnetOut.printf("%s %s Telnet Console\n", FW_NAME, FW_VERSION);
      if (telnetAuthenticated) {
        telnetOut.println("Password disabled. Type help.");
        telnetOut.print("> ");
      } else {
        telnetOut.print("Password: ");
      }
      Serial.printf("[telnet] client connected on port %u\n", TELNET_PORT);
    }
    return;
  }

  TelnetCRLFPrint telnetOut(telnetClient);
  if (telnetAuthenticated && telnetMonitorActive && millis() - telnetMonitorLastDrawMs >= telnetMonitorRefreshMs) {
    telnetMonitorLastDrawMs = millis();
    telnetDrawMonitor(telnetOut);
  }
  if (telnetAuthenticated && telnetTasksActive && millis() - telnetTasksLastDrawMs >= telnetTasksRefreshMs) {
    telnetTasksLastDrawMs = millis();
    telnetDrawTasks(telnetOut);
  }

  uint8_t telnetByteBudget = 64;
  while (telnetClient.available() && telnetByteBudget-- > 0) {
    uint8_t ch = (uint8_t)telnetClient.read();

    if (ch == 255) {
      if (telnetClient.available()) telnetClient.read();
      if (telnetClient.available()) telnetClient.read();
      continue;
    }

    if (telnetMonitorActive) {
      if (ch == '\n' && telnetLastWasCR) {
        telnetLastWasCR = false;
        continue;
      }
      if (ch == 'q' || ch == 'Q' || ch == 3 || ch == '\r' || ch == '\n') {
        telnetLastWasCR = (ch == '\r');
        telnetStopMonitor(telnetOut);
        if (telnetClient && telnetClient.connected()) telnetOut.print("> ");
      } else {
        telnetLastWasCR = false;
      }
      continue;
    }

    if (telnetTasksActive) {
      if (ch == '\n' && telnetLastWasCR) {
        telnetLastWasCR = false;
        continue;
      }
      if (ch == 'q' || ch == 'Q' || ch == 3 || ch == '\r' || ch == '\n') {
        telnetLastWasCR = (ch == '\r');
        telnetStopTasks(telnetOut);
        if (telnetClient && telnetClient.connected()) telnetOut.print("> ");
      } else {
        telnetLastWasCR = false;
      }
      continue;
    }

    bool telnetEndOfLine = false;
    if (ch == '\r') {
      telnetEndOfLine = true;
      telnetLastWasCR = true;
    } else if (ch == '\n') {
      if (telnetLastWasCR) {
        telnetLastWasCR = false;
        continue;
      }
      telnetEndOfLine = true;
    } else {
      telnetLastWasCR = false;
    }

    if (telnetEndOfLine) {
      String line = telnetLine;
      telnetLine = "";
      line.trim();

      if (!telnetAuthenticated) {
        if (line == telnetPassword) {
          telnetAuthenticated = true;
          telnetOut.println();
          telnetOut.println("Authenticated. Type help.");
        } else {
          telnetAuthFailures++;
          telnetOut.println();
          telnetOut.println("Bad password. Closing.");
          telnetClient.stop();
          Serial.println("[telnet] bad password; client disconnected");
          return;
        }
      } else {
        telnetOut.println();
        telnetExecuteCommand(line, telnetOut);
      }

      if (telnetClient && telnetClient.connected()) telnetOut.print("> ");
      // A command may produce a large response. Leave additional input in
      // the socket for the next loop pass instead of executing a second
      // command in the same pass.
      return;
    }

    if (ch == 8 || ch == 127) {
      if (telnetLine.length() > 0) {
        telnetLine.remove(telnetLine.length() - 1);
      }
      continue;
    }

    if (ch >= 32 && ch <= 126) {
      if (telnetLine.length() < 160) {
        telnetLine += char(ch);
      }
    }
  }
#endif
}

bool lx200WifiClientActive() {
  return lx200Client && lx200Client.connected();
}

bool stellariumClientActive() {
  return stellariumClient && stellariumClient.connected();
}

String apIpAddressText() {
  return WiFi.softAPIP().toString();
}

String staIpAddressText() {
  return WiFi.localIP().toString();
}

int apClientCount() {
  return WiFi.softAPgetStationNum();
}
