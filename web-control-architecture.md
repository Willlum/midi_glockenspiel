# Glockenspiel Robot – Web Control Architecture

Nov 29, 2026 · @Bob Hope

## Purpose and scope

This version is controlled from a web page the ESP32 serves itself. Anyone on the home network opens `http://glock.local` in a browser and gets the player: library, upload, channel picker, transport and queue. No app or cloud service is involved.

What the web control adds to the player firmware:

- **Transport.** An HTTP server receives commands; a WebSocket pushes live status to every open page.
- **Setup.** A first-run setup hotspot and setup page put the instrument on the home Wi-Fi.
- **Discovery.** mDNS publishes the name `glock.local`, so nobody needs the IP address.

What stays the same: the command dispatcher, library, play queue, player, MIDI parser, event router, `glock_note_map.h`, the DRV8912 driver and the SD storage layer. They see the same commands whatever transport delivered them.

In scope: Wi-Fi setup and recovery, the HTTP API, the WebSocket status feed, the web UI and how it is stored in flash. Out of scope for this version: access from outside the home network, TLS, and user accounts.

## System context

Three actors share the home network; the ESP32 is both a Wi-Fi client and the web server.

| Actor | Role | Talks to the ESP32 over |
| --- | --- | --- |
| Browser (laptop, phone, tablet) | Loads the player page, sends commands, shows live status | HTTP on port 80; WebSocket on `/ws` |
| Home router / access point | Gives the ESP32 an IP by DHCP; carries all traffic | 2.4 GHz Wi-Fi, WPA2 or WPA2/WPA3 mixed |
| ESP32 | Serves the page, runs the player, drives the bars | — |

Protocols and ports the firmware uses:

| Protocol | Port | When | Purpose |
| --- | --- | --- | --- |
| HTTP | 80 | Always | Page, API, uploads |
| WebSocket | 80, path `/ws` | Always | Live status push |
| mDNS | UDP 5353 | Connected to home Wi-Fi | Answers `glock.local` |
| DNS | UDP 53 | Setup hotspot only | Answers every name with 192.168.4.1, so the setup page pops up |
| DHCP server | UDP 67 | Setup hotspot only | Gives the joining device an address |

## Network lifecycle

`net_manager` runs a four-state machine. The web server runs in every state, so the same page answers on the home network and on the setup hotspot.

&#91;embedded content: network states · 4 states and a reset\]

While the setup hotspot is up, the ESP32 runs in AP+STA mode and keeps retrying the saved network, so a router that comes back after a power cut is rejoined without anyone touching the instrument. LED D1 shows the state: slow blink = connecting, fast blink = setup hotspot, solid = connected.

## First-time setup

Setup takes about two minutes and needs only a phone or laptop with a browser.

1. **Power on.** With no saved network, LED D1 blinks fast and the hotspot `Glock-Setup` appears.
2. **Join `Glock-Setup`.** Its password is printed on a label on the enclosure. Captive-portal detection may open the setup page automatically; otherwise open `http://192.168.4.1`.
3. **Pick the home network** from the scanned list and type its password.
   1. Choose the 2.4 GHz network; the ESP32 has no 5 GHz radio.
   2. WPA3-only and enterprise (username + password) networks are not supported.
4. **Press Save.** The ESP32 joins the home network while the hotspot stays up. The setup page then shows the address it got, for example `192.168.1.57`, and the link `http://glock.local`. On a wrong password it says so and stays on the form.
5. **Wait about 30 seconds.** The hotspot turns off and D1 goes solid.
6. **Rejoin the home Wi-Fi** on the phone or laptop.
7. **Open `http://glock.local`.** If the name doesn't resolve, use the IP from step 4, or find the device named `glock` in the router's client list.
8. **Reserve the address in the router** (DHCP reservation) and bookmark the page.

`.local` names resolve on Windows 10 and later, macOS, iOS, and Linux with Avahi. Some Android phones and older Windows machines don't resolve them; they use the IP.

**Changing networks:** hold BOOT for 5 seconds, or use Settings > Wi-Fi on the player page. Both erase the saved network and restart the setup hotspot.

The setup hotspot password is per-device and must match the enclosure label. Firmware configuration exposes it as `GLOCK_SETUP_AP_PASSWORD` in menuconfig; configure it locally before first flash and do not commit the configured value in `sdkconfig`.

The current web implementation provides the WPA2 setup hotspot, Wi-Fi scan/save/retry flow, network and hardware status, an SD-card MIDI file list with upload and confirmed deletion, basic playback controls, and global volume. While the hotspot is active, its DNS responder directs A-record lookups to `192.168.4.1`, and unknown HTTP paths redirect to the setup page; portal auto-launch behavior depends on the client OS. After a successful connection, the page keeps the hotspot available for 30 seconds to show the DHCP address. On the home network, mDNS advertises `glock.local` and the HTTP service on port 80. The current project partition configuration does not enable NVS encryption.

## Layered architecture

The four highlighted components form the web layer; everything below them is the player firmware.

&#91;embedded content: firmware layers · 4 new web components on the reused stack\]

Commands go down: the HTTP server turns a request into a dispatcher command, the dispatcher drives the player, and notes flow through the parser, router and note map to the drivers. Status goes up: the player publishes state changes to the status component, and the WebSocket hub pushes them to every open browser. Library, queue and uploads read and write the SD card through the storage component.

## Components

Five new components: the four in the web layer plus the status component. Each is an ESP-IDF component with one public header.

| Component | Responsibility | Built on | Starts from |
| --- | --- | --- | --- |
| `net_manager` | Network state machine; saved Wi-Fi in NVS; AP+STA switching; scan list; mDNS hostname `glock` and `_http._tcp` service; BOOT-button reset | `esp_wifi`, `esp_netif`, `nvs_flash`, `mdns` | `wifi_softap.c` |
| `setup_portal` | DNS responder bound to the setup AP address; answers A queries only while the hotspot is up, and the AP DHCP server advertises it as DNS | `lwip` UDP socket | New |
| `http_server` | Serves the player page; JSON API; streamed song upload to SD; setup page and Wi-Fi save endpoint | `esp_http_server` | `http_file_server.c` |
| `ws_hub` | Tracks open WebSocket clients; sends a full snapshot on connect, then changes as they happen | `esp_http_server` WebSocket support | New |
| `status` | One place holding current state (network, now playing, position, queue, faults); other modules post changes to it | FreeRTOS queue | New |

Player firmware components used as-is: `command_dispatcher`, `library`, `play_queue`, `player`, `midi_parser`, `event_router`, `instrument_glock` with `glock_note_map.h`, `drv8912`, `storage`. HTTP handlers call the dispatcher directly.

## HTTP API and WebSocket

The page uses plain HTTP for commands and one WebSocket for everything that changes on its own. Every body is JSON except uploads, which are the raw MIDI bytes. Errors return a 4xx status with `{"error": "<reason>"}`.

| Method | Path | Body or query | Does |
| --- | --- | --- | --- |
| GET | `/` | — | Player page (gzipped HTML, CSS, JS) |
| GET | `/api/songs` | — | MIDI file list: name and size |
| GET | `/api/songs/{name}` | — | Song info: 16-channel table with instrument names, note ranges, suggested octave shift, default channel selection |
| PUT | `/api/songs?name={url-encoded filename}` | Raw MIDI bytes | Upload a `.mid` or `.midi` file (up to 1 MiB); validate its MIDI structure and add it to the SD card |
| DELETE | `/api/songs?name={url-encoded filename}` | — | Delete a song while playback is stopped; the webpage asks for confirmation first |
| POST | `/api/play` | `{"file": "song.mid"}` | Play the selected MIDI file |
| POST | `/api/pause`, `/api/resume`, `/api/stop`, `/api/next` | — | Pause/resume playback, stop, or skip to the next alphabetically listed file |
| POST | `/api/volume` | `{"value": 0..100}` | Set global logical volume; maps linearly to 30–100% PWM |
| POST | `/api/seek` | `{"ms": 42000}` | Jump within the song |
| GET / POST / DELETE | `/api/queue` | `{"song", "channels", "shift"}` to add; `?index=` to remove | Read, add to, remove from the queue |
| POST | `/api/test/{note}` | — | Strike one bar (calibration) |
| GET | `/api/wifi/scan` | — | Networks in range (setup page) |
| POST | `/api/wifi` | `{"ssid", "password"}` | Save and join; reply carries the new IP |
| DELETE | `/api/wifi` | — | Forget the network, start the setup hotspot |
| GET | `/api/status` | — | Network, hardware, SD-card, playback, and volume status |

**WebSocket `/ws`.** On connect the ESP32 sends one `snapshot` message; after that it sends only what changed. The page never polls.

```json
{ "type": "snapshot", "state": "playing", "song": "ode.mid", "pos_ms": 12400,
  "len_ms": 95000, "channels": [1, 4], "queue": ["canon.mid"],
  "wifi": { "ssid": "Home", "ip": "192.168.1.57", "rssi": -58 }, "faults": [] }

{ "type": "position", "pos_ms": 13400 }                 // once per second while playing
{ "type": "state", "state": "paused" }
{ "type": "queue", "queue": [] }
{ "type": "fault", "note": "C7", "kind": "open_load" }
{ "type": "library", "changed": "canon.mid" }          // after an upload or delete
```

Several browsers can be open at once. Each command is applied in arrival order and the result is pushed to every open page, so all screens stay in step.

## Web UI

One page, built into the firmware and served from flash. It works offline on the LAN: no CDN, no external fonts, nothing fetched from the internet.

| Screen | What it shows | Actions |
| --- | --- | --- |
| Now playing | Current song and playback state | Play, pause, resume, stop, and skip to the next file |
| Library | MIDI files found on the SD card | Upload `.mid`/`.midi` files, play a listed file, or delete it after confirmation |
| Global volume | 0–100 slider and the resulting PWM percentage | Adjust all driver channels together |
| Song detail | The 16-channel table: instrument name, track name, note count, range, suggested shift; channel 10 marked as drums | Tick channels, change the octave shift per channel, then play or queue |
| Queue | Upcoming songs with their channel choice | Reorder, remove, clear, repeat |
| Settings | Wi-Fi network, signal, IP, firmware version, fault list | Test a bar, forget Wi-Fi |
| Setup page | Network list and password field; shown only on the setup hotspot | Save and join |

How it is built and served:

- **Plain HTML, CSS and JavaScript**, no framework, so the bundle stays small. Target under 60 KB gzipped.
- **Built into the app image** with ESP-IDF `EMBED_FILES`, already gzipped; the server sends it with `Content-Encoding: gzip`. A firmware update ships the matching page, so page and API never drift apart.
- **Live updates** come only from the WebSocket; the page reconnects every 2 s if the socket drops and asks for a fresh snapshot.
- **Phone-friendly layout**, since the instrument will often be controlled from a phone.

The slider defaults to 40% when no web-selected value is stored. Its value is saved separately from the PWM duty and maps linearly to 30–100% PWM.

## Core split

Core 0 runs everything network; core 1 runs everything that touches hardware. A burst of web traffic, a slow upload or a Wi-Fi reconnect cannot delay a strike, because none of that code ever runs on core 1.

&#91;embedded content: core split · 4 tasks per core, 3 queues between\]

| Task | Core | Priority | Owns |
| --- | --- | --- | --- |
| Wi-Fi, lwIP, event loop, `esp_timer` (IDF) | 0 | IDF default | Radio, TCP/IP, system events |
| `net_manager` | 0 | 8 | Network state machine, mDNS, BOOT-button reset |
| `httpd` | 0 | 5 | Page, API, upload receive, WebSocket push; 8 KB stack |
| `setup_dns` | 0 | 4 | Setup hotspot DNS; responds only while the hotspot is up |
| `actuator` | 1 | 22 | DRV8912 SPI bus, strike and release timing, nFAULT interrupt |
| `sequencer` | 1 | 20 | MIDI parser, event router, `glock_note_map.h` |
| `player` | 1 | 10 | Transport state, play queue, posts status |
| `storage` | 1 | 6 | SD card: song loads, upload writes, scan cache |
| `leds` | 1 | 2 | D1 and D2 patterns from network and player state |

Rules that keep the split real:

1. **Pin every task.** App tasks are created with `xTaskCreatePinnedToCore()`; `httpd` gets `config.core_id = 0`. In menuconfig, pin the IDF tasks to core 0: `ESP_WIFI_TASK_PINNED_TO_CORE_0`, `LWIP_TCPIP_TASK_AFFINITY_CPU0`, `MDNS_TASK_AFFINITY_CPU0`, `ESP_MAIN_TASK_AFFINITY_CPU0`. lwIP defaults to no affinity, so this one must be set.
2. **Install hardware interrupts from core 1.** An ESP32 interrupt runs on the core that installed it. A `hw_init` task pinned to core 1 calls `spi_bus_initialize()`, installs the nFAULT GPIO interrupt and creates the strike timer (`gptimer`), then exits.
3. **No hardware work in `esp_timer` callbacks.** The `esp_timer` task lives on core 0, so the interim per-bar off-timers in `glock_strike()` move into the actuator's `gptimer` schedule.
4. **Three queues, nothing else shared.** Commands go core 0 → 1 on `cmd_q`; status and faults go core 1 → 0 on `status_q`; upload data goes core 0 → 1 through a FreeRTOS stream buffer. No other globals cross cores.
5. **No flash writes during playback.** Writing flash (NVS, firmware update) stops the cache on both cores, which freezes core 1 and its PSRAM song buffer for milliseconds. Wi-Fi settings are stored only from the setup page, the Wi-Fi driver keeps runtime data in RAM (`esp_wifi_set_storage(WIFI_STORAGE_RAM)`), and a firmware update is refused while a song plays. Volume changes apply immediately in RAM during playback and are saved to NVS after playback stops. The strike timer interrupt and its data sit in IRAM and DRAM so an active strike still releases on time.
6. **Core 1 tasks block, never spin long.** The idle task on each core feeds the task watchdog; a waiting task sleeps on a notification from the strike timer.
7. **No logging in the core 1 hot path.** UART output is shared by both cores and can stall the caller.

## Memory and flash

Limits and memory rules:

- **Sockets.** `httpd` allows 7 open connections, and at most 4 of them as WebSockets; a fifth browser gets polling via `/api/status`.
- **Uploads stream.** The HTTP handler writes the raw request in 1 KB chunks to a temporary SD-card file, checks MIDI and track headers, then renames it into the library. Uploads are limited to 1 MiB and never hold the whole song in RAM.
- **Playback buffer** stays in PSRAM, as today. Uploads can run while playback reads a separate song; deletion is refused until playback stops.
- **Large JSON** (the channel table, the song list) is built straight into the response in chunks, not as one big string.

Flash layout for the ESP32-WROVER-E-N16R8 (16 MB SPI flash, 8 MB PSRAM), with room to update firmware from the web page later:

| Partition | Type | Offset | Size |
| --- | --- | --- | --- |
| nvs | data | 0x9000 | 24 KB |
| otadata | data | 0xF000 | 8 KB |
| phy\_init | data | 0x11000 | 4 KB |
| nvs\_keys | data | 0x12000 | 4 KB |
| ota\_0 | app | 0x20000 | 7.875 MB |
| ota\_1 | app | 0x800000 | 7.875 MB |
| coredump | data | 0xFE0000 | 64 KB |

The web page lives inside each app image, so no separate file-system partition is needed. Each image must stay under 7.875 MB. The `nvs_keys` partition reserves space for the encryption setup; the current firmware configuration does not yet enable NVS encryption.

## Security

The page trusts the home network: anyone on the LAN can play, upload and delete. That fits a home instrument; these limits keep it from being worse:

- The setup hotspot uses WPA2 with a per-unit password on the label, never an open network.
- The Wi-Fi password is write-only: no endpoint returns it, and NVS encryption is enabled.
- Only `.mid` and `.midi` files up to 1 MiB with valid MIDI and track chunk headers are accepted. Upload and delete filenames are treated as a single ASCII path component; path separators and FAT-incompatible characters are rejected.
- Optional PIN: if set in Settings, every `POST`, `PUT` and `DELETE` needs it.
- No port forwarding: the design assumes the page is reachable only inside the LAN.

## Failure handling

| Situation | What happens |
| --- | --- |
| Router reboots | Playback continues; state goes to Connecting, then back to Connected; pages reconnect their WebSocket on their own |
| Router down for more than 2 minutes | Setup hotspot starts while the saved network keeps being retried |
| IP address changes | `glock.local` still works; a DHCP reservation avoids the change entirely |
| Browser closed mid-song | Nothing; the song plays on |
| Upload interrupted | The temporary file is deleted; the library is unchanged |
| SD card missing | Library shows empty with a warning; uploads are refused |
| Wrong Wi-Fi password at setup | Setup page reports it and stays on the form |

## Open questions

- [ ] Optional PIN on or off by default?
- [ ] Hostname: `glock` fixed, or user-settable so several instruments can share one LAN?
- [ ] Should firmware updates from the web page be in this version, or later?
