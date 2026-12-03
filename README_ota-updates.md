# MIDI Glockenspiel

A hobby ESP32 glockenspiel with a local web interface for network setup, song
library management, playback, and volume control.

## OTA firmware updates: review notes

**Status:** OTA firmware updates are not implemented. The flash layout is
already prepared for app-image OTA, but there is no firmware upload endpoint,
update UI, or boot validation flow.

### Hardware and partition layout

Target board: ESP32-WROVER-E-N16R8, with 16 MB SPI flash and 8 MB PSRAM.

The custom [partition table](partitions.csv) already contains OTA metadata and
two app slots:

| Partition | Offset | Size | Purpose |
| --- | --- | --- | --- |
| `otadata` | `0xF000` | `0x2000` | Selects which OTA app slot boots |
| `ota_0` | `0x20000` | `0x7E0000` (7.875 MiB) | One app image |
| `ota_1` | `0x800000` | `0x7E0000` (7.875 MiB) | Alternate app image |

Each firmware image must fit in one app slot. App-image OTA can use these
partitions without changing the table; changing the partition table itself
would need a separate migration plan.

### Current implementation

- The embedded page and HTTP API are in
  [`main/app/http_server.c`](main/app/http_server.c). Existing routes handle
  player controls, Wi-Fi setup, and MIDI song upload/delete; there is no
  firmware update route.
- [`main/CMakeLists.txt`](main/CMakeLists.txt) does not currently depend on
  ESP-IDF's `app_update` component.
- In [`sdkconfig`](sdkconfig), app rollback, Secure Boot, and flash encryption
  are disabled. The `nvs_keys` partition exists, but that alone does not enable
  NVS encryption.
- The architecture notes describe refusing flash updates during playback as a
  design rule, but the firmware does not yet enforce an OTA/playback interlock.

### Proposed app-image OTA flow

1. Add a firmware upload control to the web page and a dedicated endpoint, for
   example `PUT /api/firmware`, accepting a raw ESP-IDF `.bin` image.
2. Use ESP-IDF OTA APIs from the `app_update` component to stream chunks
   directly into the inactive app partition. Do not buffer the whole image in
   RAM or stage it on the SD card.
3. Check that the transfer is complete and fits the target partition. Abort on
   receive/write errors; only select the new boot partition after ESP-IDF
   validates the completed image.
4. Send the HTTP response before restarting into the new image. On first boot,
   run basic health checks and mark the image valid; otherwise roll back to the
   previous app.
5. Report upload progress and failures in the UI. Keep app updates separate
   from partition-table and NVS migrations.

### Safety and security review

- Reject updates while playback is starting, active, paused, or stopping. Wait
  for playback and pending flash/NVS writes to finish, and ensure the driver
  outputs are safe before writing flash.
- The current web interface uses plain HTTP and has no authentication. An OTA
  endpoint would allow anyone who can reach it to install firmware. Decide on
  authentication or physical authorization, and whether images must be
  cryptographically signed. Image integrity checks alone do not prove who
  supplied the image.
- Secure Boot can strengthen image authenticity, but enabling it on an ESP32
  involves signing-key management and irreversible eFuse configuration; review
  the provisioning and recovery process before enabling it.
- Keep the service LAN-only; do not expose the update endpoint through router
  port forwarding.

### Test checklist

- Install a valid image and confirm the device boots and marks it valid.
- Reject an image that is oversized, corrupt, for the wrong target, or otherwise
  invalid without changing the current boot slot.
- Interrupt an upload and confirm the old firmware still boots.
- Test boot failure and rollback, plus update attempts during playback.
- Verify progress/error reporting and behavior after a lost network connection.

### Decisions for review

- Browser upload from a locally built `.bin`, or download from a hosted HTTPS
  release?
- What authentication or physical authorization is appropriate for this
  hobbyist LAN device?
- What startup checks should pass before the new image is marked valid?
