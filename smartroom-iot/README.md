# SmartRoom – Giám sát môi trường và điều khiển quạt thông minh

Bài tập lớn môn Phát triển Ứng dụng Internet of Things (CO3037) – nền tảng CoreIOT, mạch YoloUNO (ESP32-S3).

Hệ thống đo nhiệt độ, độ ẩm phòng bằng DHT20, tự bật quạt khi vượt ngưỡng, phát hiện bất thường bằng AI trên IoT Gateway, giám sát và điều khiển cục bộ hoặc từ xa qua CoreIOT.

![Kiến trúc hệ thống](docs/img/architecture.png)

## Thành phần

| Thành phần | Thư mục | Chức năng |
|---|---|---|
| Node (YoloUNO) | `firmware/` | Đọc DHT20 (I2C), điều khiển quạt auto/manual, webserver cục bộ, MQTT/RPC với CoreIOT, cập nhật OTA |
| IoT Gateway (PC, Python) | `gateway/` | Thu thập dữ liệu node qua HTTP, tổng hợp và gửi CoreIOT, nhận RPC phân phối xuống node, AI Isolation Forest phát hiện bất thường, giao diện web local, nhật ký sự kiện SQLite |
| CoreIOT | `coreiot/` | Dashboard, RuleChain, notification, OTA (tệp export) |

## Chạy node (firmware)

Yêu cầu: VS Code + PlatformIO, cáp USB truyền dữ liệu.

```
cd firmware
copy include\config.example.h include\config.h
```

Điền `WIFI_SSID`, `WIFI_PASSWORD` (Wi-Fi 2.4 GHz) và `COREIOT_TOKEN` (access token của thiết bị `SmartRoom-Node-1`) trong `include/config.h`, rồi nạp:

```
pio run -e esp32s3 -t upload
pio device monitor
```

Đặt `SIMULATE_SENSOR 1` trong `config.h` nếu chưa gắn DHT20 (dữ liệu giả). Node luôn phát Wi-Fi dự phòng `SmartRoom-node1`; vào `http://192.168.4.1` khi mất mạng.

API của node: `GET /api/status`, `POST /api/cmd` với `{"method":"setFan|setMode|setThreshold|simHeat","params":...}`.

## Chạy IoT Gateway

Yêu cầu: Python 3.9 trở lên, cùng mạng Wi-Fi với node.

```
cd gateway
pip install -r requirements.txt
copy config.example.yaml config.yaml
python main.py
```

Điền IP của node (`nodes[].url`) và access token của thiết bị `SmartRoom-Gateway` (`coreiot.access_token`) trong `config.yaml`. Giao diện: http://localhost:8080.

Thử Gateway khi chưa có mạch: chạy `python tools/mock_node.py --port 5001` và đặt `url: http://127.0.0.1:5001`, `coreiot.enabled: false`.

## Giao tiếp

- Node ↔ CoreIOT: MQTT (`v1/devices/me/telemetry`, RPC `v1/devices/me/rpc/request/+`, thuộc tính chia sẻ cho OTA).
- Node ↔ Gateway: HTTP/JSON trong LAN.
- Gateway ↔ CoreIOT: MQTT, telemetry tổng hợp và kết quả AI (`avg_temp`, `node1_score`, `anomaly`, ...), nhận RPC.

## Bảo mật

`firmware/include/config.h` và `gateway/config.yaml` chứa token, mật khẩu Wi-Fi và đã bị `.gitignore` loại. Không đưa hai tệp này lên GitHub.
