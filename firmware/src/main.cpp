/*
 * SmartRoom Node - YoloUNO (ESP32-S3)
 *  - Đọc DHT20 (I2C) -> nhiệt độ, độ ẩm
 *  - Điều khiển quạt: auto (ngưỡng + trễ) / manual
 *  - T07: Webserver tự hiện thực (http://<ip>/) + REST API /api/status, /api/cmd
 *  - T11/T12/T13: gửi telemetry, nhận RPC từ CoreIOT (MQTT)
 *  - T14: cập nhật firmware OTA từ CoreIOT (shared attributes fw_title/fw_version + HTTP download)
 */
#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include <PubSubClient.h>
#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <Update.h>
#include <Wire.h>
#include "config.h"

// ------------------------------------------------------------------ trạng thái
static float gTemp = 25.0f, gHum = 50.0f;
static bool  gSensorOk = false;
static bool  gFan = false;
static bool  gAuto = true;
static float gThreshold = DEFAULT_THRESHOLD;
static float gSimOffset = 0.0f;           // dùng để giả lập "nóng" khi demo

static WiFiClient   netClient;
static PubSubClient mqtt(netClient);
static WebServer    server(80);

static unsigned long tSample = 0, tTelemetry = 0, tMqttTry = 0;

// OTA
static String gFwTitle = "", gFwVersion = "";
static bool   gOtaPending = false;

// ------------------------------------------------------------------ tiện ích
static bool toBool(JsonVariantConst v) {
  if (v.is<bool>()) return v.as<bool>();
  if (v.is<int>())  return v.as<int>() != 0;
  String s = v.as<String>(); s.toLowerCase();
  return s == "true" || s == "on" || s == "1";
}

static void setLed(uint8_t r, uint8_t g, uint8_t b) { neopixelWrite(RGB_PIN, r, g, b); }

static void applyFan() {
  digitalWrite(FAN_PIN, gFan ? HIGH : LOW);
  if (WiFi.status() != WL_CONNECTED) setLed(0, 0, 40);      // xanh dương: chưa có Wi-Fi
  else if (gFan) setLed(60, 0, 0);                           // đỏ: quạt bật
  else setLed(0, 40, 0);                                     // xanh lá: bình thường
}

// ------------------------------------------------------------------ DHT20 (I2C 0x38)
static bool readDHT20(float &t, float &h) {
  Wire.beginTransmission(0x38);
  Wire.write(0xAC); Wire.write(0x33); Wire.write(0x00);
  if (Wire.endTransmission() != 0) return false;
  delay(85);
  if (Wire.requestFrom((uint8_t)0x38, (uint8_t)7) != 7) return false;
  uint8_t b[7];
  for (int i = 0; i < 7; i++) b[i] = Wire.read();
  if (b[0] & 0x80) return false;                             // đang bận
  uint32_t rawH = ((uint32_t)b[1] << 12) | ((uint32_t)b[2] << 4) | (b[3] >> 4);
  uint32_t rawT = ((uint32_t)(b[3] & 0x0F) << 16) | ((uint32_t)b[4] << 8) | b[5];
  h = rawH * 100.0f / 1048576.0f;
  t = rawT * 200.0f / 1048576.0f - 50.0f;
  return true;
}

static void sampleSensor() {
  float t, h;
#if SIMULATE_SENSOR
  float s = millis() / 1000.0f;
  t = 29.0f + 0.6f * sinf(s / 30.0f) + random(-15, 15) / 100.0f;
  h = 62.0f + 1.5f * cosf(s / 40.0f) + random(-40, 40) / 100.0f;
  gSensorOk = true;
#else
  gSensorOk = readDHT20(t, h);
  if (!gSensorOk) { Serial.println("[sensor] DHT20 doc loi"); return; }
#endif
  gTemp = t + gSimOffset;
  gHum  = constrain(h - gSimOffset * 0.8f, 0.0f, 100.0f);

  if (gAuto) {                                               // điều khiển có trễ (hysteresis)
    if (!gFan && gTemp > gThreshold) gFan = true;
    else if (gFan && gTemp < gThreshold - HYSTERESIS) gFan = false;
  }
  applyFan();
  Serial.printf("[sample] T=%.2fC H=%.1f%% fan=%d mode=%s thr=%.1f\n",
                gTemp, gHum, gFan, gAuto ? "auto" : "manual", gThreshold);
}

// ------------------------------------------------------------------ MQTT publish
static void publishTelemetry() {
  if (!mqtt.connected()) return;
  JsonDocument d;
  d["temperature"] = round(gTemp * 100) / 100.0;
  d["humidity"]    = round(gHum * 10) / 10.0;
  d["fan"]         = gFan ? 1 : 0;
  d["threshold"]   = gThreshold;
  d["rssi"]        = WiFi.RSSI();
  String s; serializeJson(d, s);
  mqtt.publish("v1/devices/me/telemetry", s.c_str());
}

static void publishAttributes() {
  if (!mqtt.connected()) return;
  JsonDocument d;
  d["node"] = NODE_ID;
  d["ip"]   = WiFi.localIP().toString();
  d["mode"] = gAuto ? "auto" : "manual";
  d["fanState"] = gFan;
  String s; serializeJson(d, s);
  mqtt.publish("v1/devices/me/attributes", s.c_str());
}

static void sendFwState(const char *state, const char *err = nullptr) {
  if (!mqtt.connected()) return;
  JsonDocument d;
  d["current_fw_title"]   = FW_TITLE;
  d["current_fw_version"] = FW_VERSION;
  d["fw_state"]           = state;
  if (err) d["fw_error"] = err;
  String s; serializeJson(d, s);
  mqtt.publish("v1/devices/me/telemetry", s.c_str());
  mqtt.loop();
  Serial.printf("[ota] fw_state=%s\n", state);
}

// ------------------------------------------------------------------ xử lý lệnh (dùng chung cho RPC + HTTP)
static bool handleCommand(const String &method, JsonVariantConst params) {
  if (method == "setFan")            { gAuto = false; gFan = toBool(params); }
  else if (method == "setMode")      { gAuto = (params.as<String>() == "auto"); }
  else if (method == "setThreshold") { gThreshold = params.as<float>(); }
  else if (method == "simHeat")      { gSimOffset = params.as<float>(); }
  else if (method == "getValue" || method == "getFan") { /* chỉ trả về trạng thái */ }
  else return false;
  applyFan();
  publishTelemetry();
  publishAttributes();
  Serial.printf("[cmd] %s ok\n", method.c_str());
  return true;
}

// ------------------------------------------------------------------ OTA (T14)
static void checkFirmware(JsonObjectConst o) {
  if (o["fw_title"].is<const char *>())   gFwTitle = o["fw_title"].as<String>();
  if (o["fw_version"].is<const char *>()) gFwVersion = o["fw_version"].as<String>();
  if (gFwTitle.length() && gFwVersion.length() && gFwVersion != FW_VERSION) {
    Serial.printf("[ota] co ban moi: %s %s (dang chay %s)\n", gFwTitle.c_str(), gFwVersion.c_str(), FW_VERSION);
    gOtaPending = true;                                      // thực thi trong loop(), không chặn callback MQTT
  }
}

static void doOta() {
  gOtaPending = false;
  sendFwState("DOWNLOADING");
  String url = String("https://") + COREIOT_HOST + "/api/v1/" + COREIOT_TOKEN +
               "/firmware?title=" + gFwTitle + "&version=" + gFwVersion;
  WiFiClientSecure sc;
  sc.setInsecure();
  HTTPClient http;
  http.setTimeout(30000);
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  if (!http.begin(sc, url)) { sendFwState("FAILED", "http begin"); return; }
  int code = http.GET();
  if (code != 200) {
    Serial.printf("[ota] HTTP %d\n", code);
    sendFwState("FAILED", "http status");
    http.end(); return;
  }
  int len = http.getSize();
  if (!Update.begin(len > 0 ? (size_t)len : UPDATE_SIZE_UNKNOWN)) {
    sendFwState("FAILED", "not enough space");
    http.end(); return;
  }
  sendFwState("UPDATING");
  size_t written = Update.writeStream(*http.getStreamPtr());
  http.end();
  if (Update.end(true) && Update.isFinished() && (len <= 0 || written == (size_t)len)) {
    Serial.printf("[ota] ghi %u byte OK -> khoi dong lai\n", (unsigned)written);
    // sau khi khởi động lại, setup()/onConnect() sẽ báo current_fw_version mới + fw_state=UPDATED
    delay(500);
    ESP.restart();
  } else {
    Serial.printf("[ota] loi: %s\n", Update.errorString());
    sendFwState("FAILED", "write/verify");
  }
}

// ------------------------------------------------------------------ MQTT callback
static void onMqtt(char *topic, byte *payload, unsigned int len) {
  String t(topic);
  JsonDocument doc;
  if (deserializeJson(doc, (const char *)payload, len)) return;

  if (t.startsWith("v1/devices/me/rpc/request/")) {
    String id = t.substring(String("v1/devices/me/rpc/request/").length());
    String method = doc["method"].as<String>();
    bool ok = handleCommand(method, doc["params"]);
    JsonDocument r;
    r["ok"] = ok; r["fan"] = gFan; r["mode"] = gAuto ? "auto" : "manual"; r["threshold"] = gThreshold;
    String s; serializeJson(r, s);
    mqtt.publish(("v1/devices/me/rpc/response/" + id).c_str(), s.c_str());
  } else if (t.startsWith("v1/devices/me/attributes")) {
    JsonObjectConst o = doc["shared"].is<JsonObjectConst>() ? doc["shared"].as<JsonObjectConst>()
                                                              : doc.as<JsonObjectConst>();
    checkFirmware(o);
  }
}

static void mqttConnect() {
  if (WiFi.status() != WL_CONNECTED || mqtt.connected()) return;
  if (millis() - tMqttTry < 5000) return;
  tMqttTry = millis();
  Serial.print("[mqtt] ket noi CoreIOT... ");
  String cid = String("smartroom-") + NODE_ID;
  if (mqtt.connect(cid.c_str(), COREIOT_TOKEN, nullptr)) {
    Serial.println("OK");
    mqtt.subscribe("v1/devices/me/rpc/request/+");
    mqtt.subscribe("v1/devices/me/attributes");
    mqtt.subscribe("v1/devices/me/attributes/response/+");
    mqtt.publish("v1/devices/me/attributes/request/1",
                 "{\"sharedKeys\":\"fw_title,fw_version,fw_size,fw_checksum,fw_checksum_algorithm\"}");
    publishAttributes();
    sendFwState("UPDATED");                                   // báo phiên bản đang chạy
  } else {
    Serial.printf("loi rc=%d\n", mqtt.state());
  }
}

// ------------------------------------------------------------------ Web server (T07)
static const char INDEX_HTML[] PROGMEM = R"HTML(<!doctype html><html lang="vi"><head>
<meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1"><title>SmartRoom Node</title>
<style>
body{font-family:system-ui,Arial,sans-serif;margin:0;background:#f4f6f9;color:#1d2733}
header{background:#2563eb;color:#fff;padding:14px 18px;font-weight:700}
main{max-width:520px;margin:auto;padding:16px}
.card{background:#fff;border-radius:12px;padding:16px;margin-bottom:14px;box-shadow:0 1px 3px rgba(0,0,0,.12)}
.v{font-size:40px;font-weight:700}.u{color:#6b7785}.row{display:flex;gap:18px;flex-wrap:wrap}
button{padding:10px 16px;border:0;border-radius:8px;background:#2563eb;color:#fff;font-size:15px;margin:4px 4px 0 0}
button.g{background:#6b7785}button.r{background:#d64545}input{padding:9px;width:80px;border:1px solid #ccd;border-radius:8px}
.on{color:#d64545}.off{color:#1b9e5a}
</style></head><body>
<header>SmartRoom Node &ndash; <span id="id">...</span></header>
<main>
<div class="card"><div class="row">
<div><div class="u">Nhiệt độ</div><span class="v" id="t">--</span><span class="u"> °C</span></div>
<div><div class="u">Độ ẩm</div><span class="v" id="h">--</span><span class="u"> %</span></div>
<div><div class="u">Quạt</div><span class="v" id="f">--</span></div></div>
<p class="u">Chế độ: <b id="m">--</b> · Ngưỡng: <b id="th">--</b> °C · fw <span id="fw">--</span> · RSSI <span id="rs">--</span> dBm</p></div>
<div class="card"><b>Điều khiển cục bộ</b><br>
<button onclick="c('setFan',true)">Bật quạt</button><button class="g" onclick="c('setFan',false)">Tắt quạt</button>
<button class="g" onclick="c('setMode','auto')">Auto</button><br><br>
Ngưỡng <input id="n" type="number" step="0.5" value="32"> <button onclick="c('setThreshold',parseFloat(n.value))">Đặt</button><br>
<button class="r" onclick="c('simHeat',8)">Giả lập nóng +8°C</button><button class="g" onclick="c('simHeat',0)">Hết giả lập</button></div>
</main>
<script>
const $=i=>document.getElementById(i);
async function c(m,p){await fetch('/api/cmd',{method:'POST',headers:{'Content-Type':'application/json'},body:JSON.stringify({method:m,params:p})});r();}
async function r(){try{const s=await(await fetch('/api/status')).json();
$('id').textContent=s.node;$('t').textContent=s.temp.toFixed(1);$('h').textContent=s.hum.toFixed(1);
$('f').textContent=s.fan?'BẬT':'TẮT';$('f').className='v '+(s.fan?'on':'off');$('m').textContent=s.mode;
$('th').textContent=s.threshold;$('fw').textContent=s.fw;$('rs').textContent=s.rssi;}catch(e){}}
r();setInterval(r,2000);
</script></body></html>)HTML";

static void statusJson(String &out) {
  JsonDocument d;
  d["node"] = NODE_ID;  d["temp"] = round(gTemp * 100) / 100.0;  d["hum"] = round(gHum * 10) / 10.0;
  d["fan"] = gFan;      d["mode"] = gAuto ? "auto" : "manual";   d["threshold"] = gThreshold;
  d["fw"] = FW_VERSION; d["rssi"] = WiFi.RSSI();                 d["sensor_ok"] = gSensorOk;
  d["uptime"] = millis() / 1000; d["sim"] = gSimOffset;          d["cloud"] = mqtt.connected();
  serializeJson(d, out);
}

static void setupWeb() {
  server.on("/", HTTP_GET, []() { server.send_P(200, "text/html; charset=utf-8", INDEX_HTML); });
  server.on("/api/status", HTTP_GET, []() {
    String s; statusJson(s); server.send(200, "application/json", s);
  });
  server.on("/api/cmd", HTTP_POST, []() {
    JsonDocument d;
    if (deserializeJson(d, server.arg("plain"))) { server.send(400, "application/json", "{\"ok\":false}"); return; }
    bool ok = handleCommand(d["method"].as<String>(), d["params"]);
    String s; statusJson(s);
    server.send(ok ? 200 : 400, "application/json", s);
  });
  server.begin();
}

// ------------------------------------------------------------------ setup / loop
void setup() {
  Serial.begin(115200);
  delay(500);
  Serial.printf("\n=== SmartRoom Node %s | %s v%s ===\n", NODE_ID, FW_TITLE, FW_VERSION);
  pinMode(FAN_PIN, OUTPUT);
  digitalWrite(FAN_PIN, LOW);
  Wire.begin(I2C_SDA_PIN, I2C_SCL_PIN);
  Serial.printf("[i2c] SDA=%d SCL=%d - quet thiet bi...\n", I2C_SDA_PIN, I2C_SCL_PIN);
  int found = 0;
  for (uint8_t a = 1; a < 127; a++) {
    Wire.beginTransmission(a);
    if (Wire.endTransmission() == 0) { Serial.printf("[i2c] tim thay thiet bi 0x%02X%s\n", a, a == 0x38 ? " (DHT20)" : ""); found++; }
  }
  if (!found) Serial.println("[i2c] KHONG thay thiet bi nao -> kiem tra day cam / chan SDA SCL");
  setLed(0, 0, 40);

  WiFi.mode(WIFI_AP_STA);                                    // AP dự phòng: vẫn vào được webserver khi mất Wi-Fi
  WiFi.softAP((String("SmartRoom-") + NODE_ID).c_str(), "12345678");
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  Serial.print("[wifi] ket noi");
  for (int i = 0; i < 40 && WiFi.status() != WL_CONNECTED; i++) { delay(500); Serial.print("."); }
  if (WiFi.status() != WL_CONNECTED) {
    Serial.printf("\n[wifi] status=%d (1=khong thay SSID, 4=sai mat khau/bi tu choi, 6=bi ngat)\n", WiFi.status());
    int n = WiFi.scanNetworks();
    Serial.printf("[wifi] mach quet thay %d mang:\n", n);
    for (int i = 0; i < n; i++) Serial.printf("   %-32s kenh %d  %d dBm\n", WiFi.SSID(i).c_str(), WiFi.channel(i), WiFi.RSSI(i));
  }
  Serial.printf("\n[wifi] %s IP=%s | AP IP=%s\n",
                WiFi.status() == WL_CONNECTED ? "OK" : "CHUA KET NOI",
                WiFi.localIP().toString().c_str(), WiFi.softAPIP().toString().c_str());

  mqtt.setServer(COREIOT_HOST, COREIOT_PORT);
  mqtt.setCallback(onMqtt);
  mqtt.setBufferSize(1024);
  mqtt.setKeepAlive(30);
  setupWeb();
  sampleSensor();
  applyFan();
}

void loop() {
  server.handleClient();
  mqttConnect();
  mqtt.loop();

  if (millis() - tSample >= SAMPLE_INTERVAL_MS) { tSample = millis(); sampleSensor(); }
  if (millis() - tTelemetry >= TELEMETRY_INTERVAL_MS) {
    tTelemetry = millis();
    publishTelemetry();
    if (mqtt.connected()) publishAttributes();
  }
  if (gOtaPending) doOta();
}
