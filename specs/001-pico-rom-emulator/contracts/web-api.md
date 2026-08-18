# Web API Contract (Browser/curl ↔ Pico W)

**Version**: 1.0
**Transport**: HTTP/1.1 over WiFi (lwIP)
**Base URL**: `http://<pico-ip>/` or `http://pico-rom.local/` (mDNS)

## Endpoints

### GET /

Returns the single-page web UI (HTML with embedded CSS/JS).

**Response**: `200 OK`, `Content-Type: text/html`, gzip-compressed.

### GET /status

Returns current system status as JSON.

**Response**:
```json
{
  "state": "running",
  "fw_name": "current.bin",
  "fw_size": 65536,
  "uptime_s": 1234,
  "wifi_rssi": -45,
  "sd_present": true,
  "fpga_ready": true
}
```

`state` values: `"booting"`, `"running"`, `"error"`, `"no_fpga"`

### POST /upload/fw

Upload a firmware binary. Stored as `/firmware/current.bin` on SD card. Previous firmware moved to `/firmware/backup.bin`. Does NOT trigger reboot.

**Request**: `Content-Type: multipart/form-data`, field name `"file"`.
**Response**:
```json
{"ok": true, "size": 65536, "name": "current.bin"}
```
**Error**: `{"ok": false, "error": "SD card not present"}`

**Example**: `curl -X POST http://pico-rom.local/upload/fw -F "file=@monitor.bin"`

### POST /upload/file

Upload a file to the SD card's general storage area.

**Request**: `Content-Type: multipart/form-data`, field name `"file"`. Optional query param `path` for subdirectory (default: `/bin/`).
**Response**:
```json
{"ok": true, "size": 8192, "path": "/bin/hello.bin"}
```

**Example**: `curl -X POST http://pico-rom.local/upload/file -F "file=@hello.bin"`

### GET /files

List files on the SD card.

**Query params**: `path` (default: `/bin/`)
**Response**:
```json
{
  "path": "/bin/",
  "files": [
    {"name": "hello.bin", "size": 8192, "is_dir": false},
    {"name": "data", "size": 0, "is_dir": true}
  ]
}
```

### DELETE /files/:name

Delete a file from the SD card.

**Response**: `{"ok": true}` or `{"ok": false, "error": "not found"}`

### POST /reset

Reset the FPGA and optionally reload firmware.

**Request**: `{"reload": true}` or `{"reload": false}`
- `reload: true` — reset FPGA + reload current firmware from SD
- `reload: false` — reset FPGA only (Pico re-enters boot sequence with existing BRAM contents)

**Response**: `{"ok": true}`

### GET /serial

Server-Sent Events stream of serial output from the FPGA.

**Response**: `Content-Type: text/event-stream`
```
data: {"text": "Hello from FemtoRV!\r\n"}

data: {"text": "> "}
```

### POST /serial

Send text to the FPGA's serial input (via SPI mailbox, not UART).

**Request**: `{"text": "help\n"}`
**Response**: `{"ok": true}`

### GET /config

Get current configuration.

**Response**:
```json
{
  "hostname": "pico-rom",
  "ssid": "MyNetwork",
  "fw_boot": "current.bin"
}
```

### POST /config

Update configuration. Writes to `wifi.cfg` on SD card. Changes take effect on next Pico reboot.

**Request**: `{"hostname": "pico-rom", "ssid": "NewNetwork", "password": "newpass"}`
**Response**: `{"ok": true, "reboot_required": true}`
