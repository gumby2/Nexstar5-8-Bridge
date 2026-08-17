# Cleanup plan audit

This audit tracks repository and documentation cleanup for the v1.0.0-rc2
validation work.

| Original item | Status | Evidence / remaining work |
| --- | --- | --- |
| Freeze a known-good baseline | Partial | v1.0.0-rc2 has a hardware validation record; a formal Git tag and complete compatibility matrix remain desirable. |
| Establish repository structure | Complete | Source, docs, tools, scripts, simulator, and hardware areas are documented; local artifacts are ignored. |
| Reduce source duplication | Partial | Release snapshots remain archival; the older comparison sketch and historical trees need an explicit retention policy. |
| Architecture and functional documentation | Complete | Architecture prose plus Mermaid block, loop, request-path, and state-machine diagrams are present, with v1.0.0-rc2 parity and browser-compatibility notes. |
| Console/Web help | Complete | Console help, Telnet/Web parity, recovery, and Web endpoint documentation are present. |
| Repeatable validation | Partial | Browser checks and transaction vectors exist; a full serial/network mount emulator and automated client suites remain future work. |
| Hardware validation | Partial | v1.0.0-rc2 was compiled/flashed and checked on COM12 with help, Web, Telnet, menu warning, catalog loading, and network-service transactions; the Bluetooth/client matrix remains. |
| Narrow commits | Complete | Cleanup, docs/diagrams, help/release, and transaction vectors are separate commits on the refactor branch. |

## Next recommended work

1. Generate the Web UI endpoint/reference table from route registration.
2. Add a formal v1.0.0-rc2 Git tag after the remaining compatibility matrix passes.
3. Decide whether the older comparison sketch should be retired or retained as
   an explicitly documented historical snapshot.
4. Expand the simulator into delayed-response and malformed-response integration
   tests against the canonical v1.0.0-rc2 transaction behavior.
