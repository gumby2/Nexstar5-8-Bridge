#include "mount_transport.h"

#include "logging.h"
#include "network_services.h"
#include "settings.h"
#include "slew_controller.h"

#if defined(ESP8266)
  #include <SoftwareSerial.h>
#endif

#if defined(ESP32) && !defined(CONFIG_IDF_TARGET_ESP32S2)
  #ifndef ENABLE_CLASSIC_BT
    #define ENABLE_CLASSIC_BT 1
  #endif
  #define HAS_MOUNT_TRANSPORT_CLASSIC_BT ENABLE_CLASSIC_BT
#else
  #define HAS_MOUNT_TRANSPORT_CLASSIC_BT 0
#endif

#if defined(ESP8266)
  SoftwareSerial MountSerial(MOUNT_RX_PIN, MOUNT_TX_PIN);
  const char* BOARD_NAME = "ESP8266 ESP-12E / D1 mini style";
#elif defined(CONFIG_IDF_TARGET_ESP32S2)
  HardwareSerial MountSerial(1);
  const char* BOARD_NAME = "ESP32-S2";
#else
  HardwareSerial MountSerial(2);
  const char* BOARD_NAME = "Regular ESP32";
#endif

extern const unsigned long MOUNT_BAUD = 9600;

extern const unsigned long COOLDOWN_MS = 100;
extern const unsigned long AFTER_HANDSHAKE_TX_DELAY_MS = 50;
extern const unsigned long AFTER_COMMAND_TX_DELAY_MS = 50;
extern const unsigned long BEFORE_PAYLOAD_DELAY_MS = 100;
extern const uint8_t NEXSTAR_GOTO_COMPLETION_BYTE = '@';

unsigned long lastMountResponseMs = 0;
unsigned long lastMountFaultMs = 0;
bool mountCommFault = false;
String lastMountFault = "No mount communication yet";
bool mountBusy = false;
bool suppressNextMountFault = false;

struct MountTraceEntry {
  uint32_t elapsedMs;
  uint8_t direction;
  uint8_t value;
  MountTraceContext context;
};

static const uint8_t MOUNT_TRACE_CAPACITY = 64;
static MountTraceEntry mountTraceEntries[MOUNT_TRACE_CAPACITY];
static uint8_t mountTraceWriteIndex = 0;
static uint8_t mountTraceCount = 0;
static unsigned long mountTraceStartMs = 0;
static MountTraceContext mountTraceContext = MOUNT_TRACE_IDLE;

static const char* mountTraceContextName(MountTraceContext context) {
  switch (context) {
    case MOUNT_TRACE_GOTO_HANDSHAKE: return "GOTO-HS";
    case MOUNT_TRACE_GOTO_COMMAND: return "GOTO-CMD";
    case MOUNT_TRACE_GOTO_PAYLOAD: return "GOTO-PAY";
    case MOUNT_TRACE_GOTO_COMPLETION: return "GOTO-@";
    case MOUNT_TRACE_POST_GOTO_VERIFY: return "POST-E";
    case MOUNT_TRACE_BACKGROUND_HANDSHAKE: return "BG-HS";
    case MOUNT_TRACE_BACKGROUND_COMMAND: return "BG-CMD";
    case MOUNT_TRACE_BACKGROUND_PAYLOAD: return "BG-PAY";
    case MOUNT_TRACE_DIAGNOSTIC: return "DIAG";
    default: return "IDLE";
  }
}

static void mountTraceRecord(uint8_t direction, uint8_t value) {
  if (mountTraceStartMs == 0) mountTraceStartMs = millis();
  MountTraceEntry &entry = mountTraceEntries[mountTraceWriteIndex];
  entry.elapsedMs = millis() - mountTraceStartMs;
  entry.direction = direction;
  entry.value = value;
  entry.context = mountTraceContext;
  mountTraceWriteIndex = (uint8_t)((mountTraceWriteIndex + 1) % MOUNT_TRACE_CAPACITY);
  if (mountTraceCount < MOUNT_TRACE_CAPACITY) mountTraceCount++;
}

void mountTraceBegin() {
  mountTraceWriteIndex = 0;
  mountTraceCount = 0;
  mountTraceStartMs = millis();
  mountTraceContext = MOUNT_TRACE_GOTO_HANDSHAKE;
}

void mountTraceSetContext(MountTraceContext context) {
  mountTraceContext = context;
}

uint8_t mountTraceEntryCount() {
  return mountTraceCount;
}

void mountTraceDump(Print &out) {
  out.printf("Mount trace: %u/%u entries, elapsed origin=%lu ms ago\n",
             (unsigned)mountTraceCount,
             (unsigned)MOUNT_TRACE_CAPACITY,
             mountTraceStartMs == 0 ? 0UL : (unsigned long)(millis() - mountTraceStartMs));
  if (mountTraceCount == 0) {
    out.println("No GOTO trace has been captured since boot.");
    return;
  }

  uint8_t first = mountTraceCount == MOUNT_TRACE_CAPACITY ? mountTraceWriteIndex : 0;
  for (uint8_t i = 0; i < mountTraceCount; ++i) {
    const MountTraceEntry &entry = mountTraceEntries[(uint8_t)((first + i) % MOUNT_TRACE_CAPACITY)];
    out.printf("+%lu ms %s %-8s 0x%02X '%c'\n",
               (unsigned long)entry.elapsedMs,
               entry.direction ? "RX" : "TX",
               mountTraceContextName(entry.context),
               entry.value,
               isPrintableByte(entry.value) ? entry.value : '.');
  }
}

void mountTransportBegin() {
#if defined(ESP8266)
  MountSerial.begin(MOUNT_BAUD);
#else
  MountSerial.begin(MOUNT_BAUD, SERIAL_8N1, MOUNT_RX_PIN, MOUNT_TX_PIN);
#endif
}

int mountRawAvailable() {
  return MountSerial.available();
}

int mountReadRawByte() {
  int value = MountSerial.read();
  if (value >= 0) mountTraceRecord(1, (uint8_t)value);
  return value;
}

void mountWriteRawByte(uint8_t b) {
  mountTraceRecord(0, b);
  MountSerial.write(b);
}

void mountFlush() {
  MountSerial.flush();
}

void markMountResponse() {
  lastMountResponseMs = millis();
  mountCommFault = false;
  lastMountFault = "";
  backgroundPollFailCount = 0;
}

void markMountFault(const String &reason) {
  lastMountFaultMs = millis();
  lastMountFault = reason;

  if (suppressNextMountFault) {
    LOGD("Suppressed transient mount fault: %s", reason.c_str());
    suppressNextMountFault = false;
    return;
  }

  mountCommFault = true;
}

bool mountAlive() {
  return lastMountResponseMs > 0 && !mountCommFault;
}

unsigned long mountLastResponseAge() {
  if (lastMountResponseMs == 0) return 0;
  return millis() - lastMountResponseMs;
}

bool isPrintableByte(uint8_t b) {
  return b >= 32 && b <= 126;
}

void safeDelay(unsigned long ms) {
  unsigned long start = millis();
  while (millis() - start < ms) {
    delay(1);
    yield();
  }
}

void printRxByte(uint8_t b) {
  LOG_MOUNT_T("RX MOUNT 0x%02X '%c'", b, isPrintableByte(b) ? b : '.');
}

void printTxByte(uint8_t b) {
  LOG_MOUNT_T("TX MOUNT 0x%02X '%c'", b, isPrintableByte(b) ? b : '.');
}

void mountWriteByte(uint8_t b) {
  printTxByte(b);
  mountWriteRawByte(b);
  // The mount protocol is phase-sensitive. Do not let the state machine move
  // to its response phase while this byte is still queued in the UART driver.
  mountFlush();
}

void mountWriteFrame(const uint8_t* data, size_t len) {
  if (!data || len == 0) return;
  for (size_t i = 0; i < len; ++i) {
    printTxByte(data[i]);
    mountTraceRecord(0, data[i]);
  }
  MountSerial.write(data, len);
  // A frame is one protocol command; wait until the complete frame has left
  // the ESP32 before the caller starts its response timing window.
  mountFlush();
}

void mountWriteBE16(int16_t value) {
  const uint8_t payload[2] = {
    (uint8_t)((value >> 8) & 0xFF),
    (uint8_t)(value & 0xFF)
  };
  mountWriteFrame(payload, sizeof(payload));
}

uint8_t discardMountInput(const char* reason, uint8_t maxBytes) {
  uint8_t discarded = 0;
  while (mountRawAvailable() && discarded < maxBytes) {
    uint8_t b = (uint8_t)mountReadRawByte();
    printRxByte(b);
    LOG_MOUNT_W("%s discarded pre-command byte 0x%02X '%c'",
                reason ? reason : "Mount command",
                b,
                isPrintableByte(b) ? b : '.');
    discarded++;
  }
  if (discarded > 0) {
    LOG_MOUNT_I("%s discarded %u pending UART byte(s) before handshake",
                reason ? reason : "Mount command",
                (unsigned)discarded);
  }
  return discarded;
}

static bool deadlineExpired(unsigned long deadlineMs) {
  return deadlineMs != 0 && (long)(millis() - deadlineMs) >= 0;
}

bool mountReadExactUntil(uint8_t* buf, size_t len, unsigned long deadlineMs) {
  size_t got = 0;
  unsigned long start = millis();

  while (got < len && !deadlineExpired(deadlineMs)) {
    if (MountSerial.available()) {
      uint8_t b = (uint8_t)mountReadRawByte();
      buf[got++] = b;
      printRxByte(b);
      markMountResponse();
    } else {
      serviceNetworkDuringMountWait();
    }
  }

  if (got != len) {
    String reason = "mountReadExact poll deadline: expected " + String((unsigned)len) +
                    " got " + String((unsigned)got) +
                    " after " + String(millis() - start) + " ms";
    LOG_MOUNT_W("%s", reason.c_str());
    markMountFault(reason);
    return false;
  }

  return true;
}

void drainMount() {
  int count = 0;
  while (MountSerial.available()) {
    uint8_t b = (uint8_t)mountReadRawByte();
    LOG_MOUNT_I("[DRAIN] 0x%02X '%c'", b, isPrintableByte(b) ? b : '.');
    markMountResponse();
    count++;
  }
  LOG_MOUNT_I("Drained %d byte(s)", count);
}

bool beginMountCommand(const char* name) {
  if (mountBusy || mountCommandPathBusy()) {
    LOG_MOUNT_D("Blocked mount command '%s': serialized command path is busy", name);
    return false;
  }

  mountBusy = true;
  LOG_MOUNT_D("Begin mount command: %s", name);
  return true;
}

void endMountCommand(const char* name) {
  LOG_MOUNT_D("End mount command: %s", name);
  mountBusy = false;
}

bool nexstarHandshakeLocked(const char* name) {
  return nexstarHandshakeLockedUntil(name, pollTimeoutMs == 0 ? 0 : millis() + pollTimeoutMs);
}

bool nexstarHandshakeLockedUntil(const char* name, unsigned long deadlineMs) {
  safeDelay(COOLDOWN_MS);

  // Clear bytes left by the previous serialized transaction before issuing a
  // new '?'.  This keeps a late payload byte from being mistaken for the new
  // handshake response, including for background E reads.
  discardMountInput(name ? name : "NexStar handshake");

  LOG_MOUNT_D("%s: sending handshake '?'", name);
  mountWriteByte('?');

  safeDelay(AFTER_HANDSHAKE_TX_DELAY_MS);

  // The mount can emit stale or nonsensical bytes before its valid '#'
  // handshake response, especially after a slew.  Treat those bytes as input
  // to discard, not as a failed transaction; the command remains serialized
  // and the poll deadline still bounds the wait.
  bool gotHandshake = false;
  while (!deadlineExpired(deadlineMs)) {
    if (mountRawAvailable()) {
      uint8_t resp = (uint8_t)mountReadRawByte();
      printRxByte(resp);
      markMountResponse();
      if (resp == '#') {
        gotHandshake = true;
        break;
      }
      LOG_MOUNT_W("%s: discarded stale handshake byte 0x%02X '%c' while waiting for '#'",
                  name,
                  resp,
                  isPrintableByte(resp) ? resp : '.');
    } else {
      serviceNetworkDuringMountWait();
    }
  }

  if (!gotHandshake) {
    String reason = String(name) + ": handshake failed, no '#' before poll deadline";
    if (suppressNextMountFault) LOGW("%s", reason.c_str());
    else LOGE("%s", reason.c_str());
    markMountFault(reason);
    return false;
  }

  LOG_MOUNT_D("%s: handshake OK", name);
  markMountResponse();
  safeDelay(COOLDOWN_MS);
  return true;
}

bool waitForNexStarCompletion(const char* name, unsigned long timeoutMs) {
  unsigned long deadlineMs = timeoutMs == 0 ? 0 : millis() + timeoutMs;
  LOG_MOUNT_D("%s: waiting for NexStar completion '@'", name);

  while (!deadlineExpired(deadlineMs)) {
    if (mountRawAvailable()) {
      uint8_t b = (uint8_t)mountReadRawByte();
      printRxByte(b);
      markMountResponse();
      if (b == NEXSTAR_GOTO_COMPLETION_BYTE) {
        LOG_MOUNT_I("%s: completion '@' received", name);
        return true;
      }
      LOG_MOUNT_W("%s: ignored byte while waiting for '@': 0x%02X '%c'",
                  name, b, isPrintableByte(b) ? b : '.');
    }

#if HAS_MOUNT_TRANSPORT_CLASSIC_BT
    // Keep the Bluetooth stack alive, but do not process new SkySafari commands
    // while the original NexStar mount is completing this single-command move.
    if (bridgeMode == BRIDGE_MODE_BT_MIN_WEB) {
      delay(1);
      yield();
    } else
#endif
    {
      serviceNetworkDuringMountWait();
    }
  }

  String reason = String(name) + ": timed out waiting for completion '@'";
  LOG_MOUNT_W("%s", reason.c_str());
  markMountFault(reason);
  return false;
}
