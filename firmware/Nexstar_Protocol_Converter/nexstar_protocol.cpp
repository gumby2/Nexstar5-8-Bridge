#include "nexstar_protocol.h"

#include "logging.h"
#include "mount_transport.h"
#include "network_services.h"
#include "observer_time.h"
#include "position_cache.h"
#include "settings.h"
#include "slew_controller.h"

#include <math.h>

static bool pollDeadlineExpired(unsigned long deadlineMs) {
  return deadlineMs != 0 && (long)(millis() - deadlineMs) >= 0;
}

static unsigned long pollDeadlineAfter(unsigned long timeoutMs) {
  return timeoutMs == 0 ? 0 : millis() + timeoutMs;
}

static int16_t readBE16(const uint8_t* payload) {
  return (int16_t)((payload[0] << 8) | payload[1]);
}

static double signedRAForMount(double ra) {
  ra = normalizeRA(ra);
  if (ra > 180.0) return 0.0 - (360.0 - ra);
  return ra;
}

static double signedAzForMount(double az) {
  az = normalizeAz(az);
  if (az > 180.0) return az - 360.0;
  return az;
}

static double raSeparationDeg(double a, double b) {
  double d = fabs(normalizeRA(a) - normalizeRA(b));
  return d > 180.0 ? 360.0 - d : d;
}

// A large legal position change is evidence that needs confirmation, not
// proof of a corrupt reply.  This tolerance allows normal tracking motion
// between the two confirmation replies.
static const double POSITION_CONFIRM_TOLERANCE_DEG = 0.1;

static bool mountRaDecIsGrossJump(double ra, double dec) {
  return cacheValid && !asyncSlewRunning &&
         (!lastGotoAcceptedMs || millis() - lastGotoAcceptedMs > 60000UL) &&
         (raSeparationDeg(ra, cachedRA_deg) > 30.0 ||
          fabs(dec - cachedDec_deg) > 30.0);
}

static bool mountRaDecMatches(double firstRa, double firstDec,
                              double secondRa, double secondDec) {
  return raSeparationDeg(firstRa, secondRa) <= POSITION_CONFIRM_TOLERANCE_DEG &&
         fabs(firstDec - secondDec) <= POSITION_CONFIRM_TOLERANCE_DEG;
}

static bool decodeRaDecPayload(const uint8_t* payload, double &ra, double &dec) {
  int16_t ran = readBE16(&payload[0]);
  int16_t decn = readBE16(&payload[2]);
  double candidateRa = numberToAngle(ran);
  double candidateDec = numberToAngle(decn);

  if (candidateRa < 0.0) candidateRa += 360.0;
  candidateRa = normalizeRA(candidateRa);
  if (candidateDec < -90.0 || candidateDec > 90.0) return false;

  ra = candidateRa;
  dec = candidateDec;
  return true;
}

double numberToAngle(int16_t number) {
  return 180.0 * ((double)number / 32768.0);
}

int16_t angleToNumber(double angleDeg) {
  long value = floor((angleDeg / 180.0) * 32768.0);
  if (value < -32768) value = -32768;
  if (value > 32767) value = 32767;
  return (int16_t)value;
}

bool testInit() {
  const char* name = "testInit";
  if (!beginMountCommand(name)) return false;

  bool ok = false;
  const unsigned long pollDeadlineMs = pollDeadlineAfter(pollTimeoutMs);

  if (nexstarHandshakeLockedUntil(name, pollDeadlineMs)) {
    LOG_MOUNT_D("testInit: completing transaction with safe E command");
    mountWriteByte('E');
    safeDelay(AFTER_COMMAND_TX_DELAY_MS);

    uint8_t payload[4];
    if (mountReadExactUntil(payload, 4, pollDeadlineMs)) {
      LOG_MOUNT_I("testInit OK: handshake plus E payload received");
      ok = true;
    } else {
      LOG_MOUNT_E("testInit failed: handshake OK but E payload failed");
    }
  }

  endMountCommand(name);
  return ok;
}

static bool readRaDecTransactionWithBudget(double &ra, double &dec,
                                           unsigned long timeoutMs) {
  const char* name = "GET RA/Dec E";
  if (!beginMountCommand(name)) return false;

  bool ok = false;
  const unsigned long pollDeadlineMs = pollDeadlineAfter(timeoutMs);

  if (nexstarHandshakeLockedUntil(name, pollDeadlineMs)) {
    bool validationPending = false;
    double validationRa = 0.0;
    double validationDec = 0.0;

    for (;;) {
      LOG_MOUNT_D("Sending command E%s",
                  validationPending ? " for position confirmation" : "");
      mountWriteByte('E');
      safeDelay(AFTER_COMMAND_TX_DELAY_MS);

      uint8_t payload[4];
      if (!mountReadExactUntil(payload, 4, pollDeadlineMs)) {
        LOG_MOUNT_W("GET RA/Dec payload failed: expected 4 bytes");
        break;
      }

      double candidateRa = 0.0;
      double candidateDec = 0.0;
      if (!decodeRaDecPayload(payload, candidateRa, candidateDec)) {
        LOG_MOUNT_W("GET RA/Dec rejected: payload decoded outside legal declination range; holding command until poll timeout");

        // An impossible coordinate is still quarantined until the configured
        // poll deadline because it may be a late return from an earlier read.
        while (!pollDeadlineExpired(pollDeadlineMs)) {
          if (mountRawAvailable()) {
            uint8_t stale = (uint8_t)mountReadRawByte();
            printRxByte(stale);
          } else {
            serviceNetworkDuringMountWait();
          }
        }
        LOG_MOUNT_W("GET RA/Dec invalid payload quarantine ended at poll timeout");
        markMountFault("GET RA/Dec invalid payload after poll deadline");
        break;
      }

      bool grossJump = mountRaDecIsGrossJump(candidateRa, candidateDec);
      if (grossJump && !validationPending) {
        validationPending = true;
        validationRa = candidateRa;
        validationDec = candidateDec;
        LOG_MOUNT_W("GET RA/Dec outlier candidate: RA_deg=%.6f DEC_deg=%.6f; reading next position for confirmation",
                    candidateRa,
                    candidateDec);
        if (pollDeadlineExpired(pollDeadlineMs)) {
          LOG_MOUNT_W("GET RA/Dec confirmation could not start before poll timeout");
          markMountFault("GET RA/Dec confirmation timed out");
          break;
        }
        continue;
      }

      if (validationPending) {
        if (mountRaDecMatches(validationRa, validationDec,
                              candidateRa, candidateDec)) {
          LOG_MOUNT_I("GET RA/Dec outlier confirmed by matching next position: RA_deg=%.6f DEC_deg=%.6f",
                      candidateRa,
                      candidateDec);
        } else if (!grossJump) {
          LOG_MOUNT_W("GET RA/Dec outlier was not repeated; accepting second position: RA_deg=%.6f DEC_deg=%.6f",
                      candidateRa,
                      candidateDec);
        } else {
          LOG_MOUNT_W("GET RA/Dec confirmation inconsistent: first=%.6f,%.6f second=%.6f,%.6f",
                      validationRa,
                      validationDec,
                      candidateRa,
                      candidateDec);
          markMountFault("GET RA/Dec inconsistent gross-jump confirmation");
          break;
        }
      }

      ra = candidateRa;
      dec = candidateDec;
      updateMountReportedRaDec(ra, dec);
      LOG_MOUNT_I("GET RA/Dec OK FROM MOUNT: RA_deg=%.6f DEC_deg=%.6f RA_hours=%.6f",
                  ra, dec, ra / 15.0);
      ok = true;
      break;
    }
  } else {
    LOG_MOUNT_W("GET RA/Dec handshake failed");
  }

  endMountCommand(name);
  return ok;
}

bool readRaDecTransaction(double &ra, double &dec) {
  return readRaDecTransactionWithBudget(ra, dec, pollTimeoutMs);
}

bool getRaDec(double &ra, double &dec, bool forcePoll) {
  if (!forcePoll && cacheValid && millis() - lastMountPollMs < minClientPollIntervalMs) {
    ra = cachedRA_deg;
    dec = cachedDec_deg;
    return true;
  }

  return readRaDecTransaction(ra, dec);
}

bool getAltAzFromMount(double &alt, double &az) {
  const char* name = "GET Az/Alt Z";
  if (!beginMountCommand(name)) return false;

  bool ok = false;
  const unsigned long pollDeadlineMs = pollDeadlineAfter(pollTimeoutMs);

  if (nexstarHandshakeLockedUntil(name, pollDeadlineMs)) {
    LOG_MOUNT_D("Sending command Z");
    mountWriteByte('Z');
    safeDelay(AFTER_COMMAND_TX_DELAY_MS);

    uint8_t payload[4];

    if (mountReadExactUntil(payload, 4, pollDeadlineMs)) {
      int16_t azn = readBE16(&payload[0]);
      int16_t altn = readBE16(&payload[2]);

      az = numberToAngle(azn);
      alt = numberToAngle(altn);

      if (az < 0.0) az += 360.0;
      az = normalizeAz(az);

      updateMountReportedAltAz(alt, az);

      LOG_MOUNT_I("GET Alt/Az FROM MOUNT OK: ALT_deg=%.6f AZ_deg=%.6f", alt, az);
      ok = true;
    } else {
      LOG_MOUNT_E("GET Alt/Az failed: expected 4 bytes");
    }
  }

  endMountCommand(name);
  return ok;
}

bool getAltAz(double &alt, double &az, bool forceMountPoll) {
  // Keep the legacy parameter for callers, but normal Alt/Az is derived from
  // the latest RA/Dec read and current observer time/site. Direct Z reads are
  // reserved for explicit raw diagnostics.
  (void)forceMountPoll;
  computeAltAzFromRaDec();
  if (!mountCurrentAltAzValid) return false;
  alt = mountCurrentAlt_deg;
  az = mountCurrentAz_deg;
  return true;
}

bool gotoRaDec(double ra, double dec) {
  const char* name = "GOTO RA/Dec R";
  if (!beginMountCommand(name)) return false;

  bool ok = false;
  lastGotoCommandAccepted = false;
  asyncSlewRunning = true;

  ra = normalizeRA(ra);
  double mountRA = signedRAForMount(ra);

  int16_t ran = angleToNumber(mountRA);
  int16_t decn = angleToNumber(dec);

  LOG_MOUNT_I("GOTO RA/Dec request: RA_deg=%.6f DEC_deg=%.6f mountRA=%.6f RA_int=%d DEC_int=%d",
       ra, dec, mountRA, ran, decn);

  if (nexstarHandshakeLocked(name)) {
    mountWriteByte('R');
    safeDelay(AFTER_COMMAND_TX_DELAY_MS);
    safeDelay(BEFORE_PAYLOAD_DELAY_MS);

    mountWriteBE16(ran);
    mountWriteBE16(decn);

    // If the payload was fully written after a valid handshake, the original NexStar
    // has accepted the command. Do NOT overwrite cached/current banner position
    // with the target. Current position is updated only by actual read/poll.
    ok = true;
    lastGotoCommandAccepted = true;
    lastGotoAcceptedMs = millis();

    LOG_MOUNT_I("GOTO RA/Dec command accepted/sent; completion will be handled by caller/watch logic");
  }

  asyncSlewRunning = false;
  endMountCommand(name);
  return ok;
}

bool gotoRaDecAndWait(double ra, double dec, const char* reasonName) {
  const char* name = reasonName ? reasonName : "GOTO RA/Dec R wait";
  if (!beginMountCommand(name)) return false;

  bool ok = false;
  lastGotoCommandAccepted = false;
  asyncSlewRunning = true;

  ra = normalizeRA(ra);
  double mountRA = signedRAForMount(ra);

  int16_t ran = angleToNumber(mountRA);
  int16_t decn = angleToNumber(dec);

  LOG_MOUNT_I("%s request: RA_deg=%.6f DEC_deg=%.6f mountRA=%.6f RA_int=%d DEC_int=%d",
              name, ra, dec, mountRA, ran, decn);

  if (nexstarHandshakeLocked(name)) {
    mountWriteByte('R');
    safeDelay(AFTER_COMMAND_TX_DELAY_MS);
    safeDelay(BEFORE_PAYLOAD_DELAY_MS);

    mountWriteBE16(ran);
    mountWriteBE16(decn);

    lastGotoCommandAccepted = true;
    lastGotoAcceptedMs = millis();

    ok = waitForNexStarCompletion(name, gotoTimeoutMs);
    if (ok) {
      LOG_MOUNT_I("%s complete", name);

      // Do not fake the cache to the requested target. The original NexStar mount
      // must be re-read after '@' so SkySafari sees the actual mount-reported
      // position, not just the requested coordinates.
      invalidateCachesAfterGoto();
    }
  }

  asyncSlewRunning = false;
  endMountCommand(name);
  return ok;
}

bool gotoAltAz(double alt, double az) {
  const char* name = "GOTO Az/Alt A";
  if (!beginMountCommand(name)) return false;

  bool ok = false;
  lastGotoCommandAccepted = false;
  asyncSlewRunning = true;

  alt = clampAlt(alt);
  az = normalizeAz(az);

  double mountAz = signedAzForMount(az);
  int16_t azn = angleToNumber(mountAz);
  int16_t altn = angleToNumber(alt);

  LOG_MOUNT_I("GOTO Alt/Az request: ALT=%.6f AZ=%.6f mountAZ=%.6f AZ_int=%d ALT_int=%d",
       alt, az, mountAz, azn, altn);

  if (nexstarHandshakeLocked(name)) {
    mountWriteByte('A');
    safeDelay(AFTER_COMMAND_TX_DELAY_MS);
    safeDelay(BEFORE_PAYLOAD_DELAY_MS);

    mountWriteBE16(azn);
    mountWriteBE16(altn);

    // If the payload was fully written after a valid handshake, the original NexStar
    // has accepted the command. Do NOT overwrite cached/current banner position
    // with the target. Current position is updated only by actual read/poll.
    ok = true;
    lastGotoCommandAccepted = true;
    lastGotoAcceptedMs = millis();

    LOG_MOUNT_I("GOTO Alt/Az command accepted/sent; completion will be handled by caller/watch logic");
  }

  asyncSlewRunning = false;
  endMountCommand(name);
  return ok;
}

bool gotoAltAzAndWait(double alt, double az, const char* reasonName) {
  const char* name = reasonName ? reasonName : "GOTO Az/Alt A wait";
  if (!beginMountCommand(name)) return false;

  bool ok = false;
  lastGotoCommandAccepted = false;
  asyncSlewRunning = true;

  alt = clampAlt(alt);
  az = normalizeAz(az);

  double mountAz = signedAzForMount(az);
  int16_t azn = angleToNumber(mountAz);
  int16_t altn = angleToNumber(alt);

  LOG_MOUNT_I("%s request: ALT=%.6f AZ=%.6f mountAZ=%.6f AZ_int=%d ALT_int=%d",
              name, alt, az, mountAz, azn, altn);

  if (nexstarHandshakeLocked(name)) {
    mountWriteByte('A');
    safeDelay(AFTER_COMMAND_TX_DELAY_MS);
    safeDelay(BEFORE_PAYLOAD_DELAY_MS);

    mountWriteBE16(azn);
    mountWriteBE16(altn);

    lastGotoCommandAccepted = true;
    lastGotoAcceptedMs = millis();

    ok = waitForNexStarCompletion(name, gotoTimeoutMs);
    if (ok) {
      LOG_MOUNT_I("%s complete", name);
      invalidateCachesAfterGoto();
    }
  }

  asyncSlewRunning = false;
  endMountCommand(name);
  return ok;
}
