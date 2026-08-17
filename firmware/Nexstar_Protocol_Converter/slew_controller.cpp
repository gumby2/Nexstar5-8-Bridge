#include "slew_controller.h"

#include "logging.h"
#include "lx200_protocol.h"
#include "mount_transport.h"
#include "nexstar_protocol.h"
#include "observer_time.h"
#include "position_cache.h"
#include "settings.h"
#include "soft_alignment.h"

bool asyncSlewPending = false;
bool asyncSlewRunning = false;
static unsigned long asyncSlewEarliestMs = 0;
unsigned long lastGotoAcceptedMs = 0;

// Forward-owned completion-watch state is declared before the asynchronous
// command helpers because the helpers arm the watcher when the payload is
// actually sent.
static bool gotoCompletionWatchActive = false;
static bool gotoCompletionVerifyPending = false;
static bool gotoCompletionVerifyRequestIssued = false;
static bool gotoCompletionVerificationReadAuthorized = false;
static unsigned long gotoCompletionWatchStartMs = 0;
static unsigned long gotoCompletionWatchLastLogMs = 0;
static unsigned long gotoCompletionVerifyDueMs = 0;
static uint32_t gotoCompletionIgnoredByteCount = 0;
static uint32_t gotoCompletionFFByteCount = 0;
static unsigned long gotoCompletionFirstIgnoredMs = 0;
static unsigned long gotoCompletionLastIgnoredMs = 0;
static bool gotoCompletionHadUnexpectedByte = false;
static bool gotoCompletionHadUnexpectedFF = false;
static double gotoCompletionTargetRA_deg = 0.0;
static double gotoCompletionTargetDec_deg = 0.0;
static bool gotoCompletionTargetAltAz = false;
static double gotoCompletionTargetAlt_deg = 0.0;
static double gotoCompletionTargetAz_deg = 0.0;
static const uint8_t GOTO_COMPLETION_MAX_BYTES_PER_SERVICE = 16;
static void clearLX200GotoUiState(const char* reason);

uint32_t gotoUnexpectedByteTotal = 0;
uint32_t gotoUnexpectedFFTotal = 0;
uint32_t gotoUnexpectedByteCycles = 0;
uint32_t gotoUnexpectedFFCycles = 0;
unsigned long gotoLastUnexpectedByteMs = 0;

// A GOTO command must not wait for the handshake in the caller.  The mount
// remains single-command, but the handshake, payload spacing, and payload
// transmission are advanced one phase at a time from serviceAsyncSlew().
enum AsyncGotoCommandPhase : uint8_t {
  ASYNC_GOTO_IDLE = 0,
  ASYNC_GOTO_SEND_HANDSHAKE,
  ASYNC_GOTO_WAIT_HANDSHAKE,
  ASYNC_GOTO_SEND_COMMAND,
  ASYNC_GOTO_SEND_PAYLOAD
};

static AsyncGotoCommandPhase asyncGotoCommandPhase = ASYNC_GOTO_IDLE;
static bool asyncGotoCommandActive = false;
static bool asyncGotoCommandAltAz = false;
static double asyncGotoCommandRaDeg = 0.0;
static double asyncGotoCommandDecDeg = 0.0;
static double asyncGotoCommandAltDeg = 0.0;
static double asyncGotoCommandAzDeg = 0.0;
static unsigned long asyncGotoCommandDeadlineMs = 0;
static unsigned long asyncGotoCommandNextActionMs = 0;
static const char* asyncGotoCommandName = nullptr;

static bool asyncGotoDue(unsigned long nowMs, unsigned long dueMs) {
  return (long)(nowMs - dueMs) >= 0;
}

static bool asyncGotoDeadlineExpired(unsigned long nowMs) {
  return asyncGotoCommandDeadlineMs != 0 &&
         (long)(nowMs - asyncGotoCommandDeadlineMs) >= 0;
}

static double asyncSignedRaForMount(double raDeg) {
  raDeg = normalizeRA(raDeg);
  return raDeg > 180.0 ? 0.0 - (360.0 - raDeg) : raDeg;
}

static double asyncSignedAzForMount(double azDeg) {
  azDeg = normalizeAz(azDeg);
  return azDeg > 180.0 ? azDeg - 360.0 : azDeg;
}

static void asyncGotoStartCompletionWatch() {
  unsigned long nowMs = millis();
  gotoCompletionWatchActive = true;
  gotoCompletionVerifyPending = false;
  gotoCompletionVerifyRequestIssued = false;
  gotoCompletionVerificationReadAuthorized = false;
  gotoCompletionWatchStartMs = nowMs;
  gotoCompletionWatchLastLogMs = 0;
  gotoCompletionVerifyDueMs = 0;
  gotoCompletionIgnoredByteCount = 0;
  gotoCompletionFFByteCount = 0;
  gotoCompletionFirstIgnoredMs = 0;
  gotoCompletionLastIgnoredMs = 0;
  gotoCompletionHadUnexpectedByte = false;
  gotoCompletionHadUnexpectedFF = false;
  gotoCompletionTargetAltAz = asyncGotoCommandAltAz;
  if (asyncGotoCommandAltAz) {
    gotoCompletionTargetAlt_deg = asyncGotoCommandAltDeg;
    gotoCompletionTargetAz_deg = asyncGotoCommandAzDeg;
  } else {
    gotoCompletionTargetRA_deg = asyncGotoCommandRaDeg;
    gotoCompletionTargetDec_deg = asyncGotoCommandDecDeg;
  }
}

static bool startAsyncGotoCommand(bool altAz,
                                   double first,
                                   double second) {
  if (asyncGotoCommandActive || mountBusy || asyncSlewRunning) return false;

  asyncGotoCommandAltAz = altAz;
  if (altAz) {
    asyncGotoCommandAltDeg = clampAlt(first);
    asyncGotoCommandAzDeg = normalizeAz(second);
    asyncGotoCommandName = "queued Alt/Az GOTO";
  } else {
    asyncGotoCommandRaDeg = normalizeRA(first);
    asyncGotoCommandDecDeg = second;
    asyncGotoCommandName = "queued RA/Dec GOTO";
  }

  if (!beginMountCommand(asyncGotoCommandName)) return false;

  asyncGotoCommandActive = true;
  asyncGotoCommandPhase = ASYNC_GOTO_SEND_HANDSHAKE;
  asyncGotoCommandDeadlineMs = pollTimeoutMs == 0 ? 0 : millis() + pollTimeoutMs;
  asyncGotoCommandNextActionMs = millis() + COOLDOWN_MS;
  mountTraceBegin();
  mountTraceSetContext(MOUNT_TRACE_GOTO_HANDSHAKE);
  asyncSlewRunning = true;
  lastGotoCommandAccepted = false;
  return true;
}

static void failAsyncGotoCommand(const char* reason) {
  LOG_MOUNT_W("%s", reason ? reason : "asynchronous GOTO failed");
  markMountFault(String(reason ? reason : "asynchronous GOTO failed"));
  asyncGotoCommandActive = false;
  asyncGotoCommandPhase = ASYNC_GOTO_IDLE;
  asyncGotoCommandDeadlineMs = 0;
  asyncGotoCommandNextActionMs = 0;
  asyncSlewRunning = false;
  lastGotoCommandAccepted = false;
  endMountCommand(asyncGotoCommandName ? asyncGotoCommandName : "queued GOTO");
  softAlignmentCancelPendingGoto();
  clearLX200GotoUiState("queued GOTO failed before mount command acceptance");
  scheduleNextMountCommand();
}

static void serviceAsyncGotoCommand() {
  if (!asyncGotoCommandActive) return;

  unsigned long nowMs = millis();
  if (asyncGotoDeadlineExpired(nowMs)) {
    failAsyncGotoCommand("queued GOTO poll timeout before mount command acceptance");
    return;
  }

  if (asyncGotoCommandPhase == ASYNC_GOTO_SEND_HANDSHAKE) {
    if (!asyncGotoDue(nowMs, asyncGotoCommandNextActionMs)) return;
    mountTraceSetContext(MOUNT_TRACE_GOTO_HANDSHAKE);
    discardMountInput(asyncGotoCommandName ? asyncGotoCommandName : "queued GOTO");
    mountWriteByte('?');
    asyncGotoCommandPhase = ASYNC_GOTO_WAIT_HANDSHAKE;
    asyncGotoCommandNextActionMs = nowMs + AFTER_HANDSHAKE_TX_DELAY_MS;
    return;
  }

  if (asyncGotoCommandPhase == ASYNC_GOTO_WAIT_HANDSHAKE) {
    if (!asyncGotoDue(nowMs, asyncGotoCommandNextActionMs)) return;

    uint8_t consumed = 0;
    while (mountRawAvailable() && consumed++ < 16) {
      uint8_t b = (uint8_t)mountReadRawByte();
      printRxByte(b);
      markMountResponse();
      if (b == '#') {
        mountTraceSetContext(MOUNT_TRACE_GOTO_COMMAND);
        asyncGotoCommandPhase = ASYNC_GOTO_SEND_COMMAND;
        asyncGotoCommandNextActionMs = millis() + COOLDOWN_MS;
        return;
      }
      LOG_MOUNT_W("%s discarded stale handshake byte 0x%02X '%c'",
                  asyncGotoCommandName ? asyncGotoCommandName : "queued GOTO",
                  b,
                  isPrintableByte(b) ? b : '.');
    }
    return;
  }

  if (asyncGotoCommandPhase == ASYNC_GOTO_SEND_COMMAND) {
    if (!asyncGotoDue(nowMs, asyncGotoCommandNextActionMs)) return;
    mountTraceSetContext(MOUNT_TRACE_GOTO_COMMAND);
    mountWriteByte(asyncGotoCommandAltAz ? 'A' : 'R');
    asyncGotoCommandPhase = ASYNC_GOTO_SEND_PAYLOAD;
    asyncGotoCommandNextActionMs = nowMs + AFTER_COMMAND_TX_DELAY_MS + BEFORE_PAYLOAD_DELAY_MS;
    return;
  }

  if (asyncGotoCommandPhase == ASYNC_GOTO_SEND_PAYLOAD) {
    if (!asyncGotoDue(nowMs, asyncGotoCommandNextActionMs)) return;

    mountTraceSetContext(MOUNT_TRACE_GOTO_PAYLOAD);

    if (asyncGotoCommandAltAz) {
      mountWriteBE16(angleToNumber(asyncSignedAzForMount(asyncGotoCommandAzDeg)));
      mountWriteBE16(angleToNumber(asyncGotoCommandAltDeg));
    } else {
      mountWriteBE16(angleToNumber(asyncSignedRaForMount(asyncGotoCommandRaDeg)));
      mountWriteBE16(angleToNumber(asyncGotoCommandDecDeg));
    }

    lastGotoCommandAccepted = true;
    lastGotoAcceptedMs = millis();
    asyncGotoStartCompletionWatch();
    mountTraceSetContext(MOUNT_TRACE_GOTO_COMPLETION);
    asyncGotoCommandActive = false;
    asyncGotoCommandPhase = ASYNC_GOTO_IDLE;
    asyncGotoCommandDeadlineMs = 0;
    asyncGotoCommandNextActionMs = 0;
    endMountCommand(asyncGotoCommandName ? asyncGotoCommandName : "queued GOTO");
    LOG_MOUNT_I("%s payload sent; completion watcher now owns mount UART",
                asyncGotoCommandName ? asyncGotoCommandName : "Queued GOTO");
  }
}

QueuedGotoType queuedGotoType = QUEUED_GOTO_NONE;
static double queuedGotoRA_deg = 0.0;
static double queuedGotoDec_deg = 0.0;
static double queuedGotoAlt_deg = 0.0;
static double queuedGotoAz_deg = 0.0;
static uint8_t queuedGotoSource = LX_SRC_WIFI;
static bool queuedGotoAlignmentTarget = true;
unsigned long queuedGotoMs = 0;
static unsigned long queuedGotoLastLogMs = 0;
static const unsigned long GOTO_QUEUE_LOG_MS = 5000UL;
uint32_t gotoQueueAccepted = 0;
uint32_t gotoQueueStarted = 0;
uint32_t gotoQueueTimedOut = 0;
uint32_t gotoQueueReplaced = 0;
uint32_t nudgeGotoQueueRequests = 0;
uint32_t gotoQueueImmediateAcks = 0;
uint32_t queuedGotoPositionCacheReplies = 0;

// SkySafari/LX200 UI slew-state helper.
// This is intentionally separate from the real NexStar mount busy/watch flags:
// - Real mount GOTO remains single-command and cannot be aborted.
// - SkySafari can get stuck showing Stop if our app-side GOTO state stays active
//   through post-GOTO verification or after a harmless :Q# UI stop request.
bool lx200GotoUiActive = false;
uint8_t lx200GotoUiSource = LX_SRC_WIFI;
unsigned long lx200GotoUiStartedMs = 0;
static unsigned long lx200GotoUiCompletedMs = 0;
uint32_t lx200GotoUiStartedCount = 0;
uint32_t lx200GotoUiCompletedCount = 0;
uint32_t lx200GotoUiStopRequests = 0;

// Non-blocking SkySafari GOTO completion watcher.
// Original NexStar GOTO is still single-command: after R payload is sent,
// no E mount query is allowed until final '@' arrives.
static const unsigned long GOTO_COMPLETION_WATCH_LOG_MS = 15000;
static const unsigned long POST_GOTO_VERIFY_DELAY_MS = 750;
const unsigned long BT_POST_GOTO_FAST_POLL_WINDOW_MS = 20000;
bool lastGotoCommandAccepted = false;

double targetRA_deg = 0.0;
double targetDec_deg = 0.0;
static double pendingRA_deg = 0.0;
static double pendingDec_deg = 0.0;
static double pendingAlt_deg = 0.0;
static double pendingAz_deg = 0.0;
static bool displayGotoTargetValid = false;
static bool displayGotoTargetAltAz = false;
static double displayRequestedRa_deg = 0.0;
static double displayRequestedDec_deg = 0.0;
static double displayRequestedAlt_deg = 0.0;
static double displayRequestedAz_deg = 0.0;
static double pendingNudgeAltDelta = 0.0;
static double pendingNudgeAzDelta = 0.0;
bool asyncAltAzSlewPending = false;
static unsigned long asyncAltAzSlewEarliestMs = 0;
bool asyncNudgePending = false;
bool asyncRaDecReadPending = false;

static void clearQueuedGoto(const char* reason) {
  if (queuedGotoType != QUEUED_GOTO_NONE) {
    LOG_MOUNT_I("Clearing queued GOTO type=%s reason=%s",
                queuedGotoTypeName(queuedGotoType),
                reason ? reason : "none");
  }
  queuedGotoType = QUEUED_GOTO_NONE;
  queuedGotoLastLogMs = 0;
}

bool nudgeRelativeAltAz(double altDelta, double azDelta) {
  // Web/Alpaca/local nudges use the same GOTO queue path as SkySafari nudges.
  return queueRelativeAltAzGoto(altDelta, azDelta, LX_SRC_WIFI, "relative nudge while mount busy");
}

bool queueRelativeAltAzGoto(double altDelta, double azDelta, uint8_t source, const char* reason) {
  double alt = 0.0;
  double az = 0.0;
  unsigned long ageMs = 0;

  // Application-side nudges must not perform their own Z/E mount reads.
  // They use the same cached position API used by SkySafari/Stellarium polling.
  if (!mountPositionApiAltAz(alt, az, &ageMs)) {
    LOG_MOUNT_W("Nudge-to-GOTO rejected: mount-position API Alt/Az cache is not valid");
    return false;
  }

  double newAlt = clampAlt(alt + altDelta);
  double newAz = normalizeAz(az + azDelta);
  nudgeGotoQueueRequests++;

  LOG_MOUNT_I("Nudge-to-GOTO request source=%s age=%lu ms: Alt %.6f -> %.6f, Az %.6f -> %.6f",
              lx200SourceName(source),
              (unsigned long)ageMs,
              alt,
              newAlt,
              az,
              newAz);

  if (mountCommandPathBusy()) {
    return enqueueGotoAltAz(newAlt, newAz, source, reason ? reason : "nudge while mount busy", false);
  }

  queueAsyncAltAzSlew(newAlt, newAz, false);
  return true;
}

void markLX200GotoUiStarted(uint8_t source, const char* detail) {
  lx200GotoUiActive = true;
  lx200GotoUiSource = source;
  lx200GotoUiStartedMs = millis();
  lx200GotoUiStartedCount++;
  LOG_SKY_I("LX200 %s UI GOTO state STARTED: %s", lx200SourceName(source), detail ? detail : "goto accepted");
}

static void clearLX200GotoUiState(const char* reason) {
  if (lx200GotoUiActive) {
    unsigned long ageMs = millis() - lx200GotoUiStartedMs;
    LOG_SKY_I("LX200 %s UI GOTO state CLEARED after %lu ms: %s",
              lx200SourceName(lx200GotoUiSource),
              (unsigned long)ageMs,
              reason ? reason : "complete");
    lx200GotoUiCompletedCount++;
  } else {
    LOG_SKY_D("LX200 UI GOTO state already idle: %s", reason ? reason : "clear requested");
  }
  lx200GotoUiActive = false;
  lx200GotoUiCompletedMs = millis();
}

void handleLX200StopUiRequest(uint8_t source) {
  lx200GotoUiStopRequests++;

  // Cancel only app-side GOTO work that has not yet reached the mount.
  // Never send an abort command and never clear the real completion watch while
  // the original NexStar is executing a GOTO, because that mount must run to '@'.
  bool cancelledPending = false;
  if (!asyncSlewRunning && !gotoCompletionWatchActive && !gotoCompletionVerifyPending) {
    if (hasQueuedGoto()) {
      clearQueuedGoto("LX200 :Q# stop before mount command started");
      cancelledPending = true;
    }
    if (asyncSlewPending) {
      asyncSlewPending = false;
      cancelledPending = true;
      LOG_SKY_I("LX200 %s :Q# cleared pending RA/Dec async slew before mount command started", lx200SourceName(source));
    }
    if (asyncAltAzSlewPending) {
      asyncAltAzSlewPending = false;
      cancelledPending = true;
      LOG_SKY_I("LX200 %s :Q# cleared pending Alt/Az async slew before mount command started", lx200SourceName(source));
    }
  }

  if (cancelledPending) softAlignmentCancelPendingGoto();
  clearLX200GotoUiState(cancelledPending ? "LX200 :Q# stop/cancel before mount command" : "LX200 :Q# UI stop; real NexStar abort unsupported");
}

void clearPendingReadRequestsForLX200Goto(const char* srcName) {
  bool hadPending = asyncRaDecReadPending;

  asyncRaDecReadPending = false;

  if (hadPending) {
    LOG_SKY_D("LX200 %s GOTO cleared pending read request(s) before mount command", srcName);
  }
}

bool mountCommandPathBusy() {
  return mountBusy || asyncSlewRunning || asyncSlewPending || asyncAltAzSlewPending ||
         asyncNudgePending || asyncRaDecReadPending || mountPositionReadPending() ||
         gotoCompletionWatchActive ||
         (gotoCompletionVerifyPending && !gotoCompletionVerificationReadAuthorized);
}

bool gotoQueueSlewInProgress() {
  return asyncSlewRunning || gotoCompletionWatchActive || gotoCompletionVerifyPending;
}

unsigned long effectiveGotoTimeoutMs() {
  // The configured GOTO timeout applies to queued requests unless a slew is
  // already in progress; the active slew owns the mount until completion or
  // its same configured timeout.
  // During an active slew/completion watch, timeout is deferred until that slew clears.
  if (gotoQueueSlewInProgress()) return 0UL;
  return gotoTimeoutMs;
}

const char* queuedGotoTypeName(QueuedGotoType t) {
  if (t == QUEUED_GOTO_RADEC) return "RA/Dec";
  if (t == QUEUED_GOTO_ALTAZ) return "Alt/Az";
  return "none";
}

bool hasQueuedGoto() {
  return queuedGotoType != QUEUED_GOTO_NONE;
}

unsigned long queuedGotoAgeMs() {
  return hasQueuedGoto() ? millis() - queuedGotoMs : 0UL;
}

bool queuedGotoOrSlewActive() {
  return hasQueuedGoto() || asyncSlewPending || asyncAltAzSlewPending ||
         asyncSlewRunning || gotoCompletionWatchActive || gotoCompletionVerifyPending;
}

bool slewControllerBusy() {
  return mountCommandPathBusy();
}

bool slewControllerPendingOrRunning() {
  // Admission checks used by the web UI must include the transport lock, not
  // only the application-side pending flags.  In particular, a serialized
  // background E read sets mountBusy while it waits for the mount response.
  // Accepting a GOTO during that window makes the UI report it as accepted
  // even though the read can still run to its timeout first.
  return mountCommandPathBusy() || hasQueuedGoto();
}

bool lx200GotoUiIsActive() {
  return lx200GotoUiActive;
}

bool gotoCompletionWatchIsActive() {
  return gotoCompletionWatchActive;
}

bool gotoCompletionVerifyIsPending() {
  return gotoCompletionVerifyPending;
}

bool beginPostGotoVerificationRead() {
  if (!gotoCompletionVerifyPending) return false;
  gotoCompletionVerificationReadAuthorized = true;
  return true;
}

void cancelPostGotoVerificationRead() {
  gotoCompletionVerificationReadAuthorized = false;
}

void markGotoQueueImmediateAck(const char* protocol, const char* detail) {
  gotoQueueImmediateAcks++;
  LOG_MOUNT_I("Queued GOTO caller acknowledged immediately: protocol=%s detail=%s activeQueue=%s",
              protocol ? protocol : "unknown",
              detail ? detail : "",
              hasQueuedGoto() ? "yes" : "no");
}

bool enqueueGotoRaDec(double raDeg, double decDeg, uint8_t source, const char* reason,
                      bool alignmentTarget) {
  if (hasQueuedGoto()) {
    gotoQueueReplaced++;
    LOG_MOUNT_W("Replacing existing queued GOTO type=%s with new RA/Dec GOTO; old queued age=%lu ms",
                queuedGotoTypeName(queuedGotoType),
                (unsigned long)(millis() - queuedGotoMs));
  }

  queuedGotoType = QUEUED_GOTO_RADEC;
  queuedGotoAlignmentTarget = alignmentTarget;
  queuedGotoRA_deg = normalizeRA(raDeg);
  queuedGotoDec_deg = decDeg;
  queuedGotoSource = source;
  queuedGotoMs = millis();
  queuedGotoLastLogMs = 0;
  gotoQueueAccepted++;

  targetRA_deg = queuedGotoRA_deg;
  targetDec_deg = queuedGotoDec_deg;
  lastGotoAcceptedMs = millis();

  if (alignmentTarget) {
    softAlignmentMarkGoto(queuedGotoRA_deg, queuedGotoDec_deg);
  } else if (softAlignmentHasPendingGoto()) {
    softAlignmentCancelPendingGoto();
  }

  LOG_MOUNT_I("Queued RA/Dec GOTO waiting for mount idle: RA_deg=%.6f DEC_deg=%.6f source=%s reason=%s timeout=%lu ms",
              queuedGotoRA_deg,
              queuedGotoDec_deg,
              lx200SourceName(source),
              reason ? reason : "busy",
              gotoTimeoutMs);
  return true;
}

bool enqueueGotoAltAz(double altDeg, double azDeg, uint8_t source, const char* reason,
                      bool alignmentTarget) {
  if (hasQueuedGoto()) {
    gotoQueueReplaced++;
    LOG_MOUNT_W("Replacing existing queued GOTO type=%s with new Alt/Az GOTO; old queued age=%lu ms",
                queuedGotoTypeName(queuedGotoType),
                (unsigned long)(millis() - queuedGotoMs));
  }

  queuedGotoType = QUEUED_GOTO_ALTAZ;
  queuedGotoAlignmentTarget = alignmentTarget;
  queuedGotoAlt_deg = clampAlt(altDeg);
  queuedGotoAz_deg = normalizeAz(azDeg);
  queuedGotoSource = source;
  queuedGotoMs = millis();
  queuedGotoLastLogMs = 0;
  gotoQueueAccepted++;

  lastGotoAcceptedMs = millis();

  if (alignmentTarget) {
    double raDeg = 0.0;
    double decDeg = 0.0;
    if (altAzToRaDec(queuedGotoAlt_deg, queuedGotoAz_deg, raDeg, decDeg)) {
      softAlignmentMarkGoto(raDeg, decDeg);
    }
  } else if (softAlignmentHasPendingGoto()) {
    softAlignmentCancelPendingGoto();
  }

  LOG_MOUNT_I("Queued Alt/Az GOTO waiting for mount idle: ALT_deg=%.6f AZ_deg=%.6f source=%s reason=%s timeout=%lu ms",
              queuedGotoAlt_deg,
              queuedGotoAz_deg,
              lx200SourceName(source),
              reason ? reason : "busy",
              gotoTimeoutMs);
  return true;
}

void serviceGotoQueue() {
  if (!hasQueuedGoto()) return;

  unsigned long nowMs = millis();
  unsigned long ageMs = nowMs - queuedGotoMs;
  unsigned long timeoutMs = effectiveGotoTimeoutMs();

  if (timeoutMs > 0UL && ageMs > timeoutMs) {
    gotoQueueTimedOut++;
    LOG_MOUNT_W("Queued %s GOTO timed out after %lu ms waiting for mount idle; timeout=%lu ms; command dropped",
                queuedGotoTypeName(queuedGotoType),
                (unsigned long)ageMs,
                timeoutMs);
    clearQueuedGoto("timeout");
    softAlignmentCancelPendingGoto();
    clearLX200GotoUiState("queued GOTO timed out before mount command started");
    return;
  }

  if (mountCommandPathBusy()) {
    if (queuedGotoLastLogMs == 0 || nowMs - queuedGotoLastLogMs >= GOTO_QUEUE_LOG_MS) {
      queuedGotoLastLogMs = nowMs;
      LOG_MOUNT_I("Queued %s GOTO still waiting for mount idle; age=%lu ms timeout=%lu ms%s",
                  queuedGotoTypeName(queuedGotoType),
                  (unsigned long)ageMs,
                  timeoutMs,
                  timeoutMs == 0UL ? " (deferred while slew in progress)" : "");
    }
    return;
  }

  QueuedGotoType type = queuedGotoType;
  double ra = queuedGotoRA_deg;
  double dec = queuedGotoDec_deg;
  double alt = queuedGotoAlt_deg;
  double az = queuedGotoAz_deg;

  clearPendingReadRequestsForLX200Goto(lx200SourceName(queuedGotoSource));
  clearQueuedGoto("starting");
  gotoQueueStarted++;

  if (type == QUEUED_GOTO_RADEC) {
    LOG_MOUNT_I("Starting queued RA/Dec GOTO now after wait: RA_deg=%.6f DEC_deg=%.6f", ra, dec);
    queueAsyncSlew(ra, dec);
  } else if (type == QUEUED_GOTO_ALTAZ) {
    LOG_MOUNT_I("Starting queued Alt/Az GOTO now after wait: ALT_deg=%.6f AZ_deg=%.6f", alt, az);
    queueAsyncAltAzSlew(alt, az, queuedGotoAlignmentTarget);
  }
}

void queueAsyncSlew(double raDeg, double decDeg) {
  if (!softAlignmentHasPendingGoto() || softAlignmentIsSyncReady()) {
    softAlignmentMarkGoto(raDeg, decDeg);
  }
  softAlignmentCorrectTargetRaDec(raDeg, decDeg, pendingRA_deg, pendingDec_deg);
  pendingRA_deg = normalizeRA(pendingRA_deg);
  // A pointing correction must never turn a visible true-sky target into a
  // below-horizon raw-mount target.  The public target was already checked
  // above, but the transformed coordinates are what the mount evaluates.
  // Reject the correction and send the original safe target in that case.
  if (softAlignmentEnabled() && softAlignmentHasModel() && siteValid && timeValid) {
    double correctedAlt = 0.0;
    if (!targetAltitudeFromRaDec(pendingRA_deg, pendingDec_deg, correctedAlt) || correctedAlt < 0.0) {
      LOG_MOUNT_W("Alignment correction rejected for horizon safety: true RA_deg=%.6f DEC_deg=%.6f -> raw RA_deg=%.6f DEC_deg=%.6f rawAlt=%.3f; using uncorrected target",
                  raDeg, decDeg, pendingRA_deg, pendingDec_deg, correctedAlt);
      pendingRA_deg = normalizeRA(raDeg);
      pendingDec_deg = decDeg;
    }
  }
  // Keep the public destination as the user's true-sky request; the pending
  // values are the corrected coordinates sent to the raw mount protocol.
  targetRA_deg = normalizeRA(raDeg);
  targetDec_deg = decDeg;
  displayGotoTargetValid = true;
  displayGotoTargetAltAz = false;
  displayRequestedRa_deg = targetRA_deg;
  displayRequestedDec_deg = decDeg;
  displayRequestedAlt_deg = 0.0;
  displayRequestedAz_deg = 0.0;
  asyncSlewEarliestMs = millis() + 750;
  lastGotoAcceptedMs = millis();
  asyncSlewPending = true;
  LOG_MOUNT_I("Queued async slew RA_deg=%.6f DEC_deg=%.6f", pendingRA_deg, pendingDec_deg);
}

void queueAsyncAltAzSlew(double altDeg, double azDeg, bool alignmentTarget) {
  if (alignmentTarget && (!softAlignmentHasPendingGoto() || softAlignmentIsSyncReady())) {
    double raDeg = 0.0;
    double decDeg = 0.0;
    if (altAzToRaDec(altDeg, azDeg, raDeg, decDeg)) {
      softAlignmentMarkGoto(raDeg, decDeg);
    }
  }
  softAlignmentCorrectTargetAltAz(altDeg, azDeg, pendingAlt_deg, pendingAz_deg);
  asyncAltAzSlewEarliestMs = millis() + 750;
  lastGotoAcceptedMs = millis();
  asyncAltAzSlewPending = true;
  displayGotoTargetValid = true;
  displayGotoTargetAltAz = true;
  displayRequestedAlt_deg = clampAlt(altDeg);
  displayRequestedAz_deg = normalizeAz(azDeg);
  displayRequestedRa_deg = 0.0;
  displayRequestedDec_deg = 0.0;
  LOGI("Queued async Alt/Az slew ALT_deg=%.6f AZ_deg=%.6f", pendingAlt_deg, pendingAz_deg);
}

bool gotoDisplayTargetValid() { return displayGotoTargetValid; }
bool gotoDisplayTargetIsAltAz() { return displayGotoTargetAltAz; }
double gotoDisplayRequestedRaDeg() { return displayRequestedRa_deg; }
double gotoDisplayRequestedDecDeg() { return displayRequestedDec_deg; }
double gotoDisplayCorrectedRaDeg() { return pendingRA_deg; }
double gotoDisplayCorrectedDecDeg() { return pendingDec_deg; }
double gotoDisplayRequestedAltDeg() { return displayRequestedAlt_deg; }
double gotoDisplayRequestedAzDeg() { return displayRequestedAz_deg; }
double gotoDisplayCorrectedAltDeg() { return pendingAlt_deg; }
double gotoDisplayCorrectedAzDeg() { return pendingAz_deg; }

void queueAsyncNudge(double altDelta, double azDelta) {
  pendingNudgeAltDelta = altDelta;
  pendingNudgeAzDelta = azDelta;
  asyncNudgePending = true;
  LOGI("Queued async nudge ALT_delta=%.6f AZ_delta=%.6f", pendingNudgeAltDelta, pendingNudgeAzDelta);
}

void queueAsyncRaDecRead() {
  asyncRaDecReadPending = true;
}

void queueAsyncAltAzRead() {
  // The public Alt/Az read is fulfilled by a fresh RA/Dec transaction; Alt/Az
  // is derived locally from that position and the current observer state.
  asyncRaDecReadPending = true;
}

void serviceGotoCompletionWatch() {
  if (!gotoCompletionWatchActive && !gotoCompletionVerifyPending) return;

  unsigned long nowMs = millis();

  if (gotoCompletionWatchActive) {
    uint8_t consumed = 0;
    while (mountRawAvailable() && consumed++ < GOTO_COMPLETION_MAX_BYTES_PER_SERVICE) {
      uint8_t b = (uint8_t)mountReadRawByte();
      printRxByte(b);
      markMountResponse();

      if (b == NEXSTAR_GOTO_COMPLETION_BYTE) {
        // NexStar GOTO completion is defined only by '@'. Every other byte,
        // including 0xFF, remains diagnostic input and never completes a GOTO.
        LOG_MOUNT_I("GOTO completion byte summary before '@': ignored=%lu 0xFF=%lu firstIgnoredMs=%lu lastIgnoredMs=%lu",
                    (unsigned long)gotoCompletionIgnoredByteCount,
                    (unsigned long)gotoCompletionFFByteCount,
                    (unsigned long)gotoCompletionFirstIgnoredMs,
                    (unsigned long)gotoCompletionLastIgnoredMs);
        LOG_MOUNT_I("SkySafari GOTO completion '@' received; clearing LX200 UI slew state before the RA/Dec verification read");

        // The original NexStar is now done with the GOTO.  Do not wait for the
        // slower post-GOTO RA/Dec verification before telling app clients that the
        // slew is complete.  SkySafari may keep its Goto/Stop button stuck on
        // Stop if :D# continues to imply slewing or if GR/GD still show the old
        // pre-GOTO cached coordinates.
        asyncSlewRunning = false;
        clearLX200GotoUiState("NexStar final '@' received");

        if (gotoCompletionTargetAltAz) {
          invalidateCachesAfterGoto();
          LOG_MOUNT_I("Alt/Az GOTO completion received; waiting for the next RA/Dec read to derive Alt/Az");
        } else {
          LOG_MOUNT_I("RA/Dec GOTO completion received; retaining last verified mount position until fresh verification");
        }

        gotoCompletionWatchActive = false;
        gotoCompletionVerifyPending = true;
        gotoCompletionVerifyRequestIssued = false;
        gotoCompletionVerificationReadAuthorized = false;
        gotoCompletionVerifyDueMs = nowMs + POST_GOTO_VERIFY_DELAY_MS;
        gotoCompletionWatchLastLogMs = 0;
        scheduleNextMountCommand(nowMs);
        return;
      }

      unsigned long elapsedMs = nowMs - gotoCompletionWatchStartMs;
      gotoCompletionIgnoredByteCount++;
      gotoUnexpectedByteTotal++;
      gotoLastUnexpectedByteMs = millis();
      if (!gotoCompletionHadUnexpectedByte) {
        gotoCompletionHadUnexpectedByte = true;
        gotoUnexpectedByteCycles++;
      }
      if (gotoCompletionIgnoredByteCount == 1) gotoCompletionFirstIgnoredMs = elapsedMs;
      gotoCompletionLastIgnoredMs = elapsedMs;
      if (b == 0xFF) {
        gotoCompletionFFByteCount++;
        gotoUnexpectedFFTotal++;
        if (!gotoCompletionHadUnexpectedFF) {
          gotoCompletionHadUnexpectedFF = true;
          gotoUnexpectedFFCycles++;
        }
      }
      LOG_MOUNT_W("SkySafari GOTO completion watch ignored byte #%lu +%lu ms 0x%02X '%c'",
                  (unsigned long)gotoCompletionIgnoredByteCount,
                  (unsigned long)elapsedMs,
                  b,
                  isPrintableByte(b) ? b : '.');
    }

    if (gotoCompletionWatchLastLogMs == 0 || nowMs - gotoCompletionWatchLastLogMs >= GOTO_COMPLETION_WATCH_LOG_MS) {
      gotoCompletionWatchLastLogMs = nowMs;
      LOG_MOUNT_I("SkySafari GOTO still waiting for NexStar final '@' before post-GOTO RA/Dec query; elapsed=%lu ms",
                  (unsigned long)(nowMs - gotoCompletionWatchStartMs));
    }

    if (gotoTimeoutMs > 0UL && nowMs - gotoCompletionWatchStartMs >= gotoTimeoutMs) {
      LOG_MOUNT_I("GOTO completion byte summary at timeout: ignored=%lu 0xFF=%lu firstIgnoredMs=%lu lastIgnoredMs=%lu",
                  (unsigned long)gotoCompletionIgnoredByteCount,
                  (unsigned long)gotoCompletionFFByteCount,
                  (unsigned long)gotoCompletionFirstIgnoredMs,
                  (unsigned long)gotoCompletionLastIgnoredMs);
      LOG_MOUNT_W("SkySafari GOTO timed out waiting for final '@'; not sending RA/Dec verification because mount completion is unknown");
      gotoCompletionWatchActive = false;
      gotoCompletionVerifyPending = false;
      gotoCompletionVerifyRequestIssued = false;
      gotoCompletionVerificationReadAuthorized = false;
      asyncSlewRunning = false;
      softAlignmentCancelPendingGoto();
      clearLX200GotoUiState("GOTO completion watch timed out");
      scheduleNextMountCommand(nowMs);
    }
    return;
  }

  if (gotoCompletionVerifyPending) {
    if ((long)(nowMs - gotoCompletionVerifyDueMs) < 0) return;
    if (mountBusy) return;
    if (gotoCompletionVerifyRequestIssued) return;

    // This is a one-shot handoff to the serialized position reader. The
    // pending flag remains set until the read completes, but the request must
    // not be emitted again on every loop iteration.
    gotoCompletionVerifyRequestIssued = true;
    gotoCompletionVerifyDueMs = 0;
    mountTraceSetContext(MOUNT_TRACE_POST_GOTO_VERIFY);
    LOG_MOUNT_I("Post-GOTO verification requested through serialized background E-read");
    requestMountPositionRead(true, "post-GOTO verification");
  }
}

void completePostGotoVerification(bool success) {
  if (!gotoCompletionVerifyPending) return;
  gotoCompletionVerifyPending = false;
  gotoCompletionVerifyRequestIssued = false;
  gotoCompletionVerificationReadAuthorized = false;
  asyncSlewRunning = false;
  if (success) {
    computeAltAzFromRaDec();
    LOG_MOUNT_I("Post-GOTO verification succeeded from fresh mount RA/Dec");
    softAlignmentMarkGotoPositionReady(true);
  } else {
    LOG_MOUNT_W("Post-GOTO verification failed; retaining last verified cache");
    softAlignmentCancelPendingGoto();
  }
  gotoCompletionTargetAltAz = false;
  LOG_MOUNT_I("Post-GOTO verification finished");
}

void serviceAsyncSlew() {
  if (asyncGotoCommandActive) {
    serviceAsyncGotoCommand();
    return;
  }

  if (mountBusy || asyncSlewRunning) return;

  if (asyncRaDecReadPending) {
    LOGI("Starting queued RA/Dec read now");
    asyncRaDecReadPending = false;
    requestMountPositionRead(false, "queued RA/Dec read");
    return;
  }

  if (asyncNudgePending) {
    LOGI("Starting queued nudge request now; it will route through the Alt/Az GOTO queue path");
    asyncNudgePending = false;
    if (nudgeRelativeAltAz(pendingNudgeAltDelta, pendingNudgeAzDelta)) {
      LOGI("Queued nudge converted to Alt/Az GOTO request");
      invalidateCachesAfterGoto();
    } else {
      LOGW("Queued nudge failed");
    }
    return;
  }

  if (asyncSlewPending) {
    if ((long)(millis() - asyncSlewEarliestMs) < 0) return;
    LOG_MOUNT_I("Starting queued async RA/Dec slew now");
    asyncSlewPending = false;
    if (!startAsyncGotoCommand(false, pendingRA_deg, pendingDec_deg)) {
      asyncSlewPending = true;
      return;
    }
    LOG_MOUNT_I("Queued RA/Dec GOTO handshake scheduled; main loop remains available while waiting for '#'");
    return;
  }

  if (asyncAltAzSlewPending) {
    if ((long)(millis() - asyncAltAzSlewEarliestMs) < 0) return;
    LOGI("Starting queued async Alt/Az slew now");
    asyncAltAzSlewPending = false;
    if (!startAsyncGotoCommand(true, pendingAlt_deg, pendingAz_deg)) {
      asyncAltAzSlewPending = true;
      return;
    }
    LOGI("Queued Alt/Az GOTO handshake scheduled; main loop remains available while waiting for '#'");
    return;
  }
}
