# AI-Controllable RGB Lamp — How It Works & How to Add It

This explains how the WS2812 RGB lamp is implemented and how it plugs into the
xiaozhi firmware, so anyone can reuse it on a new board or extend it.

The whole feature is **one self-contained header**:
`main/boards/common/rgb_lamp_controller.h` (`RgbLampController`). A board uses it
in three lines. No changes to `application.cc` or the MCP server are needed —
the tools register themselves.

---

## 1. Big picture

The AI controls hardware through **MCP tools**. A "tool" is just a named function
with a description and typed parameters that the device registers at boot. The
device sends the tool list to the cloud; the cloud LLM can then call any of them.

End-to-end chain:

```
  You speak ("make the strip a rainbow")
        |
        v
  Cloud LLM (xiaozhi server)  --- decides to call a tool
        |   MCP "tools/call" message (name + arguments)
        v
  McpServer (on device)  --- application.cc routes the message
        |   looks up the tool by name, runs its callback
        v
  RgbLampController callback  --- updates state, calls Apply()
        |
        v
  led_strip driver (RMT) --> WS2812 data line (GPIO) --> LEDs light up
```

Key point: the board code never talks to the network. It only **registers
callbacks**. The MCP server + protocol (already in main) do the transport.

---

## 2. The component: `RgbLampController`

File: `main/boards/common/rgb_lamp_controller.h`. It has three jobs.

### a) Own the hardware (WS2812 via the `led_strip` component)

In the constructor we create an RMT-backed LED strip:

```cpp
led_strip_config_t strip_config = {};
strip_config.strip_gpio_num = gpio;          // data pin (DIN)
strip_config.max_leds = led_count;           // number of LEDs
strip_config.color_component_format = LED_STRIP_COLOR_COMPONENT_FMT_GRB;
strip_config.led_model = LED_MODEL_WS2812;

led_strip_rmt_config_t rmt_config = {};
rmt_config.resolution_hz = 10 * 1000 * 1000; // 10 MHz

led_strip_new_rmt_device(&strip_config, &rmt_config, &led_strip_);
```

`led_strip` (espressif/led_strip, pulled in as a managed component) generates the
precise WS2812 bit timing on the RMT peripheral. We just call
`led_strip_set_pixel(strip, index, r, g, b)` and `led_strip_refresh(strip)`.

### b) Hold the lamp state

```cpp
bool power_;                          // on/off
std::vector<uint8_t> r_, g_, b_;      // PER-PIXEL color (one entry per LED)
uint8_t brightness_;                  // 0-100 %
```

Per-pixel buffers are what let each LED be a different color. `Apply()` renders
the current state to the strip, scaling each pixel by brightness:

```cpp
void Apply() {
    if (power_) {
        for (uint32_t i = 0; i < led_count_; i++) {
            led_strip_set_pixel(led_strip_, i,
                r_[i] * brightness_ / 100,
                g_[i] * brightness_ / 100,
                b_[i] * brightness_ / 100);
        }
        led_strip_refresh(led_strip_);   // push buffer out to the LEDs
    } else {
        led_strip_clear(led_strip_);     // all off
    }
}
```

### c) Register the MCP tools

Every tool is registered with one `AddTool(...)` call. Example — set one LED:

```cpp
auto& mcp_server = McpServer::GetInstance();

mcp_server.AddTool(
    "self.lamp.set_pixel",                        // tool name (what the LLM calls)
    "Set the color of a single LED by index ...",  // description the LLM reads
    PropertyList({                                 // typed parameters + ranges
        Property("index", kPropertyTypeInteger, 0, (int)led_count_ - 1),
        Property("red",   kPropertyTypeInteger, 0, 255),
        Property("green", kPropertyTypeInteger, 0, 255),
        Property("blue",  kPropertyTypeInteger, 0, 255)
    }),
    [this](const PropertyList& p) -> ReturnValue { // callback runs on the device
        int i = std::clamp(p["index"].value<int>(), 0, (int)led_count_ - 1);
        r_[i] = p["red"].value<int>();
        g_[i] = p["green"].value<int>();
        b_[i] = p["blue"].value<int>();
        power_ = true;
        Apply();
        return true;                                // result sent back to the cloud
    });
```

The **description and parameter ranges are the API the LLM sees** — write them
clearly, because that is how the model decides when and how to call the tool.

MCP types used (from `main/mcp_server.h`):
- `Property(name, type, min, max)` — one typed argument (here `kPropertyTypeInteger`).
- `PropertyList({...})` — the argument list.
- `ReturnValue` — `std::variant<bool, int, std::string, cJSON*, ImageContent*>`.

---

## 3. How it links to the main xiaozhi code

Two independent registration paths feed the same `McpServer` singleton.

### Board side (where the lamp is wired in)

Boards are created through a macro at the bottom of each board file:

```cpp
DECLARE_BOARD(CustomBoard);   // expands to create_board() { return new CustomBoard(); }
```

`Board::GetInstance()` (in `boards/common/board.h`) calls `create_board()` once.
So the **board constructor runs at startup**, and our constructor calls
`InitializeTools()`:

```cpp
CustomBoard() {
    ...
    InitializeTools();     // <-- our hook
    ...
}

void InitializeTools() {
    static RgbLampController rgb_lamp(RGB_LAMP_GPIO, RGB_LAMP_LED_COUNT,
                                      /*start_on=*/true);
}
```

The `RgbLampController` constructor calls `McpServer::GetInstance().AddTool(...)`
for each `self.lamp.*` tool. That's the entire link — the lamp tools are now in
the global MCP registry.

### Application / protocol side (already in main, no edits needed)

- `application.cc` calls `McpServer::GetInstance().AddCommonTools()` to add the
  standard tools (volume, screen, reboot, ...). The lamp tools were already added
  by the board constructor, so they sit in the same registry.
- The protocol sends the full tool list (names + descriptions + params) to the
  cloud when the session starts.
- Incoming tool calls arrive as MCP messages and are dispatched here:
  ```cpp
  // application.cc
  McpServer::GetInstance().ParseMessage(payload);
  ```
  `McpServer` finds the tool by name and runs its callback (our lambda).

So the dependency is one-directional and clean:

```
  Board ctor --> RgbLampController ctor --> McpServer.AddTool()   (registration)
  Cloud      --> protocol --> McpServer.ParseMessage() --> callback (invocation)
```

`application.cc` and `mcp_server.*` are **untouched** by this feature.

---

## 4. End-to-end example: "make the strip a rainbow"

1. **Boot** — `CustomBoard()` → `InitializeTools()` → `RgbLampController(...)` →
   `AddTool("self.lamp.set_pixel", ...)` etc. registered in `McpServer`.
2. **Session start** — device sends the tool list to the cloud; the LLM now knows
   `self.lamp.set_pixel(index, red, green, blue)` exists and that `index` is 0–7.
3. **You speak** — "make the strip a rainbow."
4. **LLM** — calls `self.lamp.set_pixel` 8 times (i=0 red, i=1 orange, ...).
5. **Each call** — message → `McpServer::ParseMessage` (application.cc) → finds the
   tool → runs the lambda → updates `r_/g_/b_[i]` → `Apply()` →
   `led_strip_set_pixel` + `led_strip_refresh`.
6. **LEDs** show the pattern; each callback returns `true` back to the cloud.

---

## 5. Recipe: add the lamp to any board

Only three edits, all in the board's own folder.

**1) `config.h` — pick a free GPIO and the strip length:**
```cpp
#define RGB_LAMP_GPIO       GPIO_NUM_9   // WS2812 data pin (DIN)
#define RGB_LAMP_LED_COUNT  8            // number of LEDs on the strip
```

**2) board `.cc` — include, add the hook, call it from the constructor:**
```cpp
#include "rgb_lamp_controller.h"
...
void InitializeTools() {
    static RgbLampController rgb_lamp(RGB_LAMP_GPIO, RGB_LAMP_LED_COUNT,
                                      /*start_on=*/true);
}
...
SomeBoard() {
    ...
    InitializeTools();   // add this line
}
```

**3) Wire the hardware:**
- strip **DIN** → the GPIO you chose
- strip **+5V** → 5V (or an external 5V supply)
- strip **GND** → board GND (common ground required)

Build & flash. Look for `MCP: Add tool: self.lamp.*` in the boot log to confirm.

`start_on=true` makes the strip boot **white** — a handy wiring/power self-test;
pass `false` (the default) if you want it to start off.

---

## 6. Tool API reference

| Tool | Parameters | Effect |
|------|-----------|--------|
| `self.lamp.turn_on` | — | Turn the strip on with its current colors |
| `self.lamp.turn_off` | — | Turn the strip off |
| `self.lamp.set_color` | `red, green, blue` (0–255) | Set **all** LEDs to one color, turn on |
| `self.lamp.set_pixel` | `index` (0..N-1), `red, green, blue` | Set **one** LED's color, turn on |
| `self.lamp.set_brightness` | `brightness` (0–100) | Global brightness, re-applied |
| `self.lamp.get_state` | — | JSON: `{power, brightness, led_count}` |

---

## 7. Gotchas

- **Power / brownout.** A WS2812 draws up to ~60 mA/LED at full white. Powering
  8 LEDs from the board's **3.3V** rail collapses it and resets the MCU. Use **5V**,
  or an **external 5V supply** with a **common ground** to the board.
- **3.3V data level.** ESP32 GPIO drives 3.3V; WS2812 powered at 5V wants ~3.5V on
  DIN. Short strips usually work; add a level shifter if the first pixel is flaky.
- **`led_count` must match the strip** (it sizes the per-pixel buffer and `max_leds`).
- **Tool descriptions are the prompt.** If the model misuses a tool, improve the
  description and parameter ranges — that text is all the LLM has to go on.
