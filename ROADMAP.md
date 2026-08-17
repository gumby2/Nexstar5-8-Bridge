# Roadmap

## Completed

- Git repository established.
- `main`/`develop`/`refactor` branch workflow established.
- ESP32 3.3.11 GitHub compilation.
- Browser static checks.
- Bright Star Catalog extracted.
- HTTPS credentials extracted.
- Logging subsystem extracted.

## Current release candidate: v1.0.0-rc2

- Preserve the validated behavior while completing source-tree cleanup.
- Keep the existing versioned source directory as the canonical build source
  until a later release is explicitly validated.
- Expand repeatable client and mount-fault testing without changing firmware
  behavior.

## Next

- Mount and protocol simulator.
- Automated web-interface tests.
- SkySafari/LX200 simulation.
- Alpaca simulation.
- Release automation and a formal v1.0.0-rc2 Git tag after the compatibility
  matrix is complete.

## Future

- Pi/Debian implementation alignment.
- Shared protocol test vectors and delayed/malformed-response integration tests.
- Hardware documentation and circuit diagrams.
- Improved diagnostic logging.
- Optional support for additional telescope protocols.

## TBD

- Replace high-churn global Bluetooth, Telnet, and status `String` fields with
  bounded character buffers after a dedicated compatibility and stress-test
  cycle.
