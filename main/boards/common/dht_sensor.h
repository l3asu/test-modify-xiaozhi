#ifndef _DHT_SENSOR_H_
#define _DHT_SENSOR_H_

// ---------------------------------------------------------------------------
// DhtSensor - single-bus DHT11 / DHT22 (AM2302) temperature & humidity reader.
//
// Header-only, self-contained. No external component needed: it bit-bangs the
// 1-wire DHT protocol on a plain GPIO and decodes the 40-bit frame.
//
//   DhtSensor sensor(GPIO_NUM_21, DhtSensor::DHT22);
//   float t, h;
//   if (sensor.Read(&t, &h)) { ... }   // t in degC, h in %RH
//
// Wiring (DHT22 / AM2302, 3 usable pins):
//   VCC  -> 3.3V
//   DATA -> the GPIO you pass in (add a 4.7k-10k pull-up from DATA to 3.3V;
//           an internal pull-up is also enabled, but an external one is more
//           reliable, especially with longer wires)
//   GND  -> GND
//
// Note: a read takes ~5 ms and samples the bus inside a short critical section
// (interrupts off) for accurate timing. Read at most every couple of seconds.
// ---------------------------------------------------------------------------

#include <driver/gpio.h>
#include <esp_timer.h>
#include <esp_rom_sys.h>      // esp_rom_delay_us
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <esp_log.h>

class DhtSensor {
public:
    enum Type { DHT11, DHT22 };

    explicit DhtSensor(gpio_num_t pin, Type type = DHT22)
        : pin_(pin), type_(type) {
        gpio_config_t cfg = {};
        cfg.pin_bit_mask = (1ULL << pin_);
        cfg.mode = GPIO_MODE_INPUT_OUTPUT_OD;   // open-drain, bidirectional
        cfg.pull_up_en = GPIO_PULLUP_ENABLE;
        cfg.pull_down_en = GPIO_PULLDOWN_DISABLE;
        cfg.intr_type = GPIO_INTR_DISABLE;
        gpio_config(&cfg);
        gpio_set_level(pin_, 1);                // idle high
    }

    // Reads the sensor. Returns true and fills *temperature_c / *humidity on
    // success (valid checksum). Retries a few times on transient failures.
    bool Read(float* temperature_c, float* humidity) {
        for (int attempt = 0; attempt < 3; attempt++) {
            if (ReadOnce(temperature_c, humidity)) {
                return true;
            }
            vTaskDelay(pdMS_TO_TICKS(50));
        }
        return false;
    }

private:
    gpio_num_t pin_;
    Type type_;
    portMUX_TYPE mux_ = portMUX_INITIALIZER_UNLOCKED;

    // Busy-wait until the pin reaches `level`. Returns elapsed microseconds, or
    // -1 if `timeout_us` elapsed first.
    inline int32_t WaitLevel(int level, int32_t timeout_us) {
        int64_t start = esp_timer_get_time();
        while (gpio_get_level(pin_) != level) {
            if (esp_timer_get_time() - start > timeout_us) {
                return -1;
            }
        }
        return (int32_t)(esp_timer_get_time() - start);
    }

    bool ReadOnce(float* temperature_c, float* humidity) {
        uint8_t data[5] = {0, 0, 0, 0, 0};

        // --- Start signal (interrupts on; this part is not timing-critical) ---
        gpio_set_level(pin_, 1);
        esp_rom_delay_us(40);
        gpio_set_level(pin_, 0);                         // MCU pulls bus low
        esp_rom_delay_us(type_ == DHT11 ? 18000 : 2000); // >=18ms / >=1ms (2ms for clone margin)
        gpio_set_level(pin_, 1);                         // release the bus
        esp_rom_delay_us(30);

        // --- Sample response + 40 data bits (interrupts off) ---
        bool ok = true;
        taskENTER_CRITICAL(&mux_);
        do {
            // Sensor response: pulls low ~80us, then high ~80us.
            if (WaitLevel(0, 200) < 0) { ok = false; break; }  // bus goes low
            if (WaitLevel(1, 200) < 0) { ok = false; break; }  // 80us low done
            if (WaitLevel(0, 200) < 0) { ok = false; break; }  // 80us high done

            // 40 bits: each starts with ~50us low, then a high pulse whose
            // length encodes the bit (~26us = 0, ~70us = 1).
            for (int i = 0; i < 40; i++) {
                if (WaitLevel(1, 200) < 0) { ok = false; break; }  // 50us low done
                int64_t t0 = esp_timer_get_time();
                if (WaitLevel(0, 200) < 0) { ok = false; break; }  // measure high
                int32_t high_us = (int32_t)(esp_timer_get_time() - t0);
                data[i / 8] <<= 1;
                if (high_us > 50) {
                    data[i / 8] |= 1;
                }
            }
        } while (false);
        taskEXIT_CRITICAL(&mux_);

        gpio_set_level(pin_, 1);   // leave bus idle high

        if (!ok) {
            return false;
        }

        // --- Checksum ---
        uint8_t sum = data[0] + data[1] + data[2] + data[3];
        if (sum != data[4]) {
            return false;
        }

        // Reject the all-zero frame: 0+0+0+0 "passes" the checksum, but a real
        // sensor never reports exactly 0.0C AND 0.0%RH. This happens when PWM
        // or other noise couples into a floating DATA line and every pulse
        // decodes as a 0-bit.
        if (data[0] == 0 && data[1] == 0 && data[2] == 0 && data[3] == 0) {
            return false;
        }

        // --- Decode ---
        float t, h;
        if (type_ == DHT22) {
            h = ((data[0] << 8) | data[1]) * 0.1f;
            int16_t raw = ((data[2] & 0x7F) << 8) | data[3];
            t = raw * 0.1f;
            if (data[2] & 0x80) {
                t = -t;
            }
        } else {  // DHT11 (newer units carry 0.1 resolution in [1] and [3])
            h = (float)data[0] + data[1] * 0.1f;
            t = (float)data[2] + (data[3] & 0x7F) * 0.1f;
            if (data[3] & 0x80) {
                t = -t;
            }
        }

        // Sanity bounds (rejects the occasional decode glitch that still
        // happens to pass checksum).
        if (h < 0.0f || h > 100.0f || t < -40.0f || t > 85.0f) {
            return false;
        }

        if (temperature_c) *temperature_c = t;
        if (humidity) *humidity = h;
        return true;
    }
};

#endif  // _DHT_SENSOR_H_
