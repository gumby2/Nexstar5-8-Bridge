# Nexstar5/8-Bridge

ESP32 firmware for bridging telescope-control clients to an original Celestron
NexStar mount while preserving the mount's single-command protocol behavior.

## Release candidate

The current release candidate is `v1.0.0-rc2`. The canonical source remains in
`firmware/Nexstar_Protocol_Converter_v7.03` for compatibility with the build
tooling; the firmware identifies itself as Nexstar5/8-Bridge. See
`docs/release_v1.0.0-rc2.md` for the hardware validation record.

## Target

- Board: ESP32 Dev Module
- ESP32 Arduino core: 3.3.11
- FQBN: `esp32:esp32:esp32:PartitionScheme=huge_app`
- Mount UART: RX GPIO 16, TX GPIO 17

## Build

Install Arduino CLI and the ESP32 core:

```bash
arduino-cli core install esp32:esp32@3.3.11
```

Regenerate the compressed Web UI asset, then compile:

```bash
python firmware/Nexstar_Protocol_Converter_v7.03/tools_generate_web_asset.py
arduino-cli compile --fqbn esp32:esp32:esp32:PartitionScheme=huge_app firmware/Nexstar_Protocol_Converter_v7.03
```

Upload:

```bash
arduino-cli upload -p <PORT> --fqbn esp32:esp32:esp32:PartitionScheme=huge_app firmware/Nexstar_Protocol_Converter_v7.03
```

For repeatable builds, use the versioned directory matching the release being
tested. Do not overwrite a published release snapshot in place.

## Documentation map

- `docs/architecture.md` - module ownership and runtime invariants.
- `docs/diagrams.md` - rendered architecture, runtime, protocol-flow, and recovery diagrams.
- `docs/release_v1.0.0-rc2.md` - release-candidate build, flash, and validation record.
- `docs/compatibility_matrix.md` - current Web, Telnet, protocol-client, and stability coverage.
- `docs/telnet_web_parity.md` - shared actions and browser-only behavior.
- `docs/protocol.md` - mount transaction rules and recovery boundaries.
- `docs/protocol_stack.md` - client request paths through the firmware.
- `docs/client_matrix.md` - client capabilities, ports, and response behavior.
- `docs/web_endpoints.md` - Web UI, HTTPS, and Alpaca route inventory.
- `docs/recovery_runbook.md` - diagnostic and recovery procedure.
- `docs/build_environment.md` - reproducible build and validation workflow.
- `docs/repository_layout.md` - source, release, tooling, and local-artifact policy.
- `docs/testing.md` - software and hardware validation expectations.
- `docs/console_help.md` - serial/Telnet command descriptions and diagnostics.
- `docs/status_led.md` - D2 LED status patterns and meanings.
- `docs/cleanup_audit.md` - documentation and repository follow-up items.
