#ifndef _TEMP_HUMIDITY_MONITOR_H_
#define _TEMP_HUMIDITY_MONITOR_H_

// ===========================================================================
// TempHumidityMonitor - DHT22/DHT11 environment monitor with RGB status LED.
//
// Self-contained, header-only "spread" component built the same way as
// boards/common/rgb_lamp_controller.h: it owns its hardware, runs a background
// polling task, and registers its own MCP tools so the AI / app can read the
// status. No edits to application.cc, mcp_server.* or CMakeLists.txt are needed.
//
// What it does
// ------------
//   * Reads temperature + humidity from a DHT22 (or DHT11) every few seconds.
//   * Drives a common-cathode RGB LED (KY-016 style, 3 PWM pins) to show a
//     traffic-light status by TEMPERATURE:
//         green  = normal   (temp <  warning threshold)
//         yellow = warning   (warning <= temp < danger)
//         red    = danger    (temp >= danger threshold)
//         blue   = sensor error / no reading yet
//   * Exposes MCP tools:
//         self.sensor.get_status      -> JSON {temperature, humidity, status, valid}
//         self.sensor.get_thresholds  -> JSON {warning, danger}
//         self.sensor.set_thresholds(warning, danger)
//         self.sensor.set_brightness(brightness 0-100)
//         self.sensor.show_dashboard / self.sensor.hide_dashboard
//         self.sensor.get_dashboard_url
//   * Shows an optional on-screen dashboard bar (LVGL) with a colored status
//     dot and "24.6C  61%  NORMAL" - only if the board has a display.
//   * Hosts a web dashboard on port 80 (same WiFi network):
//         http://<device-ip>/            auto-refreshing status page
//         http://<device-ip>/api/status  JSON readings
//         http://<device-ip>/api/config?warning=28&danger=32&brightness=60
//     Ask the AI "what's the dashboard URL?" (self.sensor.get_dashboard_url).
//
// Usage (in your board's .cc):
//   #include "temp_humidity_monitor.h"
//   ...
//   void InitializeTools() {
//       static TempHumidityMonitor env_monitor(
//           GPIO_NUM_21,   // DHT data
//           GPIO_NUM_2,    // RGB red
//           GPIO_NUM_3,    // RGB green
//           GPIO_NUM_14,   // RGB blue
//           DhtSensor::DHT22);
//   }
//   // call InitializeTools() at the end of your board constructor.
// ===========================================================================

#include "dht_sensor.h"
#include "mcp_server.h"
#include "settings.h"
#include "board.h"
#include "display.h"

#include <driver/gpio.h>
#include <driver/ledc.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <esp_log.h>
#include <esp_http_server.h>
#include <esp_netif.h>
#include <lvgl.h>

#include <algorithm>
#include <atomic>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <mutex>

// --- Status colors (R, G, B 0-255). Tweak here if you want different hues. ---
#define ENV_COLOR_NORMAL   0,   255, 0      // green
#define ENV_COLOR_WARNING  255, 150, 0      // amber / yellow
#define ENV_COLOR_DANGER   255, 0,   0      // red
#define ENV_COLOR_ERROR    0,   0,   60     // dim blue

// --- LEDC resources. Override in the board's config.h (before including this
// header) if they collide with your board's other PWM users. Note: the common
// PwmBacklight uses LEDC_TIMER_0 / LEDC_CHANNEL_0 (see backlight.cc). ---
#ifndef ENV_LEDC_TIMER
#define ENV_LEDC_TIMER     LEDC_TIMER_2
#endif
#ifndef ENV_LEDC_MODE
#define ENV_LEDC_MODE      LEDC_LOW_SPEED_MODE
#endif
#ifndef ENV_LEDC_CH_R
#define ENV_LEDC_CH_R      LEDC_CHANNEL_3
#endif
#ifndef ENV_LEDC_CH_G
#define ENV_LEDC_CH_G      LEDC_CHANNEL_4
#endif
#ifndef ENV_LEDC_CH_B
#define ENV_LEDC_CH_B      LEDC_CHANNEL_5
#endif

class TempHumidityMonitor {
public:
    enum Status { kUnknown, kNormal, kWarning, kDanger, kError };

    // dht_pin                : DHT22/DHT11 data pin
    // r_pin / g_pin / b_pin  : RGB LED pins (GPIO_NUM_NC to disable the LED)
    // type                   : DhtSensor::DHT22 (default) or DhtSensor::DHT11
    // common_anode           : true if the RGB module is common-anode (inverts PWM)
    // poll_interval_ms       : how often to read the sensor
    TempHumidityMonitor(gpio_num_t dht_pin,
                        gpio_num_t r_pin, gpio_num_t g_pin, gpio_num_t b_pin,
                        DhtSensor::Type type = DhtSensor::DHT22,
                        bool common_anode = false,
                        uint32_t poll_interval_ms = 5000)
        : dht_(dht_pin, type),
          dht_pin_(dht_pin), dht_type_(type),
          r_pin_(r_pin), g_pin_(g_pin), b_pin_(b_pin),
          common_anode_(common_anode),
          poll_interval_ms_(poll_interval_ms) {

        // Load persisted settings (thresholds in whole degrees, brightness %).
        Settings settings("env_mon");
        warning_c_ = settings.GetInt("warn", 28);   // >= this -> yellow
        danger_c_  = settings.GetInt("danger", 32);  // >= this -> red
        brightness_ = settings.GetInt("bright", 60); // 0-100

        // If a previous auto-probe found the DHT on a different pin, restore
        // that result (and keep the LED-leg swap consistent) so we don't spend
        // 20+ seconds re-probing on every boot.
        int saved_pin = settings.GetInt("dht_pin", -1);
        if (saved_pin >= 0 && saved_pin != (int)dht_pin_) {
            gpio_num_t found = (gpio_num_t)saved_pin;
            if (found == r_pin_)      r_pin_ = dht_pin_;
            else if (found == g_pin_) g_pin_ = dht_pin_;
            else if (found == b_pin_) b_pin_ = dht_pin_;
            ESP_LOGW("EnvMonitor",
                     "using saved DHT pin GPIO%d (earlier auto-probe result)",
                     saved_pin);
            dht_pin_ = found;
            dht_ = DhtSensor(dht_pin_, dht_type_);
        }

        InitLed();
        SetLedColor(ENV_COLOR_ERROR);   // show "no data yet"

        RegisterTools();

        // Background polling task. Reads the DHT, updates the LED + dashboard.
        xTaskCreate(&TempHumidityMonitor::MonitorTask, "env_monitor",
                    6144, this, 3, &task_handle_);
    }

    // Optional: called after every poll with (temp_c, humidity_pct, status,
    // valid). Lets the board feed other outputs, e.g. a humidity bar on the
    // WS2812 strip. Called from the monitor task - keep it quick.
    void SetReadingCallback(std::function<void(float, float, int, bool)> cb) {
        reading_cb_ = std::move(cb);
    }

    ~TempHumidityMonitor() {
        if (task_handle_) {
            vTaskDelete(task_handle_);
        }
        if (httpd_) {
            httpd_stop(httpd_);
        }
    }

private:
    DhtSensor dht_;
    gpio_num_t dht_pin_;
    DhtSensor::Type dht_type_;
    bool probe_done_ = false;
    gpio_num_t r_pin_, g_pin_, b_pin_;
    bool common_anode_;
    uint32_t poll_interval_ms_;
    TaskHandle_t task_handle_ = nullptr;

    std::mutex data_mutex_;
    float temperature_ = 0.0f;
    float humidity_ = 0.0f;
    bool valid_ = false;
    std::atomic<int> status_{kUnknown};

    int warning_c_;
    int danger_c_;
    int brightness_;
    std::function<void(float, float, int, bool)> reading_cb_;

    // Web dashboard.
    httpd_handle_t httpd_ = nullptr;
    bool url_logged_ = false;
    bool start_warned_ = false;

    // Dashboard widgets (touched only under the display lock).
    lv_obj_t* panel_ = nullptr;
    lv_obj_t* dot_ = nullptr;        // temperature status dot
    lv_obj_t* label_ = nullptr;      // temperature line
    lv_obj_t* hum_dot_ = nullptr;    // humidity stage dot
    lv_obj_t* hum_label_ = nullptr;  // humidity line
    bool auto_show_dashboard_ = true;

    // ----------------------- RGB LED (LEDC PWM) ----------------------------
    void InitLedChannel(gpio_num_t pin, ledc_channel_t ch) {
        if (pin == GPIO_NUM_NC) {
            return;
        }
        ledc_channel_config_t c = {};
        c.gpio_num = pin;
        c.speed_mode = ENV_LEDC_MODE;
        c.channel = ch;
        c.timer_sel = ENV_LEDC_TIMER;
        c.intr_type = LEDC_INTR_DISABLE;
        c.duty = common_anode_ ? 255 : 0;   // start off
        c.hpoint = 0;
        ledc_channel_config(&c);
    }

    void InitLed() {
        if (r_pin_ == GPIO_NUM_NC && g_pin_ == GPIO_NUM_NC && b_pin_ == GPIO_NUM_NC) {
            return;
        }
        ledc_timer_config_t t = {};
        t.speed_mode = ENV_LEDC_MODE;
        t.duty_resolution = LEDC_TIMER_8_BIT;   // 0-255
        t.timer_num = ENV_LEDC_TIMER;
        t.freq_hz = 5000;
        t.clk_cfg = LEDC_AUTO_CLK;
        ledc_timer_config(&t);

        InitLedChannel(r_pin_, ENV_LEDC_CH_R);
        InitLedChannel(g_pin_, ENV_LEDC_CH_G);
        InitLedChannel(b_pin_, ENV_LEDC_CH_B);
    }

    void WriteChannel(gpio_num_t pin, ledc_channel_t ch, int value) {
        if (pin == GPIO_NUM_NC) {
            return;
        }
        int out = value * brightness_ / 100;
        out = std::clamp(out, 0, 255);
        if (common_anode_) {
            out = 255 - out;
        }
        ledc_set_duty(ENV_LEDC_MODE, ch, out);
        ledc_update_duty(ENV_LEDC_MODE, ch);
    }

    void SetLedColor(int r, int g, int b) {
        WriteChannel(r_pin_, ENV_LEDC_CH_R, r);
        WriteChannel(g_pin_, ENV_LEDC_CH_G, g);
        WriteChannel(b_pin_, ENV_LEDC_CH_B, b);
    }

    void ApplyStatusColor(int status) {
        switch (status) {
            case kNormal:  SetLedColor(ENV_COLOR_NORMAL);  break;
            case kWarning: SetLedColor(ENV_COLOR_WARNING); break;
            case kDanger:  SetLedColor(ENV_COLOR_DANGER);  break;
            default:       SetLedColor(ENV_COLOR_ERROR);   break;
        }
    }

    // Shared by the MCP tools and the web API. Returns false on bad input.
    bool SetThresholds(int warning, int danger) {
        if (warning >= danger || warning < -10 || danger > 80) {
            return false;
        }
        // Update thresholds and re-evaluate status atomically with respect to
        // the monitor task, so the LED never reflects a half-applied change.
        int s = -1;
        {
            std::lock_guard<std::mutex> lock(data_mutex_);
            warning_c_ = warning;
            danger_c_ = danger;
            if (valid_) {
                s = ClassifyTemperature(temperature_);
                status_.store(s);
            }
        }
        Settings settings("env_mon", true);  // NVS write outside the lock
        settings.SetInt("warn", warning);
        settings.SetInt("danger", danger);
        if (s >= 0) {
            ApplyStatusColor(s);
        }
        return true;
    }

    void SetBrightnessPct(int brightness) {
        brightness_ = std::clamp(brightness, 0, 100);
        Settings settings("env_mon", true);
        settings.SetInt("bright", brightness_);
        ApplyStatusColor(status_.load());
    }

    int ClassifyTemperature(float t) const {
        if (t >= (float)danger_c_)  return kDanger;
        if (t >= (float)warning_c_) return kWarning;
        return kNormal;
    }

    // Humidity stage, matching the LED strip bands (level 0-3 / 4-6 / 7+).
    static const char* HumidityStageName(float h) {
        if (h < 40.0f) return "DRY";
        if (h < 70.0f) return "COMFORT";
        return "HUMID";
    }

    static const char* StatusName(int s) {
        switch (s) {
            case kNormal:  return "normal";
            case kWarning: return "warning";
            case kDanger:  return "danger";
            case kError:   return "error";
            default:       return "unknown";
        }
    }

    // ----------------------- Background polling -----------------------------
    static void MonitorTask(void* arg) {
        auto* self = static_cast<TempHumidityMonitor*>(arg);
        // Let the board finish booting before the first read / display touch.
        vTaskDelay(pdMS_TO_TICKS(3000));
        int fail_count = 0;
        for (;;) {
            // Start (or retry, e.g. if the WiFi-config portal held port 80).
            self->StartWebServer();
            float t = 0, h = 0;
            if (self->dht_.Read(&t, &h)) {
                fail_count = 0;
                int status;
                {
                    std::lock_guard<std::mutex> lock(self->data_mutex_);
                    self->temperature_ = t;
                    self->humidity_ = h;
                    self->valid_ = true;
                    status = self->ClassifyTemperature(t);
                    self->status_.store(status);
                }
                self->ApplyStatusColor(status);
                if (self->reading_cb_) {
                    self->reading_cb_(t, h, status, true);
                }
                ESP_LOGI("EnvMonitor", "%.1fC  %.1f%%RH  -> %s",
                         t, h, StatusName(status));
            } else if (++fail_count >= 3) {
                {
                    std::lock_guard<std::mutex> lock(self->data_mutex_);
                    self->valid_ = false;
                    self->status_.store(kError);
                }
                self->ApplyStatusColor(kError);
                if (self->reading_cb_) {
                    self->reading_cb_(0, 0, kError, false);
                }
                ESP_LOGW("EnvMonitor", "DHT read failed (GPIO%d)", (int)self->dht_pin_);
                // One-time wiring helper: maybe the DATA wire landed on one of
                // the other port pins (JST cables cross over easily).
                if (!self->probe_done_) {
                    self->probe_done_ = true;
                    self->ProbeForSensor();
                }
            }
            self->UpdateDashboard();
            // Log the dashboard URL once WiFi is up (helps the user find it).
            if (!self->url_logged_) {
                char url[48];
                if (self->GetDashboardUrl(url, sizeof(url))) {
                    ESP_LOGI("EnvMonitor", "web dashboard: %s", url);
                    self->url_logged_ = true;
                }
            }
            vTaskDelay(pdMS_TO_TICKS(self->poll_interval_ms_));
        }
    }

    // One-time auto-diagnosis: if the DHT never answers on its configured pin,
    // try the LED pins (the other wires of the same expansion port). If the
    // sensor answers on one of them, the DATA wire is swapped with an LED leg:
    // adopt that pin as DHT and move the LED channel to the old DHT pin, so
    // everything works without reflashing. The serial log says what was found.
    void ProbeForSensor() {
        ESP_LOGW("EnvMonitor",
                 "probing other port pins for the DHT (check wiring)...");
        // LED off while probing - its PWM can couple into floating wires of
        // the same cable and fake a response.
        SetLedColor(0, 0, 0);
        gpio_num_t* led_pins[] = { &r_pin_, &g_pin_, &b_pin_ };
        gpio_num_t found = GPIO_NUM_NC;
        for (auto* led_pin : led_pins) {
            if (*led_pin == GPIO_NUM_NC) {
                continue;
            }
            DhtSensor probe(*led_pin, dht_type_);
            vTaskDelay(pdMS_TO_TICKS(2500));   // sensor needs ~2s after power/glitch
            float t = 0, h = 0;
            if (probe.Read(&t, &h)) {
                found = *led_pin;
                ESP_LOGW("EnvMonitor",
                         "DHT FOUND on GPIO%d (%.1fC %.1f%%RH)! DATA wire is "
                         "swapped with an LED wire - adopting GPIO%d as DHT and "
                         "GPIO%d as LED. Fix the wiring (or ENV_* defines) when "
                         "convenient.",
                         (int)found, t, h, (int)found, (int)dht_pin_);
                // Swap roles: old DHT pin becomes this LED channel's pin.
                *led_pin = dht_pin_;
                dht_pin_ = found;
                dht_ = DhtSensor(dht_pin_, dht_type_);
                // Remember the result so the next boot skips the re-probe.
                {
                    Settings settings("env_mon", true);
                    settings.SetInt("dht_pin", (int)dht_pin_);
                }
                break;
            }
        }
        if (found == GPIO_NUM_NC) {
            ESP_LOGW("EnvMonitor",
                     "no DHT found on any port pin. Check: VCC->3.3V, GND, "
                     "DATA pull-up (4.7k-10k to 3.3V), and that DATA is NOT "
                     "on the I2C port's IO15/IO16 wires.");
        }
        // Probing reconfigured the LED GPIOs - rebind LEDC and restore color.
        InitLed();
        ApplyStatusColor(status_.load());
    }

    // ----------------------- On-screen dashboard ----------------------------
    static lv_color_t StatusLvColor(int s) {
        switch (s) {
            case kNormal:  return lv_color_make(0, 200, 0);
            case kWarning: return lv_color_make(255, 170, 0);
            case kDanger:  return lv_color_make(230, 0, 0);
            default:       return lv_color_make(60, 90, 200);
        }
    }

    // Humidity stage color, matching the LED strip bands.
    static lv_color_t StageLvColor(float h) {
        if (h < 40.0f) return lv_color_make(255, 140, 0);   // dry - orange
        if (h < 70.0f) return lv_color_make(0, 200, 0);     // comfortable - green
        return lv_color_make(40, 120, 255);                 // humid - blue
    }

    // Display lock must be held. Two-line bar so it fits narrow screens:
    //   [dot] 25.1 C  NORMAL
    //   [dot] 54 %    COMFORT
    void EnsureDashboard() {
        if (panel_ != nullptr) {
            return;
        }
        lv_obj_t* screen = lv_screen_active();
        if (screen == nullptr) {
            return;
        }
        panel_ = lv_obj_create(screen);
        lv_obj_add_flag(panel_, LV_OBJ_FLAG_FLOATING);
        lv_obj_clear_flag(panel_, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_set_size(panel_, LV_PCT(100), LV_SIZE_CONTENT);
        lv_obj_align(panel_, LV_ALIGN_BOTTOM_MID, 0, 0);
        lv_obj_set_style_radius(panel_, 0, 0);
        lv_obj_set_style_border_width(panel_, 0, 0);
        lv_obj_set_style_bg_color(panel_, lv_color_black(), 0);
        lv_obj_set_style_bg_opa(panel_, LV_OPA_80, 0);
        lv_obj_set_style_pad_all(panel_, 4, 0);
        lv_obj_set_style_pad_row(panel_, 2, 0);
        lv_obj_set_flex_flow(panel_, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_flex_align(panel_, LV_FLEX_ALIGN_START,
                              LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START);

        auto make_row = [this](lv_obj_t** dot, lv_obj_t** label) {
            lv_obj_t* row = lv_obj_create(panel_);
            lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_set_size(row, LV_PCT(100), LV_SIZE_CONTENT);
            lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
            lv_obj_set_style_border_width(row, 0, 0);
            lv_obj_set_style_pad_all(row, 0, 0);
            lv_obj_set_style_pad_column(row, 8, 0);
            lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
            lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START,
                                  LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
            *dot = lv_obj_create(row);
            lv_obj_clear_flag(*dot, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_set_size(*dot, 14, 14);
            lv_obj_set_style_radius(*dot, LV_RADIUS_CIRCLE, 0);
            lv_obj_set_style_border_width(*dot, 0, 0);
            lv_obj_set_style_pad_all(*dot, 0, 0);
            *label = lv_label_create(row);
            lv_obj_set_style_text_color(*label, lv_color_white(), 0);
            lv_label_set_text(*label, "--");
        };
        make_row(&dot_, &label_);
        make_row(&hum_dot_, &hum_label_);
    }

    // Display lock must be held.
    void RefreshDashboard() {
        if (panel_ == nullptr) {
            return;
        }
        float t, h;
        bool valid;
        int s;
        {
            std::lock_guard<std::mutex> lock(data_mutex_);
            t = temperature_;
            h = humidity_;
            valid = valid_;
            s = status_.load();  // read with t/h so the dot matches the text
        }
        lv_obj_set_style_bg_color(dot_, StatusLvColor(s), 0);
        lv_obj_set_style_bg_opa(dot_, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_opa(hum_dot_, LV_OPA_COVER, 0);
        if (valid) {
            lv_obj_set_style_bg_color(hum_dot_, StageLvColor(h), 0);
            lv_label_set_text_fmt(label_, "%.1f C  %s", t, ToUpper(StatusName(s)));
            lv_label_set_text_fmt(hum_label_, "%.0f %%  %s", h, HumidityStageName(h));
        } else {
            lv_obj_set_style_bg_color(hum_dot_, StatusLvColor(kError), 0);
            lv_label_set_text(label_, "sensor: no data");
            lv_label_set_text(hum_label_, "--");
        }
    }

    static const char* ToUpper(const char* s) {
        static char buf[16];
        size_t i = 0;
        for (; s[i] && i < sizeof(buf) - 1; i++) {
            buf[i] = (s[i] >= 'a' && s[i] <= 'z') ? (s[i] - 32) : s[i];
        }
        buf[i] = '\0';
        return buf;
    }

    // Safe to call from the task / MCP callbacks (NOT from the constructor).
    void UpdateDashboard() {
        auto display = Board::GetInstance().GetDisplay();
        if (display == nullptr) {
            return;
        }
        DisplayLockGuard lock(display);
        if (panel_ == nullptr && !auto_show_dashboard_) {
            return;
        }
        EnsureDashboard();
        RefreshDashboard();
    }

    // ----------------------- Web dashboard ----------------------------------
    bool GetDashboardUrl(char* out, size_t out_len) {
        esp_netif_t* netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
        if (netif == nullptr) {
            return false;
        }
        esp_netif_ip_info_t ip;
        if (esp_netif_get_ip_info(netif, &ip) != ESP_OK || ip.ip.addr == 0) {
            return false;
        }
        snprintf(out, out_len, "http://" IPSTR "/", IP2STR(&ip.ip));
        return true;
    }

    void FillStatusJson(char* buf, size_t len) {
        float t, h;
        bool valid;
        int s, warn, danger;
        {
            std::lock_guard<std::mutex> lock(data_mutex_);
            t = temperature_; h = humidity_; valid = valid_;
            s = status_.load(); warn = warning_c_; danger = danger_c_;
        }
        snprintf(buf, len,
            "{\"temperature_c\": %.1f, \"humidity_percent\": %.1f, "
            "\"status\": \"%s\", \"humidity_stage\": \"%s\", \"valid\": %s, "
            "\"warning\": %d, \"danger\": %d, \"brightness\": %d}",
            t, h, StatusName(s), HumidityStageName(h), valid ? "true" : "false",
            warn, danger, brightness_);
    }

    static esp_err_t HandleIndex(httpd_req_t* req) {
        static const char kPage[] = R"HTMLPAGE(<!DOCTYPE html>
<html><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>Xiaozhi Environment Monitor</title>
<style>
 body{font-family:system-ui,sans-serif;background:#101418;color:#eee;margin:0;
      display:flex;flex-direction:column;align-items:center;padding:24px}
 h1{font-size:1.2rem;font-weight:600;margin:0 0 16px}
 #st{padding:10px 28px;border-radius:999px;font-weight:700;font-size:1.1rem;
     letter-spacing:.1em;color:#fff;background:#555;margin-bottom:20px}
 .cards{display:flex;gap:16px;flex-wrap:wrap;justify-content:center}
 .card{background:#1b2128;border-radius:14px;padding:18px 30px;text-align:center;
       min-width:130px}
 .card .v{font-size:2.4rem;font-weight:700}
 .card .l{color:#9ab;font-size:.85rem;margin-top:4px}
 form{margin-top:24px;background:#1b2128;border-radius:14px;padding:14px 18px;
      display:flex;gap:10px;align-items:center;flex-wrap:wrap;justify-content:center}
 input{width:64px;background:#0d1115;color:#eee;border:1px solid #334;
       border-radius:8px;padding:6px;text-align:center}
 button{background:#2563eb;border:0;color:#fff;border-radius:8px;
        padding:8px 16px;cursor:pointer}
 small{color:#789;margin-top:14px}
</style></head><body>
<h1>Xiaozhi Environment Monitor</h1>
<div id="st">--</div>
<div class="cards">
 <div class="card"><div class="v" id="t">--</div><div class="l">Temperature &deg;C</div></div>
 <div class="card"><div class="v" id="h">--</div><div class="l">Humidity %</div></div>
</div>
<form onsubmit="cfg(event)">
 warn <input id="w" type="number" min="-10" max="80">
 danger <input id="d" type="number" min="-10" max="80">
 led % <input id="b" type="number" min="0" max="100">
 <button>Apply</button>
</form>
<small id="msg">updating every 5 s</small>
<script>
const C={normal:'#16a34a',warning:'#eab308',danger:'#dc2626',error:'#3b82f6'};
let touched=false;
['w','d','b'].forEach(i=>document.getElementById(i).oninput=()=>touched=true);
async function tick(){
 try{
  const r=await fetch('/api/status');const j=await r.json();
  document.getElementById('t').textContent=j.valid?j.temperature_c.toFixed(1):'--';
  document.getElementById('h').textContent=j.valid?j.humidity_percent.toFixed(0):'--';
  const s=document.getElementById('st');
  s.textContent=j.status.toUpperCase();s.style.background=C[j.status]||'#555';
  if(!touched){w.value=j.warning;d.value=j.danger;b.value=j.brightness;}
 }catch(e){document.getElementById('st').textContent='OFFLINE';}
}
async function cfg(e){
 e.preventDefault();
 const q=`/api/config?warning=${w.value}&danger=${d.value}&brightness=${b.value}`;
 const r=await fetch(q);const j=await r.json();
 document.getElementById('msg').textContent=j.error?('error: '+j.error):'saved';
 touched=false;
}
tick();setInterval(tick,5000);
</script></body></html>)HTMLPAGE";
        httpd_resp_set_type(req, "text/html");
        return httpd_resp_send(req, kPage, HTTPD_RESP_USE_STRLEN);
    }

    static esp_err_t HandleApiStatus(httpd_req_t* req) {
        auto* self = static_cast<TempHumidityMonitor*>(req->user_ctx);
        char buf[192];
        self->FillStatusJson(buf, sizeof(buf));
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_send(req, buf, HTTPD_RESP_USE_STRLEN);
    }

    // Strict integer parse: rejects empty strings and trailing garbage
    // (atoi would silently turn "abc" into 0). Returns false on bad input.
    static bool ParseInt(const char* s, int* out) {
        char* end = nullptr;
        long v = strtol(s, &end, 10);
        if (end == s || *end != '\0' || v < INT_MIN || v > INT_MAX) {
            return false;
        }
        *out = (int)v;
        return true;
    }

    // /api/config?warning=28&danger=32&brightness=60 (all keys optional)
    static esp_err_t HandleApiConfig(httpd_req_t* req) {
        auto* self = static_cast<TempHumidityMonitor*>(req->user_ctx);
        char query[96] = {0};
        char val[16];
        const char* error = nullptr;

        httpd_req_get_url_query_str(req, query, sizeof(query));

        int w = self->warning_c_, d = self->danger_c_;
        bool have_thresholds = false;
        if (httpd_query_key_value(query, "warning", val, sizeof(val)) == ESP_OK) {
            if (!ParseInt(val, &w)) error = "warning: not a number";
            have_thresholds = true;
        }
        if (httpd_query_key_value(query, "danger", val, sizeof(val)) == ESP_OK) {
            if (!ParseInt(val, &d)) error = "danger: not a number";
            have_thresholds = true;
        }
        if (error == nullptr && have_thresholds && !self->SetThresholds(w, d)) {
            error = "warning must be < danger (range -10..80)";
        }
        if (error == nullptr &&
            httpd_query_key_value(query, "brightness", val, sizeof(val)) == ESP_OK) {
            int b;
            if (!ParseInt(val, &b) || b < 0 || b > 100) {
                error = "brightness: must be 0-100";
            } else {
                self->SetBrightnessPct(b);
            }
        }

        char buf[224];
        if (error) {
            snprintf(buf, sizeof(buf), "{\"error\": \"%s\"}", error);
        } else {
            self->FillStatusJson(buf, sizeof(buf));
        }
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_send(req, buf, HTTPD_RESP_USE_STRLEN);
    }

    void StartWebServer() {
        if (httpd_ != nullptr) {
            return;
        }
        httpd_config_t config = HTTPD_DEFAULT_CONFIG();
        config.server_port = 80;
        config.max_uri_handlers = 4;
        config.stack_size = 6144;
        config.lru_purge_enable = true;
        if (httpd_start(&httpd_, &config) != ESP_OK) {
            if (!start_warned_) {
                ESP_LOGW("EnvMonitor", "web dashboard: httpd_start failed (will retry)");
                start_warned_ = true;
            }
            httpd_ = nullptr;
            return;
        }
        const httpd_uri_t routes[] = {
            { "/",           HTTP_GET, &TempHumidityMonitor::HandleIndex,     this },
            { "/api/status", HTTP_GET, &TempHumidityMonitor::HandleApiStatus, this },
            { "/api/config", HTTP_GET, &TempHumidityMonitor::HandleApiConfig, this },
        };
        for (auto& r : routes) {
            httpd_register_uri_handler(httpd_, &r);
        }
        ESP_LOGI("EnvMonitor", "web dashboard started on port 80");
    }

    // ----------------------- MCP tools --------------------------------------
    void RegisterTools() {
        auto& mcp_server = McpServer::GetInstance();

        mcp_server.AddTool("self.sensor.get_status",
            "Get the current temperature (Celsius), humidity (percent) and "
            "status (normal/warning/danger/error) from the environment sensor.",
            PropertyList(), [this](const PropertyList&) -> ReturnValue {
                char buf[192];
                FillStatusJson(buf, sizeof(buf));
                return std::string(buf);
            });

        mcp_server.AddTool("self.sensor.get_thresholds",
            "Get the temperature thresholds (Celsius) used for the status LED. "
            "temp >= danger is red, >= warning is yellow, otherwise green.",
            PropertyList(), [this](const PropertyList&) -> ReturnValue {
                char buf[64];
                snprintf(buf, sizeof(buf),
                    "{\"warning\": %d, \"danger\": %d}", warning_c_, danger_c_);
                return std::string(buf);
            });

        mcp_server.AddTool("self.sensor.set_thresholds",
            "Set the temperature thresholds in Celsius. "
            "warning must be less than danger.",
            PropertyList({
                Property("warning", kPropertyTypeInteger, -10, 80),
                Property("danger",  kPropertyTypeInteger, -10, 80)
            }), [this](const PropertyList& p) -> ReturnValue {
                if (!SetThresholds(p["warning"].value<int>(),
                                   p["danger"].value<int>())) {
                    return std::string("{\"error\": \"warning must be < danger\"}");
                }
                return true;
            });

        mcp_server.AddTool("self.sensor.set_brightness",
            "Set the status LED brightness (0-100 percent).",
            PropertyList({
                Property("brightness", kPropertyTypeInteger, 0, 100)
            }), [this](const PropertyList& p) -> ReturnValue {
                SetBrightnessPct(p["brightness"].value<int>());
                return true;
            });

        mcp_server.AddTool("self.sensor.get_dashboard_url",
            "Get the URL of the web dashboard that shows live temperature, "
            "humidity and status. Open it in a browser on the same WiFi.",
            PropertyList(), [this](const PropertyList&) -> ReturnValue {
                char url[48];
                if (!GetDashboardUrl(url, sizeof(url))) {
                    return std::string("{\"error\": \"wifi not connected yet\"}");
                }
                return std::string("{\"url\": \"") + url + "\"}";
            });

        mcp_server.AddTool("self.sensor.show_dashboard",
            "Show the environment status bar on the screen (status dot + "
            "temperature / humidity / status text).",
            PropertyList(), [this](const PropertyList&) -> ReturnValue {
                auto display = Board::GetInstance().GetDisplay();
                if (display == nullptr) {
                    return false;
                }
                DisplayLockGuard lock(display);
                auto_show_dashboard_ = true;
                EnsureDashboard();
                if (panel_ == nullptr) {
                    return false;
                }
                lv_obj_clear_flag(panel_, LV_OBJ_FLAG_HIDDEN);
                RefreshDashboard();
                return true;
            });

        mcp_server.AddTool("self.sensor.hide_dashboard",
            "Hide the environment status bar.",
            PropertyList(), [this](const PropertyList&) -> ReturnValue {
                auto display = Board::GetInstance().GetDisplay();
                if (display == nullptr) {
                    return false;
                }
                DisplayLockGuard lock(display);
                auto_show_dashboard_ = false;
                if (panel_ != nullptr) {
                    lv_obj_add_flag(panel_, LV_OBJ_FLAG_HIDDEN);
                }
                return true;
            });
    }
};

#endif  // _TEMP_HUMIDITY_MONITOR_H_

