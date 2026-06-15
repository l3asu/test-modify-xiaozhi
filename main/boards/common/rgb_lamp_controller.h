#ifndef __RGB_LAMP_CONTROLLER_H__
#define __RGB_LAMP_CONTROLLER_H__

#include "mcp_server.h"
#include "board.h"
#include "display.h"

#include <driver/gpio.h>
#include <led_strip.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <lvgl.h>
#include <algorithm>
#include <atomic>
#include <mutex>
#include <vector>

// RgbLampController: exposes a WS2812 RGB LED strip to the AI via MCP tools.
//   self.lamp.turn_on        - turn the lamp on (last colors, or white if none set)
//   self.lamp.turn_off       - turn the lamp off
//   self.lamp.set_color      - set ALL LEDs to one RGB color (0-255 each) and turn on
//   self.lamp.set_pixel      - set ONE LED (by index) to an RGB color and turn on
//   self.lamp.set_brightness - set brightness 0-100 (%) and re-apply
//   self.lamp.get_state      - report power / brightness / LED count as JSON
//   self.lamp.set_timer      - keep the current lamp color for N seconds, then
//                              auto-return to humidity monitor mode
//   self.lamp.show_dashboard - show the on-screen LED dashboard bar
//   self.lamp.hide_dashboard - hide the dashboard bar
//   self.lamp.bar_mode_on    - resume the sensor level-bar display (see below)
//
// Bar mode: external code (e.g. TempHumidityMonitor) can show a level on the
// strip via ShowLevelBar(lit, r, g, b) - the first `lit` LEDs light up in the
// given color. The strip starts in bar mode; ANY normal lamp command exits it
// and hands the strip to the user, self.lamp.bar_mode_on re-enables it.
// The user's per-pixel colors are kept separately and restored untouched.
//
// Drives a WS2812 strip using the espressif/led_strip component. Each LED keeps
// its own color in a per-pixel buffer, so the AI can paint patterns.
//
// Dashboard: a slim LVGL bar at the bottom of the LCD with one color swatch per
// LED (grey when off) and a "lit/total  brightness%" label. It is created lazily
// ONLY when the user asks for it via self.lamp.show_dashboard (never in the
// constructor, so boot stays clean). While shown it refreshes automatically on
// every lamp change; while hidden, lamp commands never make it reappear.
// Lightweight widgets only - no extra framebuffers.
class RgbLampController {
private:
    led_strip_handle_t led_strip_ = nullptr;
    uint32_t led_count_ = 1;
    bool power_ = false;
    std::vector<uint8_t> r_, g_, b_;       // per-pixel color (default white)
    uint8_t brightness_ = 50;              // 0-100 (%)
    std::atomic<bool> bar_mode_{true};     // strip shows the sensor level bar
    bool dashboard_visible_ = false;       // on-screen bar only when user asks
    std::mutex strip_mutex_;               // strip written from 2 tasks
    esp_timer_handle_t revert_timer_ = nullptr;  // one-shot: lamp -> monitor
    // Last humidity bar seen (recorded even while a manual lamp color shows) so
    // monitor_mode can restore it instantly instead of waiting for the next poll.
    int last_lit_ = 0;
    uint8_t last_r_ = 0, last_g_ = 0, last_b_ = 0;
    bool have_bar_ = false;

    // Dashboard widgets (all access under the display lock)
    lv_obj_t* panel_ = nullptr;
    lv_obj_t* label_ = nullptr;
    std::vector<lv_obj_t*> swatches_;

    // hue 0-359 -> RGB (full saturation/value). Used by the rainbow tool.
    static void HueToRgb(int hue, uint8_t* r, uint8_t* g, uint8_t* b) {
        hue = ((hue % 360) + 360) % 360;
        int region = hue / 60;             // 0..5
        int rem = (hue % 60) * 255 / 60;   // 0..254 within the region
        switch (region) {
            case 0:  *r = 255;       *g = rem;       *b = 0;         break;
            case 1:  *r = 255 - rem; *g = 255;       *b = 0;         break;
            case 2:  *r = 0;         *g = 255;       *b = rem;       break;
            case 3:  *r = 0;         *g = 255 - rem; *b = 255;       break;
            case 4:  *r = rem;       *g = 0;         *b = 255;       break;
            default: *r = 255;       *g = 0;         *b = 255 - rem; break;
        }
    }

    // Push current power/colors/brightness to every LED in the strip.
    void Apply() {
        if (led_strip_ == nullptr) {
            return;
        }
        std::lock_guard<std::mutex> lock(strip_mutex_);
        if (power_) {
            for (uint32_t i = 0; i < led_count_; i++) {
                uint8_t r = (uint16_t)r_[i] * brightness_ / 100;
                uint8_t g = (uint16_t)g_[i] * brightness_ / 100;
                uint8_t b = (uint16_t)b_[i] * brightness_ / 100;
                led_strip_set_pixel(led_strip_, i, r, g, b);
            }
            led_strip_refresh(led_strip_);
        } else {
            led_strip_clear(led_strip_);
        }
    }

    // Create the dashboard bar. Display lock must be held.
    void EnsureDashboard() {
        if (panel_ != nullptr) {
            return;
        }
        lv_obj_t* screen = lv_screen_active();
        if (screen == nullptr) {
            return;
        }
        panel_ = lv_obj_create(screen);
        lv_obj_add_flag(panel_, LV_OBJ_FLAG_FLOATING);   // ignore the screen's layout
        lv_obj_clear_flag(panel_, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_size(panel_, LV_PCT(100), LV_SIZE_CONTENT);
        // Sits ABOVE the env monitor status bar (two-line, ~48px, bottom) so
        // both can be shown at the same time without overlapping.
        lv_obj_align(panel_, LV_ALIGN_BOTTOM_MID, 0, -48);
        lv_obj_set_style_radius(panel_, 0, 0);
        lv_obj_set_style_border_width(panel_, 0, 0);
        lv_obj_set_style_bg_color(panel_, lv_color_black(), 0);
        lv_obj_set_style_bg_opa(panel_, LV_OPA_80, 0);
        lv_obj_set_style_pad_all(panel_, 4, 0);
        lv_obj_set_style_pad_column(panel_, 4, 0);
        lv_obj_set_flex_flow(panel_, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(panel_, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

        swatches_.resize(led_count_, nullptr);
        for (uint32_t i = 0; i < led_count_; i++) {
            lv_obj_t* sw = lv_obj_create(panel_);
            lv_obj_clear_flag(sw, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_set_size(sw, 16, 16);   // small enough for 8+ LEDs and the
            lv_obj_set_style_radius(sw, 4, 0);  // text label on a 320px screen
            lv_obj_set_style_border_width(sw, 1, 0);
            lv_obj_set_style_border_color(sw, lv_color_make(120, 120, 120), 0);
            lv_obj_set_style_pad_all(sw, 0, 0);
            swatches_[i] = sw;
        }
        label_ = lv_label_create(panel_);
        lv_obj_set_style_text_color(label_, lv_color_white(), 0);
        lv_label_set_text(label_, "");
    }

    // Refresh swatch colors + label from current state. Display lock must be held.
    void RefreshDashboard() {
        if (panel_ == nullptr) {
            return;
        }
        int lit = 0;
        for (uint32_t i = 0; i < led_count_; i++) {
            bool on = power_ && (r_[i] != 0 || g_[i] != 0 || b_[i] != 0);
            lv_obj_set_style_bg_color(swatches_[i],
                on ? lv_color_make(r_[i], g_[i], b_[i]) : lv_color_make(35, 35, 35), 0);
            lv_obj_set_style_bg_opa(swatches_[i], LV_OPA_COVER, 0);
            if (on) {
                lit++;
            }
        }
        lv_label_set_text_fmt(label_, "%d/%d  %d%%", lit, (int)led_count_, (int)brightness_);
    }

    // Refresh the dashboard IF the user has it open. A no-op while hidden, so
    // ordinary lamp commands never make the bar appear on their own. Safe to call
    // from MCP callbacks (not from the constructor - Board::GetInstance() must not
    // be re-entered during board init).
    void UpdateDashboard() {
        if (!dashboard_visible_) {
            return;
        }
        auto display = Board::GetInstance().GetDisplay();
        if (display == nullptr) {
            return;
        }
        DisplayLockGuard lock(display);
        EnsureDashboard();
        RefreshDashboard();
    }

    // ----------------------- Lamp auto-revert timer ------------------------
    // One-shot timer: when it fires, hand the strip back to humidity monitor
    // mode. The bar redraws on the next sensor poll (<= 5 s).
    static void RevertTimerCb(void* arg) {
        auto* self = static_cast<RgbLampController*>(arg);
        self->bar_mode_ = true;
        self->RepaintBar();   // hand the strip back to the humidity bar at once
    }

    void EnsureRevertTimer() {
        if (revert_timer_ != nullptr) {
            return;
        }
        esp_timer_create_args_t args = {};
        args.callback = &RgbLampController::RevertTimerCb;
        args.arg = this;
        args.name = "lamp_revert";
        esp_timer_create(&args, &revert_timer_);
    }

    // Stop a pending revert so a fresh manual command isn't auto-reverted by an
    // old timer. Safe to call when the timer is not running.
    void CancelRevertTimer() {
        if (revert_timer_ != nullptr) {
            esp_timer_stop(revert_timer_);
        }
    }

public:
    // Show a level bar: the first `lit` LEDs in the given color, the rest off.
    // Called by external code (e.g. the humidity monitor). Does nothing unless
    // the strip is in bar mode, so it never fights the user's lamp commands.
    // Does not touch the user's per-pixel color buffer.
    void ShowLevelBar(int lit, uint8_t r, uint8_t g, uint8_t b) {
        if (led_strip_ == nullptr) {
            return;
        }
        std::lock_guard<std::mutex> lock(strip_mutex_);
        // Always remember the latest bar, even while a manual lamp color is
        // showing, so monitor_mode can restore it immediately.
        last_lit_ = std::clamp(lit, 0, (int)led_count_);
        last_r_ = r; last_g_ = g; last_b_ = b;
        have_bar_ = true;
        if (!bar_mode_) {
            return;   // lamp mode: record only, don't touch the strip
        }
        PaintLevelBarLocked();
    }

    // Repaint the humidity bar from the last reading. Lets monitor_mode and the
    // auto-revert timer take effect at once, not on the next sensor poll.
    void RepaintBar() {
        std::lock_guard<std::mutex> lock(strip_mutex_);
        if (have_bar_ && led_strip_ != nullptr) {
            PaintLevelBarLocked();
        }
    }

    // Draw last_lit_ LEDs in the last bar color, the rest off. Caller holds
    // strip_mutex_.
    void PaintLevelBarLocked() {
        for (uint32_t i = 0; i < led_count_; i++) {
            if ((int)i < last_lit_) {
                led_strip_set_pixel(led_strip_, i,
                    (uint16_t)last_r_ * brightness_ / 100,
                    (uint16_t)last_g_ * brightness_ / 100,
                    (uint16_t)last_b_ * brightness_ / 100);
            } else {
                led_strip_set_pixel(led_strip_, i, 0, 0, 0);
            }
        }
        led_strip_refresh(led_strip_);
    }

    explicit RgbLampController(gpio_num_t gpio, uint32_t led_count = 1, bool start_on = false)
        : led_count_(led_count),
          r_(led_count, 255), g_(led_count, 255), b_(led_count, 255) {
        if (gpio == GPIO_NUM_NC) {
            ESP_LOGW("RgbLamp", "GPIO_NUM_NC, RGB lamp disabled");
            return;
        }

        led_strip_config_t strip_config = {};
        strip_config.strip_gpio_num = gpio;
        strip_config.max_leds = led_count;
        strip_config.color_component_format = LED_STRIP_COLOR_COMPONENT_FMT_GRB;
        strip_config.led_model = LED_MODEL_WS2812;

        led_strip_rmt_config_t rmt_config = {};
        rmt_config.resolution_hz = 10 * 1000 * 1000;  // 10MHz

        ESP_ERROR_CHECK(led_strip_new_rmt_device(&strip_config, &rmt_config, &led_strip_));
        led_strip_clear(led_strip_);

        // Optionally power on at boot with the default color (white). Useful as a
        // wiring/power self-test, and the AI can still turn it off later.
        // (No dashboard work here - the display UI is not ready during board init.)
        power_ = start_on;
        Apply();

        auto& mcp_server = McpServer::GetInstance();

        mcp_server.AddTool("self.lamp.get_state",
            "Get the RGB lamp state (power, brightness, number of LEDs)",
            PropertyList(), [this](const PropertyList&) -> ReturnValue {
                char buf[96];
                snprintf(buf, sizeof(buf),
                    "{\"power\": %s, \"brightness\": %d, \"led_count\": %d}",
                    power_ ? "true" : "false", brightness_, (int)led_count_);
                return std::string(buf);
            });

        mcp_server.AddTool("self.lamp.turn_on", "Turn on the RGB lamp",
            PropertyList(), [this](const PropertyList&) -> ReturnValue {
                bar_mode_ = false;
                CancelRevertTimer();  // a new manual command clears any timer
                power_ = true;
                Apply();
                UpdateDashboard();
                return true;
            });

        mcp_server.AddTool("self.lamp.turn_off", "Turn off the RGB lamp",
            PropertyList(), [this](const PropertyList&) -> ReturnValue {
                bar_mode_ = false;
                CancelRevertTimer();  // a new manual command clears any timer
                power_ = false;
                Apply();
                UpdateDashboard();
                return true;
            });

        mcp_server.AddTool("self.lamp.set_color",
            "Set ALL LEDs on the strip to one RGB color (0-255 each) and turn the lamp on",
            PropertyList({
                Property("red", kPropertyTypeInteger, 0, 255),
                Property("green", kPropertyTypeInteger, 0, 255),
                Property("blue", kPropertyTypeInteger, 0, 255)
            }), [this](const PropertyList& properties) -> ReturnValue {
                bar_mode_ = false;
                CancelRevertTimer();  // a new manual command clears any timer
                uint8_t r = (uint8_t)properties["red"].value<int>();
                uint8_t g = (uint8_t)properties["green"].value<int>();
                uint8_t b = (uint8_t)properties["blue"].value<int>();
                std::fill(r_.begin(), r_.end(), r);
                std::fill(g_.begin(), g_.end(), g);
                std::fill(b_.begin(), b_.end(), b);
                power_ = true;
                Apply();
                UpdateDashboard();
                return true;
            });

        mcp_server.AddTool("self.lamp.set_pixel",
            "Set the color of a single LED on the strip by its index (0 = first LED). "
            "Call this once per LED to give each a different color; all changes show together. "
            "Use get_state to learn how many LEDs there are.",
            PropertyList({
                Property("index", kPropertyTypeInteger, 0, (int)led_count_ - 1),
                Property("red", kPropertyTypeInteger, 0, 255),
                Property("green", kPropertyTypeInteger, 0, 255),
                Property("blue", kPropertyTypeInteger, 0, 255)
            }), [this](const PropertyList& properties) -> ReturnValue {
                bar_mode_ = false;
                CancelRevertTimer();  // a new manual command clears any timer
                int index = std::clamp(properties["index"].value<int>(), 0, (int)led_count_ - 1);
                r_[index] = (uint8_t)properties["red"].value<int>();
                g_[index] = (uint8_t)properties["green"].value<int>();
                b_[index] = (uint8_t)properties["blue"].value<int>();
                power_ = true;
                Apply();
                UpdateDashboard();
                return true;
            });

        mcp_server.AddTool("self.lamp.rainbow",
            "Set the whole LED strip to a rainbow pattern in ONE call (each LED a "
            "different spectrum color: red, orange, yellow, green, cyan, blue, "
            "purple, magenta) and turn the lamp on. ALWAYS use this tool when the "
            "user asks for rainbow colors (Thai: สีรุ้ง / รุ้งกินน้ำ, often "
            "misheard as สีลุง / สีลง / รุงกินน้ำ) - do NOT use set_color or "
            "set_pixel for rainbows.",
            PropertyList(), [this](const PropertyList&) -> ReturnValue {
                bar_mode_ = false;
                CancelRevertTimer();  // a new manual command clears any timer
                for (uint32_t i = 0; i < led_count_; i++) {
                    uint8_t r, g, b;
                    HueToRgb((int)(i * 360 / led_count_), &r, &g, &b);
                    r_[i] = r; g_[i] = g; b_[i] = b;
                }
                power_ = true;
                Apply();
                UpdateDashboard();
                return true;
            });

        mcp_server.AddTool("self.lamp.set_brightness",
            "Set the RGB lamp brightness (0-100 percent)",
            PropertyList({
                Property("brightness", kPropertyTypeInteger, 0, 100)
            }), [this](const PropertyList& properties) -> ReturnValue {
                brightness_ = (uint8_t)std::clamp(properties["brightness"].value<int>(), 0, 100);
                Apply();
                UpdateDashboard();
                return true;
            });

        mcp_server.AddTool("self.lamp.monitor_mode",
            "Turn the LED strip back into humidity MONITOR mode: it shows the "
            "humidity level bar (1 LED per 10% humidity; orange = dry, green = "
            "comfortable, blue = humid). Use when the user asks for monitor mode, "
            "bar mode, or to show humidity on the strip. Any normal lamp command "
            "(turn_on, turn_off, set_color, set_pixel, rainbow) exits this mode "
            "and gives the strip back to the user.",
            PropertyList(), [this](const PropertyList&) -> ReturnValue {
                bar_mode_ = true;
                CancelRevertTimer();
                RepaintBar();   // restore the humidity bar immediately
                return true;
            });

        mcp_server.AddTool("self.lamp.set_timer",
            "Keep the lamp in its CURRENT color for a number of SECONDS, then "
            "automatically switch back to humidity monitor mode. Convert any "
            "spoken duration to whole seconds first: '1 second'->1, '30s'->30, "
            "'10 minutes'->600, '2 hours'->7200. Call this AFTER setting the "
            "color (set_color / set_pixel / rainbow / turn_on). Range 1-86400.",
            PropertyList({
                Property("seconds", kPropertyTypeInteger, 1, 86400)
            }), [this](const PropertyList& properties) -> ReturnValue {
                int secs = std::clamp(properties["seconds"].value<int>(), 1, 86400);
                EnsureRevertTimer();
                esp_timer_stop(revert_timer_);   // restart if already running
                esp_timer_start_once(revert_timer_, (uint64_t)secs * 1000000ULL);
                return true;
            });

        mcp_server.AddTool("self.lamp.show_dashboard",
            "Show the LED strip dashboard bar on the screen "
            "(one color swatch per LED, lit count and brightness)",
            PropertyList(), [this](const PropertyList&) -> ReturnValue {
                auto display = Board::GetInstance().GetDisplay();
                if (display == nullptr) {
                    return false;
                }
                DisplayLockGuard lock(display);
                EnsureDashboard();
                if (panel_ == nullptr) {
                    return false;
                }
                dashboard_visible_ = true;
                lv_obj_clear_flag(panel_, LV_OBJ_FLAG_HIDDEN);
                RefreshDashboard();
                return true;
            });

        mcp_server.AddTool("self.lamp.hide_dashboard",
            "Hide the LED strip dashboard bar",
            PropertyList(), [this](const PropertyList&) -> ReturnValue {
                auto display = Board::GetInstance().GetDisplay();
                if (display == nullptr) {
                    return false;
                }
                DisplayLockGuard lock(display);
                dashboard_visible_ = false;
                if (panel_ != nullptr) {
                    lv_obj_add_flag(panel_, LV_OBJ_FLAG_HIDDEN);
                }
                return true;
            });
    }

    ~RgbLampController() {
        if (revert_timer_ != nullptr) {
            esp_timer_stop(revert_timer_);
            esp_timer_delete(revert_timer_);
        }
        if (led_strip_ != nullptr) {
            led_strip_del(led_strip_);
        }
    }
};

#endif  // __RGB_LAMP_CONTROLLER_H__
