# Cinema door

The default PlatformIO environment, `cinema_door_enc28j60`, runs on a classic
ESP32 with a 4 MB flash and an ENC28J60 Ethernet module. The original
Waveshare ESP32-S3 build remains available as `cinema_door`.

## Connections

| Signal | ESP32 |
| --- | --- |
| ENC28J60 VCC and GND | 3.3 V and GND |
| SCK | GPIO 18 |
| SO (MISO) | GPIO 19 |
| SI (MOSI) | GPIO 23 |
| CS | GPIO 25 |
| INT | GPIO 26 |
| RST | GPIO 27 |
| Relay module IN, jumper H | GPIO 32 |
| Onboard activity LED | UART TX, no additional wiring |

Use a relay module with a 3.3 V compatible control input and a common
ground. Power the module according to its specifications. GPIO 32 supplies
the logic signal only. The output is push-pull, HIGH for on and LOW for off.
Firmware sets LOW before starting Ethernet. During a hardware reset the
pin can float. Use an input pull-down compatible with the relay module
and verify that its contacts stay off during power-up and reset.

## Status LED

The original bench board's visible LED follows serial transmit activity. The
ENC28J60 firmware sends buffered status lines 300 ms apart while serving
the API. It leaves GPIO 2 unused.

| Pattern | Meaning |
| --- | --- |
| 3 quick flashes followed by a pause, repeating every 3 seconds | The main loop is running and accepting commands. |
| 5 quick flashes | The API accepted an `/open` command. The normal pattern resumes 3 seconds after the latest command. |
| No regular heartbeat | The board may be starting, recovering Ethernet, stalled or unpowered. |

Each accepted command restarts the 5-flash pattern. Status reads and
invalid requests leave the heartbeat unchanged. Startup, timer expiry and
fault logs can cause individual flashes. Use `/status` to check the
commanded relay state. Other ESP32 boards may lack a TX activity LED.

## Operation

Build and upload from the `cinema-door` directory with
`pio run -e cinema_door_enc28j60 -t upload`. Read the DHCP address on the
serial monitor at 9600 baud. The hostname is `cinema-door-iot`. Reserve
the Ethernet MAC in DHCP if clients need a stable address. After a board
swap, compare the MAC printed at startup with the ARP reply from the new
address. The local hostname can resolve to both leases until the old
record expires.

Both board targets serve the same JSON API over Ethernet on HTTP port 80.
The API has no authentication. Limit access to trusted controllers on the local network.

| Request | Effect |
| --- | --- |
| `GET /` or `GET /status` | Read the relay command state and uptime. |
| `GET /open` | Turn on for 10 seconds unless already held on. |
| `GET /open?seconds=5` | Turn on for 5 seconds, preserving any hold. Valid range is 1–120 seconds. |
| `GET /open?keepOpen=true` | Hold on without a timer. |
| `GET /open?keepOpen=false&seconds=5` | Replace a hold or timer with a 5-second timer. |

To release a hold with the shortest timer, send
`GET /open?keepOpen=false&seconds=1`. This turns the output on for 1 second
even if it was previously off. The original API has no immediate off command.

Timers run independently of HTTP requests. A reset clears both modes.
The status reports the commanded output. The controller has no door
position sensor. See the [OpenAPI contract](../iot-openAPI.yaml) for
response bodies.

## ENC28J60 recovery

After a power-on or brownout reset, firmware drives GPIO 32 LOW, holds
the ENC28J60 in reset and waits 1.5 seconds. It then requests one ESP32
software restart with GPIO 32 held LOW. The next boot releases the hold
after configuring the output LOW. Software and watchdog resets skip the
extra wait and restart. Pressing EN can register as a power-on reset.
The API's `uptimeMs` counts from the latest boot.

Each initialization attempt holds GPIO 27 LOW for 250 ms and waits
100 ms after releasing it before SPI access. A failed driver installation
retries after 2 seconds. After 3 failed attempts the ESP32 restarts with
the relay off. If the driver starts but the link, receiver and DHCP
address are not ready within 30 seconds, the ESP32 also restarts.

**Brief interruptions preserve a hold. A sustained outage cancels it.**
The API stops accepting commands on the first sign of trouble. It
requires 1 continuous second of healthy link, address and receiver
checks before accepting commands at startup or after an interruption.
Each new failure restarts the 1-second check.

The controller allows 6 seconds from the last healthy poll to complete
recovery. Flapping does not extend this deadline. If it expires, the
controller drives GPIO 32 LOW and cancels any hold or timer. It requires
a fresh command to turn the relay back on. A separate task checks the
timer and watchdog every 10 ms, so timed requests still expire during
an interruption.

- Link or address loss lets the driver reconnect in place for up to
  12 seconds. Link detection depends on the driver's 2-second PHY poll.
- Firmware checks the receiver over SPI every 100 ms. If the controller
  is still unresponsive after the grace period, repeated failed reads
  trigger a restart with the relay off.
- The ESP32 pings the local DHCP gateway once per second. After the
  first reply, 6 seconds without either a reply or local HTTP traffic
  trips the watchdog. If the link and IP are up but traffic still fails
  to resume after 2 more seconds, the ESP32 restarts. An unavailable
  gateway can therefore interrupt a hold on an otherwise idle network.
  If the gateway never answers, only the other checks apply.
- The ESP32 task watchdog monitors the main loop and relay task with
  an 8-second timeout. Its interrupt clears GPIO 32 before the reset.

## Bench checks

**V5 cold start is unresolved on the original ESP32-D0WD-V3.** Both
V5-only tests on 2026-12-21 required 2 power cycles without pressing RST. The
controller was unreachable after the first cycle. The second cycle
restored the 3-flash heartbeat and API. The delayed software restart
did not resolve the first-start failure. The API reports uptime from
the latest firmware boot and cannot count external power cycles.
Keep the door load disconnected until repeated cold starts succeed
on the first attempt and the relay contacts stay off throughout startup.

The replacement ESP32-D0WDQ6 (revision 0.0) reported `POWERON_RESET`
followed by `RTCWDT_RTC_RESET` before the application started on both
USB-powered reset tests. The application saw reset reason 7, skipped
the additional software restart and served HTTP in about 5.2 seconds.
This sequence is consistent with [Espressif erratum RES-3.1](https://docs.espressif.com/projects/esp-chip-errata/en/latest/esp32/03-errata-description/esp32/reset-spurious-watchdog-reset.html).
Check for rising uptime after startup to distinguish this initial reset
from repeated resets during operation.

The replacement ran the same firmware throughout these checks.

| Power source in test order | Duration | Successful status reads | Ping replies |
| --- | ---: | ---: | ---: |
| Ubuntu USB | 35 seconds | 175/175 | 139/139 |
| V5 pin after a power cycle | 45 seconds | 3/75 | 108/178 |
| Back on Ubuntu USB | 90 seconds | 450/450 | 358/358 |
| Ubuntu USB with bench relay cycling | 2 hours | 35,976/35,979 | 28,697/28,697 |
| First standalone USB adapter | 90 seconds | 10/171 | 192/355 |
| First adapter, repeat check | 90 seconds | 35/191 | 209/355 |
| Replacement standalone USB adapter | 90 seconds | 450/450 | 359/359 |

During the 2-hour run on 2026-12-21, all 711 timed commands succeeded.
The API reported the expected state for every cycle of 5 seconds on and
about 5 seconds off. Uptime increased throughout. Three scheduled
`/status` reads timed out and the next request succeeded each time.
The table excludes the 2,844 additional state checks for the relay cycles.
The final state was off with no hold. Physical contacts were unmeasured.

Uptime repeatedly dropped on the first standalone USB adapter. It rose
continuously during the replacement adapter check. The standalone checks
used read-only requests with the relay off.

This comparison includes the supply and wiring as well as the input
connector. Test the actual installation adapter and cable with repeated
cold starts. Power the ESP32 from one input at a time, as described in
[Espressif's power supply guidance](https://docs.espressif.com/projects/esp-dev-kits/en/latest/esp32/esp32-devkitc/user_guide.html#power-supply-options).

To distinguish a power or reset issue from an Ethernet startup failure,
capture the boot log and check the 3.3 V rail and EN timing during a cold
start. The ROM boot messages use 115200 baud. In the application log
at 9600 baud, look for `Boot reset reason 1` (power-on), then
`Boot reset reason 3` (software restart) and the DHCP address. A stall
before the application runs prevents the startup workaround and application
watchdog from taking effect. See [Espressif's power-up and reset timing guidance](https://docs.espressif.com/projects/esp-hardware-design-guidelines/en/latest/esp32/schematic-checklist.html#chip-power-up-and-reset-timing).

With the door load disconnected, hold the relay on and
briefly interrupt Ethernet. Confirm the hold survives if the connection
stabilizes within the grace period. Then disconnect Ethernet until
GPIO 32 goes LOW. Reconnect and check that `GET /status` reports both
`open` and `keepOpen` as false. Also test a full power cycle on the
installation supply with USB unplugged and without pressing EN.

When testing from Linux with Wi-Fi and Ethernet on the same subnet,
check the return path. By default, [Linux can answer ARP requests for
another interface's IP address](https://docs.kernel.org/networking/ip-sysctl.html)
when `arp_ignore` is 0.
If ordinary pings work but wired-only pings fail, try the following with
the local wired interface and the controller's DHCP address.

```sh
ping -I "$wired_interface" -i 0.25 -c 20 "$door_ip"
arping -I "$wired_interface" -c 2 "$door_ip"
ping -I "$wired_interface" -i 0.25 -c 20 "$door_ip"
```

This refreshes the mapping for the test host temporarily. For repeatable
wired measurements, use a host with a single interface on that subnet.
