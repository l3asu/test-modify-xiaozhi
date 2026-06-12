# Environment Monitor (DHT22 + RGB status LED + web dashboard)

A self-contained "spread" component, built exactly like
`boards/common/rgb_lamp_controller.h`: it owns its hardware, runs a background
task, registers its own MCP tools and hosts its own web dashboard. **No edits
to `application.cc`, `mcp_server.*`, or `CMakeLists.txt`** — both files are
header-only and live in the auto-included `boards/common` directory.

Files:

- `boards/common/dht_sensor.h` — DHT11/DHT22 single-bus driver (bit-bang).
- `boards/common/temp_humidity_monitor.h` — `TempHumidityMonitor` controller.

Board integration (already done for **freenove-esp32s3-display-2.8-lcd**, the
Freenove 2.8" Touch Display board / FNK0104):

- `boards/freenove-esp32s3-display-2.8-lcd/config.h` — `ENV_*` pin defines.
- `boards/freenove-esp32s3-display-2.8-lcd/freenove-esp32s3-display-2.8-lcd.cc`
  — one `static TempHumidityMonitor` instance in `InitializeTools()`.

---

## 1. What it does

A background task reads the DHT22 every 5 s and drives a common-cathode RGB LED
as a traffic light **by temperature**:

| Temperature        | Status   | LED color |
|--------------------|----------|-----------|
| `< warning` (28°C) | normal   | green     |
| `28 … 32°C`        | warning  | yellow    |
| `>= danger` (32°C) | danger   | red       |
| sensor read fails  | error    | dim blue  |

Thresholds default to **warning 28°C / danger 32°C** and are adjustable at
runtime (web page or MCP tool; persisted in NVS).

Status is shown three ways: the RGB LED, a slim status bar on the board's own
screen, and a **web dashboard** hosted by the device.

---

## 2. Wiring (Freenove 2.8" Display board)

The board's expansion ports on the back are used like this:

### I2C port (silkscreen: `3.3V GND IO15(SCL) IO16(SDA)`) — power only!

| Port pin | Connect to                  |
|----------|-----------------------------|
| 3.3V     | breadboard `+` rail         |
| GND      | breadboard `-` rail         |
| IO15     | **nothing** (audio/touch I2C bus) |
| IO16     | **nothing** (audio/touch I2C bus) |

> IO15/IO16 are the ES8311 codec + touch controller I2C bus. Connecting them
> to a sensor will break audio and touch. Use this port only for 3.3V/GND.

### IO port (silkscreen: `IO2 IO3 IO14 IO21`)

| Port pin | Connect to                       |
|----------|----------------------------------|
| IO21     | DHT22 DATA                       |
| IO2      | RGB LED module **R**             |
| IO3      | RGB LED module **G**             |
| IO14     | RGB LED module **B**             |

### DHT22 / AM2302 module

| DHT22 pin | Connect to |
|-----------|------------|
| VCC / `+` | 3.3V rail  |
| DATA      | **IO21**   |
| GND / `-` | GND rail   |

Add a **4.7k–10k pull-up resistor** from DATA to 3.3V (most 3-pin modules have
one on board already; the bare 4-pin sensor does not). An internal pull-up is
also enabled, but an external one is more reliable on longer wires.

### KY-016 style RGB LED (common cathode)

| LED pin   | Connect to |
|-----------|------------|
| R         | **IO2**    |
| G         | **IO3**    |
| B         | **IO14**   |
| `-` (GND) | GND rail   |

The KY-016 has on-board resistors, so it connects straight to the GPIOs. If
your module is **common-anode** instead, pass `common_anode = true` in the
constructor and wire the common pin to 3.3V.

Pins are defined in `boards/freenove-esp32s3-display-2.8-lcd/config.h`
(`ENV_DHT_GPIO`, `ENV_RGB_R/G/B_GPIO`) — change them there if you rewire.

---

## 3. Web dashboard

Started automatically ~3 s after boot (port 80). On the same WiFi network,
open:

```
http://<device-ip>/
```

- Live temperature & humidity cards + a big colored status pill
  (green NORMAL / yellow WARNING / red DANGER), refreshed every 5 s.
- Edit thresholds and LED brightness right on the page (Apply → saved to NVS).
- JSON API: `GET /api/status`, and
  `GET /api/config?warning=28&danger=32&brightness=60`.

Finding the IP: ask the device *"what's the dashboard URL?"* (it calls
`self.sensor.get_dashboard_url`), or check the serial log line
`EnvMonitor: web dashboard: http://...`, or look in your router's client list.

---

## 4. MCP tools (what the AI / app can call)

| Tool | Purpose |
|------|---------|
| `self.sensor.get_status` | `{temperature_c, humidity_percent, status, valid, ...}` |
| `self.sensor.get_thresholds` | `{warning, danger}` |
| `self.sensor.set_thresholds(warning, danger)` | Change the °C thresholds (saved) |
| `self.sensor.set_brightness(brightness)` | LED brightness 0–100 % (saved) |
| `self.sensor.get_dashboard_url` | URL of the web dashboard |
| `self.sensor.show_dashboard` / `hide_dashboard` | On-screen status bar |

So you can ask the device *"what's the temperature?"*, *"set the danger
threshold to 30"*, or *"what's the dashboard URL?"*.

---

## 5. Build & flash

```bash
idf.py set-target esp32s3
idf.py menuconfig        # Xiaozhi Assistant -> Board Type -> Freenove ESP32-S3 Display (2.8 LCD)
idf.py build flash monitor
```

(`esp_http_server` needs no extra CMake entry — it is already pulled in
through the `78/esp-wifi-connect` dependency.)

---

## 6. Tuning

- **Thresholds** — web page, `self.sensor.set_thresholds`, or the defaults in
  `temp_humidity_monitor.h` (`GetInt("warn", 28)` / `"danger", 32`).
- **Colors** — the `ENV_COLOR_*` macros at the top of `temp_humidity_monitor.h`.
- **LED brightness** — web page or `self.sensor.set_brightness` (default 60 %).
- **Poll period** — the `poll_interval_ms` constructor argument (default 5000 ms).
- **DHT11 instead of DHT22** — pass `DhtSensor::DHT11`.
- **LEDC conflict** — if the PWM timer/channels clash with another peripheral,
  change `ENV_LEDC_TIMER` / `ENV_LEDC_CH_*` near the top of the header.

---

## 7. Notes / gotchas

- A DHT read takes ~5 ms with interrupts briefly disabled for timing accuracy.
  At a 5 s period this is negligible; avoid setting `poll_interval_ms` very low.
- GPIO2 and GPIO3 are strapping pins. The LED idles **off** (low) at boot,
  which keeps download-mode strapping happy — fine in practice, but if you
  reflash a lot and hit boot issues, temporarily unplug the LED cable.
- DHT22 returns one reading per ~2 s max; the 5 s default respects that.
- If the device is in WiFi-config (AP) mode, the config portal owns port 80;
  the dashboard retries and starts once the device is connected normally.
- **"sensor: no data" / blue LED** — the DHT isn't answering. After 3 failed
  reads the firmware auto-probes the other port pins once and, if the DATA
  wire is swapped with an LED wire, adopts the right pin automatically (watch
  the serial log for `DHT FOUND on GPIOxx`). If nothing is found, check:
  VCC→3.3V, GND, DATA pull-up (4.7k–10k to 3.3V on bare 4-pin sensors), and
  that DATA is not on the I2C port's IO15/IO16 wires.
