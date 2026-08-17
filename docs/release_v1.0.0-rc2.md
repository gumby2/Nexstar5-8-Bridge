# Nexstar5/8-Bridge v1.0.0-rc2 release-candidate record

## Source and hardware

- Candidate source: `firmware/Nexstar_Protocol_Converter_v7.03`
- Original validation source: `<local-downloads>/Nexstar_Protocol_Converter_v7.03`
- Target: classic ESP32 Dev Module, Huge APP partition
- Arduino ESP32 core used for validation: 3.3.11
- Test port: COM12
- Network address during validation: `<device-ip>`

This candidate uses the modular source tree currently located at
`firmware/Nexstar_Protocol_Converter_v7.03`. The firmware identifies itself as
Nexstar5/8-Bridge v1.0.0-rc2. The repository snapshot reuses the existing HTTPS
certificate include rather than duplicating private key material.

## Changes documented by this release

- Telnet GOTO RA/Dec and Alt/Az commands share Web UI safety and asynchronous
  slew queuing.
- Telnet Control and Setup menus expose the corresponding Web UI actions and
  clearly identify browser-only functions.
- Telnet menu label bounds were corrected for the expanded Control and Setup
  menus.
- Telnet no longer advertises or displays the Web-only catalog item or BSC5
  explanation; entering the full-screen menu displays a heap/stability warning.
- The precompressed Web UI asset reports Nexstar5/8-Bridge v1.0.0-rc2.
- The Web UI automatically loads all 9,096 BSC5 stars about six seconds after
  becoming visible and caches the raw catalog in the browser by firmware
  version. It does not load the catalog during firmware boot.
- Telnet `status` matches the Web Observer Status layout; Telnet `health`
  matches the Web System Health layout without duplicated mount fields.
- A stale `statusAdvanced` browser preference can no longer hide the only
  available Status panel.

## Validation evidence

- Compile succeeded: 2,558,343 bytes of program storage, 86,136 bytes of
  globals.
- Flash upload to COM12 completed with verified flash hashes.
- Serial boot reported v1.0.0-rc2 with no crashdump, panic, brownout, or reset
  marker.
- TCP listeners accepted connections on ports 23, 80, 4030, 10001, and 11111.
- Web `/status` returned HTTP 200 JSON.
- Web Status rendered populated Observer Status and System Health data.
- Browser verification populated 9,096 BSC5 entries automatically; a second
  page load used the browser cache.
- COM12 status after catalog loading showed Wi-Fi connected and approximately
  60 KB free heap, with approximately 44 KB minimum free heap observed.
- Telnet menu navigation through Control, Status, Setup, and Back completed.
- Invalid Telnet GOTO arguments were rejected without issuing a mount command.

This is a release-candidate validation record. The candidate should be tagged
only after the remaining Bluetooth/client matrix and longer endurance soak
are accepted.
