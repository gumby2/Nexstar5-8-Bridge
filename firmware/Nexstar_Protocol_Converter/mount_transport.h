#pragma once

#include <Arduino.h>
#include <stddef.h>
#include <stdint.h>

#if defined(ESP8266)
  #define MOUNT_RX_PIN D5
  #define MOUNT_TX_PIN D7
#elif defined(CONFIG_IDF_TARGET_ESP32S2)
  #define MOUNT_RX_PIN 16
  #define MOUNT_TX_PIN 17
#else
  #define MOUNT_RX_PIN 16
  #define MOUNT_TX_PIN 17
#endif

extern const char* BOARD_NAME;

extern const unsigned long MOUNT_BAUD;
// pollTimeoutMs is the only deadline for a complete handshake plus mount
// response transaction. A value of 0 means wait indefinitely. gotoTimeoutMs
// separately bounds GOTO completion.
extern const unsigned long COOLDOWN_MS;
extern const unsigned long AFTER_HANDSHAKE_TX_DELAY_MS;
extern const unsigned long AFTER_COMMAND_TX_DELAY_MS;
extern const unsigned long BEFORE_PAYLOAD_DELAY_MS;
extern const uint8_t NEXSTAR_GOTO_COMPLETION_BYTE;

extern unsigned long lastMountResponseMs;
extern unsigned long lastMountFaultMs;
extern bool mountCommFault;
extern String lastMountFault;
extern bool mountBusy;
extern uint8_t backgroundPollFailCount;
extern bool suppressNextMountFault;

enum MountTraceContext : uint8_t {
  MOUNT_TRACE_IDLE = 0,
  MOUNT_TRACE_GOTO_HANDSHAKE,
  MOUNT_TRACE_GOTO_COMMAND,
  MOUNT_TRACE_GOTO_PAYLOAD,
  MOUNT_TRACE_GOTO_COMPLETION,
  MOUNT_TRACE_POST_GOTO_VERIFY,
  MOUNT_TRACE_BACKGROUND_HANDSHAKE,
  MOUNT_TRACE_BACKGROUND_COMMAND,
  MOUNT_TRACE_BACKGROUND_PAYLOAD,
  MOUNT_TRACE_DIAGNOSTIC
};

void mountTransportBegin();
int mountRawAvailable();
int mountReadRawByte();
void mountWriteRawByte(uint8_t b);
void mountFlush();

void markMountResponse();
void markMountFault(const String &reason);
bool mountAlive();
unsigned long mountLastResponseAge();

bool isPrintableByte(uint8_t b);
void safeDelay(unsigned long ms);

void printRxByte(uint8_t b);
void printTxByte(uint8_t b);
void mountWriteByte(uint8_t b);
void mountWriteFrame(const uint8_t* data, size_t len);
void mountWriteBE16(int16_t value);
uint8_t discardMountInput(const char* reason, uint8_t maxBytes = 32);

void mountTraceBegin();
void mountTraceSetContext(MountTraceContext context);
uint8_t mountTraceEntryCount();
void mountTraceDump(Print &out);

bool mountReadExactUntil(uint8_t* buf, size_t len, unsigned long deadlineMs);
void drainMount();

bool beginMountCommand(const char* name);
void endMountCommand(const char* name);
bool nexstarHandshakeLocked(const char* name);
bool nexstarHandshakeLockedUntil(const char* name, unsigned long deadlineMs);
bool waitForNexStarCompletion(const char* name, unsigned long timeoutMs);
