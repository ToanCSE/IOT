// Copy file này thành include/config.h rồi điền thông tin. KHÔNG commit config.h (chứa token, mật khẩu Wi-Fi).
#pragma once

// ---- Wi-Fi ----
#define WIFI_SSID        "TEN_WIFI"
#define WIFI_PASSWORD    "MAT_KHAU_WIFI"

// ---- CoreIOT (thiết bị "SmartRoom-Node-1") ----
#define COREIOT_HOST     "app.coreiot.io"
#define COREIOT_PORT     1883
#define COREIOT_TOKEN    "NODE_DEVICE_ACCESS_TOKEN"

// ---- Định danh node / firmware (OTA so sánh FW_TITLE + FW_VERSION) ----
#define NODE_ID          "node1"
#define FW_TITLE         "smartroom-node"
#define FW_VERSION       "1.0.0"          // Demo OTA: đổi thành 1.1.0, build lại, upload file .bin lên CoreIOT

// ---- Chân phần cứng (YoloUNO) - kiểm tra lại theo sơ đồ chân board của bạn ----
#define I2C_SDA_PIN      11               // Grove I2C: DHT20
#define I2C_SCL_PIN      12
#define FAN_PIN          6                // Relay/quạt (D3 trên YoloUNO). Không có quạt: bỏ trống cũng chạy.
#define RGB_PIN          48               // LED RGB onboard (báo trạng thái)

// ---- Cảm biến ----
#define SIMULATE_SENSOR  0                // 1 = sinh dữ liệu giả (khi chưa có DHT20); 0 = đọc DHT20 thật
#define SAMPLE_INTERVAL_MS     2000
#define TELEMETRY_INTERVAL_MS  5000

// ---- Điều khiển quạt mặc định ----
#define DEFAULT_THRESHOLD      32.0f      // °C - quạt bật khi vượt ngưỡng (chế độ auto)
#define HYSTERESIS             1.5f       // quạt tắt khi nhiệt < ngưỡng - HYSTERESIS
