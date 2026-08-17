# Portable NexStar Mount Scheduler, Poll, and GOTO Design

This document captures the mount-communication design in a form that can be
transferred to another firmware or host project. It is intentionally separate
from a release version and from the web UI. The design applies to an original
NexStar 5/8-style serial mount that accepts one command at a time.

## Design objective

Keep the mount UART as a single serialized command stream while allowing the
network, Bluetooth, Telnet, Alpaca, LX200, and web UI services to remain
responsive. All clients request work or read a cache; they do not run their own
mount transaction.

The central rule is:

> At most one owner may interact with the mount UART at any instant.

That owner may be a background position read, a GOTO transaction, the GOTO
completion watcher, or a post-GOTO verification read.

## NexStar protocol invariants

- UART is 9600 baud, 8 data bits, no parity, 1 stop bit.
- The mount is single-command. Never overlap a read, GOTO, nudge, or diagnostic.
- For commands that require it, send `?` and wait for `#` before sending the
  command byte.
- A normal RA/Dec read sends `E` and receives four big-endian signed 16-bit
  values: RA followed by Dec.
- An Alt/Az GOTO sends `A` followed by big-endian Az and Alt values.
- An RA/Dec GOTO sends `R` followed by big-endian RA and Dec values.
- A completed GOTO eventually returns `@`.
- Do not send `E` or `Z` while a GOTO is active or while its completion is
  unknown.
- Abort is not assumed to be supported. A client stop request may clear the
  application UI state, but it must not pretend that the physical mount was
  aborted.
- Preserve the signed-angle conversion and big-endian byte order. RA and Az
  values above 180 degrees are encoded as their negative wrapped equivalent.

## State model

Use explicit state rather than independent boolean checks in each protocol
handler. The equivalent states are:

```text
IDLE
  -> READ_PENDING       when a scheduled or client-demanded read is requested
  -> GOTO_QUEUED        when a GOTO arrives while the path is occupied
  -> GOTO_PENDING       when a GOTO is accepted and waiting for its launch time

READ_ACTIVE
  -> IDLE               after a valid response
  -> RETRY/BACKOFF      after timeout or invalid data

GOTO_ACTIVE
  -> COMPLETION_WATCH   after the R/A payload has been accepted
  -> FAULT              after the completion deadline expires

COMPLETION_WATCH
  -> POST_GOTO_VERIFY   after `@`
  -> FAULT              if the completion deadline expires

POST_GOTO_VERIFY
  -> IDLE               after a fresh RA/Dec read and local Alt/Az derivation
  -> FAULT/CACHE_KEEP   if verification fails

GOTO_QUEUED
  -> GOTO_PENDING       when the mount path becomes idle
  -> DROPPED             when the configurable queue wait expires
```

The implementation may use several flags internally, but they must represent
one state machine. A useful single predicate is:

```cpp
mountPathBusy = transportBusy
              || readPending
              || gotoPending
              || gotoRunning
              || completionWatchActive
              || postGotoVerifyPending;
```

Admission checks must include both the transport lock and queued work. Checking
only a protocol-specific “slew active” flag is unsafe because a background read
may already own the UART.

## Main-loop service order

Run the following from the main loop on every iteration, keeping each service
step short:

```text
service network and protocol clients
service GOTO completion watcher
service queued GOTO admission and timeout
service pending read/nudge/GOTO launch
service serialized background command stream
apply deferred site/time changes
yield
```

The completion watcher must run before the background command stream. The
command stream must not start a new read if any GOTO, pending GOTO, transport
transaction, or verification read is active.

## Serialized background position stream

The background stream is not a second polling mechanism. It is the one regular
source of fresh mount position data.

1. After boot, wait until observer time is valid and the stream is enabled.
2. Schedule the first read after the configured `command_delay`.
3. When due and the path is idle, acquire the transport lock.
4. Send the handshake and process bytes incrementally.
5. When `#` arrives, send `E`.
6. Collect exactly four payload bytes.
7. Decode and validate RA/Dec.
8. Update the raw mount cache and derive Alt/Az locally from current time and
   site coordinates.
9. Release the transport lock and schedule the next command from completion
   time, not from the original due time.

The interval therefore means “wait this long after the previous transaction
finishes.” It does not create a fixed-rate timer that can pile up commands.

Recommended scheduler variables:

```cpp
bool streamEnabled;
uint32_t commandDelayMs;
uint32_t nextCommandDueMs;
uint32_t readStartedMs;
uint32_t readDeadlineMs;
uint32_t readFailureCount;
uint32_t readsStarted, readsSucceeded, readsDeferred;
```

Setting `command_delay` to zero should mean no inter-command delay, not “send
continuously without waiting.” A new command is still prohibited until the
previous transaction has completed and the UART has been released. If a
project wants to disable automatic reads, use a separate `streamEnabled` flag.

### Read transaction phases

Use a small incremental parser so a long UART wait does not block all services:

```text
READ_IDLE
READ_SEND_HANDSHAKE
READ_WAIT_HANDSHAKE
READ_SEND_E
READ_WAIT_PAYLOAD
READ_FINISH
```

The current implementation allows a bounded amount of work per service call.
During `READ_WAIT_HANDSHAKE`, bytes other than `#` are treated as stale/junk
and discarded. This is important after a slew, when old or nonsensical bytes
may precede the valid handshake terminator. The handshake deadline still
limits the total wait.

For the payload, collect four bytes and validate the decoded values before
publishing them. At minimum:

- Dec must be between -90 and +90 degrees.
- RA must normalize to 0 through less than 360 degrees.
- An implausible jump should be rejected when no recent GOTO explains it.
- Rejected data must not overwrite the last known-good cache.

On failure, release the transport lock, record the reason, and retry with
bounded backoff. The current backoff starts from the configured delay, doubles
with consecutive failures, and is capped at 30 seconds.

## GOTO flow

All GOTO sources—web UI, LX200/SkySafari, Alpaca, Stellarium, and local
controls—must enter the same queue and launch path.

### Admission

When a GOTO is requested:

1. Validate coordinates and safety limits.
2. Preserve the client-facing target separately from the raw mount target.
3. If the path is idle, create a pending GOTO with a short launch guard.
4. If the path is occupied, store one queued GOTO and return an immediate
   protocol-appropriate acknowledgement.
5. If another GOTO is queued, replace it deliberately and count/log the
   replacement.
6. Start the configurable queue timeout only while waiting for the path to
   become idle. Do not age out a request merely because another physical GOTO
   is still running; the active GOTO has its own completion timeout.

### Launch

When the path is idle and the launch guard has expired:

1. Clear pending client position reads that would conflict with the GOTO.
2. Apply any software pointing/alignment correction.
3. Acquire the transport lock.
4. Send `?`, wait for `#`, then send `R` or `A` and its four-byte payload.
5. Once the complete payload is written after a valid handshake, consider the
   command accepted.
6. Set `gotoRunning` and transfer UART ownership to the completion watcher.
7. Do not send `E`, `Z`, or another GOTO while the watcher is active.

The application may acknowledge a successfully accepted GOTO before the mount
has physically finished slewing. That acknowledgement means “payload accepted
by the bridge/mount transaction,” not “the telescope has arrived.”

### Completion watcher

The watcher is nonblocking:

```text
while UART bytes are available:
    consume one byte
    if byte == '@':
        mark physical GOTO complete
        clear client-facing slew state
        schedule post-GOTO verification
        stop consuming this transaction
    else:
        log/ignore the byte

if elapsed > gotoCompletionTimeout:
    mark completion unknown
    clear GOTO state and pending alignment state
    do not issue a speculative read
    enter normal recovery/backoff
```

The current firmware uses a 45-second physical GOTO completion timeout. Keep
this separate from the queue wait timeout, even if both default to 45 seconds.

### Post-GOTO verification

After `@`, wait a short guard interval, then issue one fresh RA/Dec `E` read.
Do not use the requested target as proof of physical arrival.

- For an RA/Dec GOTO, a temporary target estimate may be shown to clients
  immediately after `@`, but the next actual mount read replaces it.
- For an Alt/Az GOTO, invalidate the old coordinate cache until fresh RA/Dec
  data is available.
- Derive Alt/Az from the fresh RA/Dec, current time, and site location.
- If verification fails, retain the previous known-good cache rather than
  publishing guessed coordinates; clear any alignment point that depends on
  unverified arrival.
- Only after successful verification should a software-sync/alignment point be
  marked ready.

## Cache and API rules

Keep these concepts separate:

```text
raw mount position       last validated RA/Dec returned by the mount
derived position         local Alt/Az calculated from raw RA/Dec + observer state
client-facing position   raw/derived position corrected by the software model
requested target         coordinates the user asked the mount to reach
```

Never overwrite the raw mount cache with a requested GOTO target. A temporary
display estimate must be explicitly marked as estimated and must not be used as
proof for alignment, safety, or recovery.

All protocol handlers should read the cache or enqueue a request. They should
not call a blocking mount transaction from an HTTP/Telnet/Bluetooth callback.
This prevents one client from creating a second scheduler or holding the
network stack inside a long UART timeout.

## Fault and recovery policy

Record distinct causes rather than one generic “mount disconnected” state:

- handshake timeout: no `#` before the handshake deadline;
- stale/junk handshake bytes: bytes discarded before `#`;
- payload timeout: fewer than four bytes before the read deadline;
- invalid payload: four bytes received but values fail validation;
- GOTO completion timeout: no `@` before the physical-slew deadline;
- queue timeout: GOTO waited too long for the serialized path to become idle;
- post-GOTO verification failure: completion was seen but fresh position could
  not be confirmed.

On every fault:

1. Stop the current parser state.
2. Release the transport lock.
3. Drain only when it is safe and the next transaction will start from a clean
   protocol boundary.
4. Preserve the last known-good cache.
5. Back off automatic retries.
6. Keep network services running and yield frequently.

Do not turn every transient stale byte into an immediate hard disconnect. A
valid `#` later within the transaction deadline is a recovered handshake.

## Portable pseudocode

```cpp
void loop() {
    serviceNetwork();

    serviceGotoCompletionWatch();
    serviceGotoQueue();
    servicePendingMountWork();       // read, nudge, or GOTO launch
    serviceMountCommandStream();     // only if every higher-priority state is idle

    applyDeferredObserverUpdates();
    yield();
}

void serviceMountCommandStream() {
    serviceReadParserStep();
    if (readState != READ_IDLE) return;
    if (!streamEnabled || !observerStateValid()) return;
    if (!due(nextCommandDueMs)) return;
    if (mountPathBusy() || hasQueuedGoto()) {
        readsDeferred++;
        return;
    }
    if (beginMountCommand("background RA/Dec read")) {
        startReadParser();
    }
}

void serviceGotoCompletionWatch() {
    if (!gotoWatchActive) return;
    consumeAvailableBytesUntilAtOrBudget();
    if (sawAt) {
        gotoWatchActive = false;
        gotoVerifyPending = true;
        scheduleNextCommandFromNow();
    } else if (expired(gotoDeadlineMs)) {
        failGotoCompletionWithoutSpeculativeRead();
    }
}
```

## Porting checklist

1. Create one `MountTransport` owner with `begin/end` locking.
2. Move all mount I/O behind that owner.
3. Add explicit read-parser and GOTO-watcher states.
4. Route every position request through the cache/request API.
5. Route every GOTO protocol through one queue and launch function.
6. Implement stale-byte discard before the handshake terminator.
7. Validate payloads before cache publication.
8. Prohibit reads during an active GOTO and until `@` is received or the GOTO
   deadline expires.
9. Add post-GOTO verification before declaring alignment data valid.
10. Add counters for starts, successes, deferrals, retries, junk bytes,
    handshake failures, payload failures, completion timeouts, and queue
    replacements/timeouts.
11. Test with: no mount, delayed `#`, junk before `#`, delayed four-byte
    payload, invalid payload, delayed `@`, missing `@`, repeated GOTOs, and
    simultaneous web/Telnet/SkySafari/Alpaca requests.
12. Confirm that network handlers remain responsive while a read waits and
    that no second command reaches the UART.

## Current source map

In this repository the corresponding implementation is split as follows:

- `mount_transport.cpp/.h`: UART ownership, handshake, raw byte handling,
  timeouts, and completion primitives.
- `nexstar_protocol.cpp/.h`: NexStar encoding, reads, and blocking transaction
  primitives used only by the serialized scheduler.
- `position_cache.cpp/.h`: nonblocking background `E` stream, cache updates,
  local Alt/Az derivation, retry/backoff, and scheduler counters.
- `slew_controller.cpp/.h`: GOTO queue, pending work, completion watcher,
  post-GOTO verification, and admission predicates.
- `Nexstar_Protocol_Converter.ino`: main-loop service order and protocol/server
  integration.

When porting, preserve the behavior and invariants rather than copying the
global variable names. A single explicit state object is preferable in a new
project, provided all clients still share that one command path.
