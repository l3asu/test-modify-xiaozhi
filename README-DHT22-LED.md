# Xiaozhi AI + Environment Monitor (Freenove ESP32-S3 Display 2.8")

เฟิร์มแวร์ [xiaozhi-esp32](https://github.com/78/xiaozhi-esp32) (fork) เพิ่มความสามารถให้ผู้ช่วย AI ควบคุมฮาร์ดแวร์จริงได้:

- **Environment Monitor** — อ่านอุณหภูมิ/ความชื้นจาก DHT22 แสดงสถานะแบบไฟจราจรผ่านไฟ RGB, แถบสถานะบนหน้าจอ และเว็บแดชบอร์ดบนตัวเครื่อง
- **RGB Lamp** — สั่งเปิด/ปิด/เปลี่ยนสีไฟ LED strip (WS2812) ด้วยเสียงผ่าน AI ได้ทีละดวง
- ถามข้อมูลกับ AI ได้เลย เช่น *"อุณหภูมิเท่าไหร่"*, *"เปิดไฟสีแดง"*, *"ขอลิงก์แดชบอร์ด"*

## ฮาร์ดแวร์ที่ใช้

| อุปกรณ์ | หมายเหตุ |
|---|---|
| Freenove ESP32-S3 Display 2.8" (FNK0104) | จอ IPS 240x320 ทัช, ไมค์+ลำโพง, ES8311 |
| DHT22 / AM2302 | เซ็นเซอร์อุณหภูมิ-ความชื้น |
| โมดูลไฟ RGB แบบ common cathode (เช่น KY-016) | ไฟแสดงสถานะ เขียว/เหลือง/แดง |
| LED strip WS2812 (ตัวเลือกเสริม) | สำหรับฟีเจอร์ RGB Lamp |
| เบรดบอร์ดเล็ก + สาย JST จากพอร์ตขยายของบอร์ด | |

## การต่อสาย

บอร์ดมีพอร์ตขยายด้านหลัง 3 พอร์ต ใช้งานดังนี้

**พอร์ต I2C** (สกรีน `3.3V GND IO15(SCL) IO16(SDA)`) — *ใช้จ่ายไฟเท่านั้น*

| ขาพอร์ต | ต่อกับ |
|---|---|
| 3.3V | ราง + ของเบรดบอร์ด |
| GND | ราง − ของเบรดบอร์ด |
| IO15 / IO16 | **ห้ามต่ออะไรเด็ดขาด** (เป็นบัส I2C ของชิปเสียงและทัชสกรีน) |

**พอร์ต IO** (สกรีน `IO2 IO3 IO14 IO21`)

| ขาพอร์ต | ต่อกับ |
|---|---|
| IO21 | DHT22 ขา DATA |
| IO2 | ไฟ RGB ขา **R** |
| IO3 | ไฟ RGB ขา **G** |
| IO14 | ไฟ RGB ขา **B** |

- DHT22: VCC → 3.3V, GND → GND ถ้าเป็นเซ็นเซอร์เปลือย 4 ขา (ไม่มี PCB) ต้องใส่ตัวต้านทาน pull-up 4.7k–10k ระหว่าง DATA กับ 3.3V ด้วย
- ไฟ RGB ขา − ต่อ GND (ถ้าเป็นแบบ common anode ให้แก้พารามิเตอร์ `common_anode = true` ในโค้ด)
- ⚠️ สาย JST บางเส้นเรียงขาสลับด้าน ให้ไล่สายทีละเส้นจากพอร์ตถึงเบรดบอร์ด

**พอร์ต UART** (ตัวเลือกเสริม สำหรับ LED strip WS2812): +5V → 5V, GND → GND, DIN → TXD (GPIO43) — จะเสีย log ทาง UART แต่ใช้ USB-C แทนได้

ขาทั้งหมดแก้ได้ที่ `main/boards/freenove-esp32s3-display-2.8-lcd/config.h` (`ENV_*`, `RGB_LAMP_*`)

## วิธี Build และ Flash

ต้องมี [ESP-IDF v5.4](https://docs.espressif.com/projects/esp-idf/en/stable/esp32s3/get-started/index.html) ติดตั้งแล้ว

```bash
git clone <repo นี้>
cd xiaozhi-esp32
idf.py set-target esp32s3
idf.py menuconfig   # Xiaozhi Assistant -> Board Type -> Freenove ESP32-S3 Display (2.8 LCD)
idf.py build flash monitor
```

จากนั้นตั้งค่า WiFi ตามขั้นตอนปกติของ xiaozhi (เครื่องจะเปิด AP ให้ตั้งค่าครั้งแรก) แล้วผูกอุปกรณ์กับบัญชีที่ [xiaozhi.me](https://xiaozhi.me)

## การใช้งาน Environment Monitor

อ่านเซ็นเซอร์ทุก 5 วินาที แล้วแสดงสถานะตามอุณหภูมิ:

| อุณหภูมิ | สถานะ | สีไฟ |
|---|---|---|
| ต่ำกว่า 28°C | NORMAL | เขียว |
| 28–32°C | WARNING | เหลือง |
| ≥ 32°C | DANGER | แดง |
| อ่านเซ็นเซอร์ไม่ได้ | ERROR | น้ำเงินหรี่ |

**เว็บแดชบอร์ด** — เปิดเบราว์เซอร์ใน WiFi วงเดียวกันไปที่ `http://<ไอพีของเครื่อง>/` จะเห็นอุณหภูมิ ความชื้น สถานะสี อัปเดตทุก 5 วินาที และปรับเกณฑ์อุณหภูมิ/ความสว่างไฟได้จากหน้าเว็บเลย (ถาม AI ว่า *"ขอลิงก์แดชบอร์ด"* หรือดูไอพีจาก serial log บรรทัด `EnvMonitor: web dashboard:`)

**สั่งงานผ่าน AI** (MCP tools):

| เครื่องมือ | ใช้ทำอะไร |
|---|---|
| `self.sensor.get_status` | อ่านอุณหภูมิ ความชื้น สถานะ |
| `self.sensor.set_thresholds` | เปลี่ยนเกณฑ์ warning/danger (จำค่าถาวร) |
| `self.sensor.set_brightness` | ความสว่างไฟสถานะ 0–100% |
| `self.sensor.get_dashboard_url` | ขอลิงก์เว็บแดชบอร์ด |
| `self.sensor.show_dashboard` / `hide_dashboard` | เปิด/ปิดแถบสถานะบนจอ |
| `self.lamp.*` | ควบคุม LED strip (เปิด/ปิด/สี/รายดวง) |

## แก้ปัญหา (Troubleshooting)

- **จอขึ้น "sensor: no data" / ไฟติดสีน้ำเงิน** — เซ็นเซอร์ไม่ตอบ เฟิร์มแวร์จะสแกนหาขา DATA บนพอร์ตให้อัตโนมัติหลังอ่านพลาด 3 ครั้ง (ดู serial log บรรทัด `DHT FOUND on GPIOxx`) ถ้ายังไม่เจอให้เช็คไฟเลี้ยง 3.3V, GND, pull-up และห้ามต่อ DATA เข้าขา IO15/IO16
- **ขึ้น 0.0 C 0 %** — สัญญาณรบกวน เฟิร์มแวร์เวอร์ชันนี้กรองทิ้งแล้ว ถ้าเจอแปลว่าใช้โค้ดเก่า ให้ build ใหม่
- **เว็บแดชบอร์ดเข้าไม่ได้** — เครื่องต้องต่อ WiFi แล้ว (โหมดตั้งค่า AP จะใช้พอร์ต 80 อยู่ แดชบอร์ดจะเปิดเองเมื่อต่อ WiFi ปกติ)
- **เบรดบอร์ดเล็กหลวมง่าย** — กดขาเซ็นเซอร์/สายให้แน่น หรือย้ายแถว

## โครงสร้างโค้ดที่เพิ่มจากต้นฉบับ

- `main/boards/common/dht_sensor.h` — ไดรเวอร์ DHT11/DHT22 (bit-bang, ไม่ต้องลง component เพิ่ม)
- `main/boards/common/temp_humidity_monitor.h` — ตัวมอนิเตอร์ + ไฟ RGB + เว็บแดชบอร์ด + MCP tools (header-only ไม่ต้องแก้ CMake)
- `main/boards/common/rgb_lamp_controller.h` — ตัวควบคุม LED strip WS2812
- `main/boards/freenove-esp32s3-display-2.8-lcd/` — กำหนดขาและเรียกใช้คอมโพเนนต์
- รายละเอียดเพิ่มเติม: `main/boards/common/TEMP_MONITOR_GUIDE.md`, `RGB_LAMP_GUIDE.md`

อยากใช้กับบอร์ดอื่น: เพิ่ม `#include "temp_humidity_monitor.h"` แล้วสร้าง `static TempHumidityMonitor env_monitor(ขาDHT, ขาR, ขาG, ขาB, DhtSensor::DHT22);` ใน `InitializeTools()` ของบอร์ดนั้น เลือกขาที่ว่างจริงบนบอร์ด

## เครดิต

- ต้นฉบับ: [78/xiaozhi-esp32](https://github.com/78/xiaozhi-esp32)
- บอร์ด: [Freenove FNK0104](https://store.freenove.com/products/fnk0104)
