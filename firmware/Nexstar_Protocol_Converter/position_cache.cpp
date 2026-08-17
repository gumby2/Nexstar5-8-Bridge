#include "position_cache.h"

#include "logging.h"
#include "mount_transport.h"
#include "nexstar_protocol.h"
#include "observer_time.h"
#include "settings.h"
#include "slew_controller.h"
#include "soft_alignment.h"

#include <math.h>
#include <stdio.h>

unsigned long lastMountPollMs = 0;
unsigned long lastComputedCoordMs = 0;

uint8_t backgroundPollFailCount = 0;
bool commandStreamEnabled = true;
unsigned long lastPollSchedulerLatencyMs = 0;
unsigned long maxPollSchedulerLatencyMs = 0;
unsigned long nextMountPollDueMs = 0;
unsigned long mountPollsStarted = 0;
unsigned long mountPollsDeferredBusy = 0;
unsigned long mountPollsMissedDeadline = 0;
unsigned long mountPollsSucceeded = 0;
unsigned long firstSuccessfulMountPollMs = 0;
unsigned long lastSuccessfulMountPollMs = 0;
int lastSuccessfulMountPollYear = 0;
int lastSuccessfulMountPollMonth = 0;
int lastSuccessfulMountPollDay = 0;
int lastSuccessfulMountPollHour = 0;
int lastSuccessfulMountPollMinute = 0;
int lastSuccessfulMountPollSecond = 0;

double cachedRA_deg = 0.0;
double cachedDec_deg = 0.0;
bool cacheValid = false;

double cachedAlt_deg = 0.0;
double cachedAz_deg = 0.0;
bool altAzCacheValid = false;
bool altAzComputed = false;

double mountCurrentRA_deg = 0.0;
double mountCurrentDec_deg = 0.0;
bool mountCurrentRaDecValid = false;
double mountCurrentAlt_deg = 0.0;
double mountCurrentAz_deg = 0.0;
bool mountCurrentAltAzValid = false;
unsigned long mountCurrentRaDecMs = 0;
unsigned long mountCurrentAltAzMs = 0;

extern uint32_t positionApiCacheReplies;
extern uint32_t positionApiCacheMisses;

bool positionDemandClientConnected();
void markSuccessfulMountPoll(unsigned long pollMs);
void completePostGotoVerification(bool success);

namespace {

enum BackgroundReadPhase : uint8_t {
  BACKGROUND_READ_IDLE = 0,
  BACKGROUND_READ_SEND_HANDSHAKE,
  BACKGROUND_READ_WAIT_HANDSHAKE,
  BACKGROUND_READ_SEND_COMMAND,
  BACKGROUND_READ_WAIT_PAYLOAD
};

static const char* BACKGROUND_READ_NAME = "GET RA/Dec E background";
static const uint8_t BACKGROUND_READ_MAX_BYTES_PER_SERVICE = 16;
// A mount can legitimately move more than the normal tracking delta between
// reads.  A gross jump is therefore confirmed with one consecutive reply;
// this tolerance only accounts for normal tracking while the second reply is
// being obtained.
static const double POSITION_CONFIRM_TOLERANCE_DEG = 0.1;

static BackgroundReadPhase backgroundReadPhase = BACKGROUND_READ_IDLE;
static unsigned long backgroundReadStartedMs = 0;
static unsigned long backgroundReadDeadlineMs = 0;
static unsigned long backgroundReadNextActionMs = 0;
static uint8_t backgroundReadPayload[4] = {0, 0, 0, 0};
static uint8_t backgroundReadPayloadBytes = 0;
static unsigned int backgroundReadJunkBytes = 0;
static bool backgroundReadInvalidPayload = false;
static bool backgroundReadValidationPending = false;
static double backgroundReadValidationRaDeg = 0.0;
static double backgroundReadValidationDecDeg = 0.0;
static bool backgroundReadIsPostGotoVerification = false;
static bool positionReadRequested = false;
static bool positionReadIsPostGotoVerification = false;

static bool backgroundReadDue(unsigned long nowMs, unsigned long dueMs) {
  return dueMs != 0 && (long)(nowMs - dueMs) >= 0;
}

static void clearBackgroundReadState() {
  backgroundReadPhase = BACKGROUND_READ_IDLE;
  backgroundReadStartedMs = 0;
  backgroundReadDeadlineMs = 0;
  backgroundReadNextActionMs = 0;
  backgroundReadPayloadBytes = 0;
  backgroundReadJunkBytes = 0;
  backgroundReadInvalidPayload = false;
  backgroundReadValidationPending = false;
  backgroundReadValidationRaDeg = 0.0;
  backgroundReadValidationDecDeg = 0.0;
  backgroundReadIsPostGotoVerification = false;
}

static double backgroundRaSeparationDeg(double a, double b) {
  double d = fabs(normalizeRA(a) - normalizeRA(b));
  return d > 180.0 ? 360.0 - d : d;
}

static bool backgroundRaDecIsGrossJump(double ra, double dec) {
  return cacheValid && !asyncSlewRunning &&
         (!lastGotoAcceptedMs || millis() - lastGotoAcceptedMs > 60000UL) &&
         (backgroundRaSeparationDeg(ra, cachedRA_deg) > 30.0 ||
          fabs(dec - cachedDec_deg) > 30.0);
}

static bool backgroundRaDecMatches(double firstRa, double firstDec,
                                   double secondRa, double secondDec) {
  return backgroundRaSeparationDeg(firstRa, secondRa) <= POSITION_CONFIRM_TOLERANCE_DEG &&
         fabs(firstDec - secondDec) <= POSITION_CONFIRM_TOLERANCE_DEG;
}

static void finishBackgroundRead(bool success, const char* reason) {
  unsigned long finishMs = millis();
  bool wasPostGotoVerification = backgroundReadIsPostGotoVerification;

  if (success) {
    backgroundPollFailCount = 0;
    scheduleNextMountCommand(finishMs);
  } else {
    backgroundPollFailCount++;
    lastMountPollMs = finishMs;
    // A failed transaction is retried only after this configured command
    // delay. There is no exponential/backoff timer hidden in the scheduler.
    nextMountPollDueMs = commandStreamEnabled ? finishMs + pollIntervalMs : 0;
    LOG_MOUNT_W("Background mount read failed count=%u; retry after command_delay=%lu ms%s%s",
                (unsigned)backgroundPollFailCount,
                commandStreamEnabled ? pollIntervalMs : 0UL,
                reason ? ": " : "",
                reason ? reason : "");
  }

  endMountCommand(BACKGROUND_READ_NAME);
  clearBackgroundReadState();

  if (wasPostGotoVerification) completePostGotoVerification(success);
}

static bool decodeBackgroundRaDec(double &ra, double &dec) {
  int16_t ran = (int16_t)(((uint16_t)backgroundReadPayload[0] << 8) |
                          backgroundReadPayload[1]);
  int16_t decn = (int16_t)(((uint16_t)backgroundReadPayload[2] << 8) |
                           backgroundReadPayload[3]);
  double candidateRa = numberToAngle(ran);
  double candidateDec = numberToAngle(decn);

  if (candidateRa < 0.0) candidateRa += 360.0;
  candidateRa = normalizeRA(candidateRa);

  if (candidateDec < -90.0 || candidateDec > 90.0) {
    LOG_MOUNT_W("Background RA/Dec rejected: RA_deg=%.6f DEC_deg=%.6f outside legal range junk=%u",
                candidateRa,
                candidateDec,
                backgroundReadJunkBytes);
    return false;
  }

  ra = candidateRa;
  dec = candidateDec;
  return true;
}

static void failBackgroundRead(const char* reason) {
  String fault = String("background ") + reason;
  markMountFault(fault);
  finishBackgroundRead(false, reason);
}

static void serviceBackgroundReadStep() {
  if (backgroundReadPhase == BACKGROUND_READ_IDLE) return;

  unsigned long nowMs = millis();
  if (backgroundReadDue(nowMs, backgroundReadDeadlineMs)) {
    char reason[96];
    snprintf(reason, sizeof(reason), "poll timeout after %lu ms (phase=%u, %u/4 bytes, %u junk)",
             nowMs - backgroundReadStartedMs,
             (unsigned)backgroundReadPhase,
             (unsigned)backgroundReadPayloadBytes,
             backgroundReadJunkBytes);
    failBackgroundRead(reason);
    return;
  }

  if (backgroundReadPhase == BACKGROUND_READ_SEND_HANDSHAKE) {
    if (!backgroundReadDue(nowMs, backgroundReadNextActionMs)) return;
    mountTraceSetContext(backgroundReadIsPostGotoVerification
                           ? MOUNT_TRACE_POST_GOTO_VERIFY
                           : MOUNT_TRACE_BACKGROUND_HANDSHAKE);
    discardMountInput(BACKGROUND_READ_NAME);
    LOG_MOUNT_D("Background read: sending handshake '?'");
    mountWriteByte('?');
    backgroundReadPhase = BACKGROUND_READ_WAIT_HANDSHAKE;
    backgroundReadNextActionMs = nowMs + AFTER_HANDSHAKE_TX_DELAY_MS;
    return;
  }

  if (backgroundReadPhase == BACKGROUND_READ_WAIT_HANDSHAKE) {
    if (!backgroundReadDue(nowMs, backgroundReadNextActionMs)) return;

    uint8_t consumed = 0;
    while (mountRawAvailable() && consumed++ < BACKGROUND_READ_MAX_BYTES_PER_SERVICE) {
      uint8_t b = (uint8_t)mountReadRawByte();
      printRxByte(b);
      if (b == '#') {
        LOG_MOUNT_D("Background read: handshake '#' received after %u junk byte(s)",
                    backgroundReadJunkBytes);
        backgroundReadPhase = BACKGROUND_READ_SEND_COMMAND;
        backgroundReadNextActionMs = millis() + COOLDOWN_MS;
        return;
      }
      backgroundReadJunkBytes++;
    }
    return;
  }

  if (backgroundReadPhase == BACKGROUND_READ_SEND_COMMAND) {
    if (!backgroundReadDue(nowMs, backgroundReadNextActionMs)) return;
    mountTraceSetContext(backgroundReadIsPostGotoVerification
                           ? MOUNT_TRACE_POST_GOTO_VERIFY
                           : MOUNT_TRACE_BACKGROUND_COMMAND);
    LOG_MOUNT_D("Background read: sending command E");
    mountWriteByte('E');
    backgroundReadPhase = BACKGROUND_READ_WAIT_PAYLOAD;
    backgroundReadNextActionMs = nowMs + AFTER_COMMAND_TX_DELAY_MS + BEFORE_PAYLOAD_DELAY_MS;
    return;
  }

  if (backgroundReadPhase == BACKGROUND_READ_WAIT_PAYLOAD &&
      backgroundReadDue(nowMs, backgroundReadNextActionMs)) {
    mountTraceSetContext(backgroundReadIsPostGotoVerification
                           ? MOUNT_TRACE_POST_GOTO_VERIFY
                           : MOUNT_TRACE_BACKGROUND_PAYLOAD);
    uint8_t consumed = 0;
    while (mountRawAvailable() && consumed++ < BACKGROUND_READ_MAX_BYTES_PER_SERVICE) {
      uint8_t b = (uint8_t)mountReadRawByte();
      printRxByte(b);

      if (backgroundReadInvalidPayload) {
        // A complete but invalid payload may be the late return from the
        // previous request. Keep the serialized transaction open and discard
        // bytes until the one configured poll timeout expires.
        continue;
      }

      if (backgroundReadPayloadBytes < sizeof(backgroundReadPayload)) {
        backgroundReadPayload[backgroundReadPayloadBytes++] = b;
      }

      if (backgroundReadPayloadBytes == sizeof(backgroundReadPayload)) {
        double ra = 0.0;
        double dec = 0.0;
        if (!decodeBackgroundRaDec(ra, dec)) {
          backgroundReadInvalidPayload = true;
          backgroundReadPayloadBytes = 0;
          LOG_MOUNT_W("Background invalid RA/Dec payload; holding transaction until poll timeout before retry");
          continue;
        }

        bool grossJump = backgroundRaDecIsGrossJump(ra, dec);
        if (grossJump && !backgroundReadValidationPending) {
          backgroundReadValidationPending = true;
          backgroundReadValidationRaDeg = ra;
          backgroundReadValidationDecDeg = dec;
          backgroundReadPayloadBytes = 0;
          backgroundReadJunkBytes = 0;
          backgroundReadPhase = BACKGROUND_READ_SEND_HANDSHAKE;
          backgroundReadNextActionMs = millis() + pollIntervalMs;
          LOG_MOUNT_W("Background RA/Dec outlier candidate: RA_deg=%.6f DEC_deg=%.6f; reading next position for confirmation",
                      ra,
                      dec);
          return;
        }

        if (backgroundReadValidationPending) {
          if (backgroundRaDecMatches(backgroundReadValidationRaDeg,
                                     backgroundReadValidationDecDeg,
                                     ra,
                                     dec)) {
            LOG_MOUNT_I("Background RA/Dec outlier confirmed by matching next position: RA_deg=%.6f DEC_deg=%.6f",
                        ra,
                        dec);
          } else if (!grossJump) {
            LOG_MOUNT_W("Background RA/Dec outlier was not repeated; accepting second position: RA_deg=%.6f DEC_deg=%.6f",
                        ra,
                        dec);
          } else {
            LOG_MOUNT_W("Background RA/Dec confirmation inconsistent: first=%.6f,%.6f second=%.6f,%.6f",
                        backgroundReadValidationRaDeg,
                        backgroundReadValidationDecDeg,
                        ra,
                        dec);
            failBackgroundRead("inconsistent gross-jump confirmation");
            return;
          }
        }

        updateMountReportedRaDec(ra, dec);
        markMountResponse();
        unsigned long finishMs = millis();
        markSuccessfulMountPoll(finishMs);
        // Successful reads are routine and can occur every few seconds. Keep
        // them available at debug level without continuously growing and
        // fragmenting the normal String-backed log ring.
        LOG_MOUNT_D("Background GET RA/Dec OK: RA_deg=%.6f DEC_deg=%.6f duration=%lu ms junk=%u",
                    ra,
                    dec,
                    finishMs - backgroundReadStartedMs,
                    backgroundReadJunkBytes);
        finishBackgroundRead(true, nullptr);
        return;
      }
    }
  }
}

static bool beginBackgroundRead(unsigned long nowMs, bool postGotoVerification) {
  if (!beginMountCommand(BACKGROUND_READ_NAME)) return false;

  backgroundReadStartedMs = nowMs;
  backgroundReadDeadlineMs = pollTimeoutMs == 0 ? 0 : nowMs + pollTimeoutMs;
  backgroundReadNextActionMs = nowMs + COOLDOWN_MS;
  backgroundReadPayloadBytes = 0;
  backgroundReadJunkBytes = 0;
  backgroundReadInvalidPayload = false;
  backgroundReadValidationPending = false;
  backgroundReadValidationRaDeg = 0.0;
  backgroundReadValidationDecDeg = 0.0;
  backgroundReadIsPostGotoVerification = postGotoVerification;
  backgroundReadPhase = BACKGROUND_READ_SEND_HANDSHAKE;
  LOG_MOUNT_D("Background mount read started; poll timeout=%lu ms%s",
              pollTimeoutMs,
              pollTimeoutMs == 0 ? " (unlimited)" : "");
  return true;
}

}

bool mountPositionApiRaDec(double &raDeg, double &decDeg, unsigned long *ageMs) {
  if (!mountCurrentRaDecValid) {
    positionApiCacheMisses++;
    return false;
  }
  raDeg = mountCurrentRA_deg;
  decDeg = mountCurrentDec_deg;
  if (softAlignmentHasModel() && softAlignmentEnabled() && siteValid && timeValid) {
    double rawAlt = 0.0;
    double rawAz = 0.0;
    if (raDecToAltAz(raDeg, decDeg, rawAlt, rawAz)) {
      double trueAlt = 0.0;
      double trueAz = 0.0;
      softAlignmentCorrectObservedAltAz(rawAlt, rawAz, trueAlt, trueAz);
      altAzToRaDec(trueAlt, trueAz, raDeg, decDeg);
    }
  }
  if (ageMs) *ageMs = millis() - mountCurrentRaDecMs;
  positionApiCacheReplies++;
  return true;
}

bool mountPositionApiAltAz(double &altDeg, double &azDeg, unsigned long *ageMs) {
  if (!mountCurrentAltAzValid) {
    positionApiCacheMisses++;
    return false;
  }
  softAlignmentCorrectObservedAltAz(mountCurrentAlt_deg, mountCurrentAz_deg, altDeg, azDeg);
  if (ageMs) *ageMs = millis() - mountCurrentAltAzMs;
  positionApiCacheReplies++;
  return true;
}

bool mountPositionApiHasRaDec() {
  return mountCurrentRaDecValid;
}

bool mountPositionApiHasAltAz() {
  return mountCurrentAltAzValid;
}

void updateMountReportedRaDec(double raDeg, double decDeg, unsigned long nowMs) {
  if (nowMs == 0) nowMs = millis();
  cachedRA_deg = normalizeRA(raDeg);
  cachedDec_deg = decDeg;
  cacheValid = true;
  mountCurrentRA_deg = cachedRA_deg;
  mountCurrentDec_deg = cachedDec_deg;
  mountCurrentRaDecValid = true;
  mountCurrentRaDecMs = nowMs;
  lastMountPollMs = nowMs;
  // Alt/Az is derived from the fresh mount RA/Dec plus the current observer
  // time and site. Normal application paths must not issue a direct Z read.
  computeAltAzFromRaDec();
}

void updateMountReportedAltAz(double altDeg, double azDeg, unsigned long nowMs) {
  if (nowMs == 0) nowMs = millis();
  cachedAlt_deg = altDeg;
  cachedAz_deg = normalizeAz(azDeg);
  altAzCacheValid = true;
  altAzComputed = false;
  mountCurrentAlt_deg = cachedAlt_deg;
  mountCurrentAz_deg = cachedAz_deg;
  mountCurrentAltAzValid = true;
  mountCurrentAltAzMs = nowMs;
}

void primeGotoCompletionRaDec(double raDeg, double decDeg, unsigned long nowMs) {
  updateMountReportedRaDec(raDeg, decDeg, nowMs);
}

void invalidateCachesAfterGoto() {
  lastMountPollMs = 0;
  altAzCacheValid = false;
  altAzComputed = false;
  mountCurrentAltAzValid = false;
}

bool rebaselineMountPosition() {
  if (queuedGotoOrSlewActive()) {
    LOG_MOUNT_W("Mount position rebaseline rejected while a GOTO or completion watch is active");
    return false;
  }

  if (mountBusy && backgroundReadPhase == BACKGROUND_READ_IDLE) {
    LOG_MOUNT_W("Mount position rebaseline rejected while a foreground mount command is active");
    return false;
  }

  bool cancelledBackgroundRead = backgroundReadPhase != BACKGROUND_READ_IDLE;
  if (cancelledBackgroundRead) {
    endMountCommand(BACKGROUND_READ_NAME);
    clearBackgroundReadState();
  }

  // A manual re-alignment supersedes any queued client read. The next
  // serialized background transaction will establish the new baseline.
  asyncRaDecReadPending = false;
  positionReadRequested = false;
  positionReadIsPostGotoVerification = false;

  unsigned int discardedBytes = 0;
  while (mountRawAvailable()) {
    mountReadRawByte();
    discardedBytes++;
  }

  cachedRA_deg = 0.0;
  cachedDec_deg = 0.0;
  cacheValid = false;
  cachedAlt_deg = 0.0;
  cachedAz_deg = 0.0;
  altAzCacheValid = false;
  altAzComputed = false;
  mountCurrentRA_deg = 0.0;
  mountCurrentDec_deg = 0.0;
  mountCurrentRaDecValid = false;
  mountCurrentAlt_deg = 0.0;
  mountCurrentAz_deg = 0.0;
  mountCurrentAltAzValid = false;
  mountCurrentRaDecMs = 0;
  mountCurrentAltAzMs = 0;
  lastMountPollMs = 0;
  lastComputedCoordMs = 0;

  resetMountPollScheduler();
  resetMountPollFailures();
  positionReadRequested = true;

  LOG_MOUNT_I("Mount position rebaseline accepted: cache invalidated, cancelled background read=%d, discarded=%u byte(s); next poll will establish baseline",
              cancelledBackgroundRead ? 1 : 0,
              discardedBytes);
  return true;
}

void requestMountPositionRead(bool postGotoVerification, const char* reason) {
  positionReadRequested = true;
  positionReadIsPostGotoVerification = positionReadIsPostGotoVerification || postGotoVerification;
  if (reason) LOG_MOUNT_T("Mount position read requested: %s", reason);
}

bool mountPositionReadPending() {
  return positionReadRequested;
}

void scheduleNextMountCommand(unsigned long completedMs) {
  unsigned long nowMs = completedMs == 0 ? millis() : completedMs;
  lastMountPollMs = nowMs;
  nextMountPollDueMs = commandStreamEnabled && timeValid ? nowMs + pollIntervalMs : 0;
}

void markPositionDemand(const char* reason) {
  unsigned long nowMs = millis();
  if (commandStreamEnabled && (nextMountPollDueMs == 0 || !mountCurrentRaDecValid)) {
    nextMountPollDueMs = nowMs;
  }
  if (reason) LOG_MOUNT_T("Position demand active: %s", reason);
}

bool positionDemandActive() {
  return positionDemandClientConnected();
}

unsigned long effectiveMountPollIntervalMs() {
  if (!timeValid) return 0;
  // Use one serialized mount-command stream. The interval starts after the
  // preceding read, GOTO, or completion-watch transaction finishes.
  return pollIntervalMs;
}

void setCommandStreamEnabled(bool enabled) {
  commandStreamEnabled = enabled;
  resetMountPollScheduler();
  LOG_MOUNT_I("Serialized command stream %s", enabled ? "enabled" : "disabled");
}

void resetMountPollScheduler() {
  nextMountPollDueMs = 0;
}

void resetMountPollFailures() {
  backgroundPollFailCount = 0;
}

void markSuccessfulMountPoll(unsigned long pollMs) {
  mountPollsSucceeded++;
  if (firstSuccessfulMountPollMs == 0) firstSuccessfulMountPollMs = pollMs;
  lastSuccessfulMountPollMs = pollMs;
  currentLocalParts(lastSuccessfulMountPollYear, lastSuccessfulMountPollMonth, lastSuccessfulMountPollDay,
                    lastSuccessfulMountPollHour, lastSuccessfulMountPollMinute, lastSuccessfulMountPollSecond);
}

void computeAltAzFromRaDec() {
  if (!cacheValid || !siteValid || !timeValid) return;

  double altDeg = 0.0;
  double azDeg = 0.0;
  if (!raDecToAltAz(cachedRA_deg, cachedDec_deg, altDeg, azDeg)) return;

  cachedAlt_deg = altDeg;
  cachedAz_deg = azDeg;
  altAzCacheValid = true;
  altAzComputed = true;
  unsigned long nowMs = millis();
  mountCurrentAlt_deg = altDeg;
  mountCurrentAz_deg = normalizeAz(azDeg);
  mountCurrentAltAzValid = true;
  mountCurrentAltAzMs = nowMs;
  lastComputedCoordMs = nowMs;
}

void computeRaDecFromAltAz() {
  if (!altAzCacheValid || !siteValid || !timeValid) return;

  double ra = 0.0;
  double dec = 0.0;
  if (!altAzToRaDec(cachedAlt_deg, cachedAz_deg, ra, dec)) return;

  cachedRA_deg = ra;
  cachedDec_deg = dec;
  cacheValid = true;
  lastComputedCoordMs = millis();

  LOGD("Computed RA/Dec from Alt/Az: RA_deg=%.6f DEC_deg=%.6f RA_hours=%.6f",
       cachedRA_deg, cachedDec_deg, cachedRA_deg / 15.0);
}

void invalidateComputedAltAz() {
  if (altAzComputed) altAzCacheValid = false;
  altAzComputed = false;
}

void serviceMountCommandStream() {
  serviceBackgroundReadStep();
  if (backgroundReadPhase != BACKGROUND_READ_IDLE) return;

  bool requestedRead = positionReadRequested;
  if (!requestedRead && (!commandStreamEnabled || !timeValid)) {
    nextMountPollDueMs = 0;
    return;
  }

  unsigned long nowMs = millis();
  if (requestedRead) {
    nextMountPollDueMs = nowMs;
  } else if (nextMountPollDueMs == 0) {
    nextMountPollDueMs = nowMs + pollIntervalMs;
    if (pollIntervalMs != 0) return;
  }

  if ((long)(nowMs - nextMountPollDueMs) < 0) return;

  if ((mountCommandPathBusy() && !requestedRead) || hasQueuedGoto()) {
    mountPollsDeferredBusy++;
    return;
  }

  lastPollSchedulerLatencyMs = nowMs - nextMountPollDueMs;
  if (lastPollSchedulerLatencyMs > maxPollSchedulerLatencyMs) maxPollSchedulerLatencyMs = lastPollSchedulerLatencyMs;
  if (pollIntervalMs != 0 && lastPollSchedulerLatencyMs > pollIntervalMs) mountPollsMissedDeadline++;
  mountPollsStarted++;

  LOG_MOUNT_D("Command stream read due: delay=%lu ms latency=%lu ms; querying actual mount RA/Dec with E",
              pollIntervalMs, lastPollSchedulerLatencyMs);

  bool postGotoVerification = positionReadIsPostGotoVerification;
  positionReadRequested = false;
  positionReadIsPostGotoVerification = false;
  bool verificationReadAuthorized = postGotoVerification && beginPostGotoVerificationRead();
  if (postGotoVerification && !verificationReadAuthorized) {
    positionReadRequested = true;
    positionReadIsPostGotoVerification = true;
    nextMountPollDueMs = nowMs + pollIntervalMs;
    return;
  }
  if (!beginBackgroundRead(nowMs, postGotoVerification)) {
    if (verificationReadAuthorized) cancelPostGotoVerificationRead();
    positionReadRequested = true;
    positionReadIsPostGotoVerification = postGotoVerification;
    nextMountPollDueMs = nowMs + pollIntervalMs;
  }
}
