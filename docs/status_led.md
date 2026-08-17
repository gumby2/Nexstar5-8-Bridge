# D2 status LED

On the classic ESP32 target, the built-in D2 LED on GPIO2 is a low-activity
status indicator. It is not a continuous loop heartbeat.

| LED behavior | Meaning |
| --- | --- |
| Off | Idle and healthy, with no active client. |
| Solid on | The 60-second Bluetooth startup window is active, or a Bluetooth, SkySafari/LX200, Stellarium, or Telnet client is active. |
| Slow pulse | 100 ms pulse every 3 seconds: mount polling fault. |
| Normal pulse | 100 ms pulse every 1 second: configured STA Wi-Fi is disconnected or degraded. |
| Fast pulse | 100 ms pulse every 300 ms: mount and STA Wi-Fi faults are present together. |

The firmware changes the LED only when the underlying condition changes or when
an active fault pulse is due. Normal idle operation does not flash the LED every
loop. A valid mount response clears the mount-fault indication through the
normal polling recovery path.

The configurable Bluetooth startup wait is shown in Web UI Setup under
**Site / Time / Polling** as **BT Wait**. It accepts 10 to 300 seconds and
defaults to 60. A client connecting during the window keeps the bridge
Bluetooth-only until reset; otherwise Full Wi-Fi starts automatically.

GPIO2 is board-dependent on non-classic ESP32 variants. The LED is compiled
only for ESP32 builds and uses the configured active-high/active-low setting in
the firmware.
