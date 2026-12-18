#!/usr/bin/env python3
"""
SmartRoom IoT Gateway (chạy trên PC / Raspberry Pi)
 - T08: tổng hợp dữ liệu các node trong LAN, gửi lên CoreIOT, nhận RPC từ CoreIOT và phân phối xuống node
 - T09: AI trên gateway (Isolation Forest) phát hiện bất thường, gửi kết quả lên CoreIOT
 - T10: giao diện giám sát - điều khiển local (http://<ip>:8080)
 - N06: dashboard tự thiết kế, phát hiện & ghi nhận sự kiện (SQLite + xuất CSV)
"""
import argparse, collections, csv, io, json, logging, os, sqlite3, threading, time
import requests, yaml
from flask import Flask, jsonify, request, Response, send_from_directory

try:
    import numpy as np
    from sklearn.ensemble import IsolationForest
    HAVE_SKLEARN = True
except Exception:  # vẫn chạy được (dùng z-score) nếu thiếu scikit-learn
    HAVE_SKLEARN = False

log = logging.getLogger("gateway")
BASE = os.path.dirname(os.path.abspath(__file__))
LOCK = threading.RLock()


# ----------------------------------------------------------------- Event store (N06)
class EventStore:
    def __init__(self, path):
        self.db = sqlite3.connect(path, check_same_thread=False)
        self.db.execute("""CREATE TABLE IF NOT EXISTS events(
            id INTEGER PRIMARY KEY AUTOINCREMENT, ts REAL, node TEXT,
            type TEXT, message TEXT, value REAL)""")
        self.db.commit()

    def add(self, node, etype, message, value=None):
        with LOCK:
            self.db.execute("INSERT INTO events(ts,node,type,message,value) VALUES(?,?,?,?,?)",
                            (time.time(), node, etype, message, value))
            self.db.commit()
        log.info("EVENT [%s] %s: %s", etype, node, message)

    def list(self, limit=100):
        with LOCK:
            rows = self.db.execute(
                "SELECT id,ts,node,type,message,value FROM events ORDER BY id DESC LIMIT ?",
                (limit,)).fetchall()
        return [dict(id=r[0], ts=r[1], node=r[2], type=r[3], message=r[4], value=r[5]) for r in rows]


# ----------------------------------------------------------------- AI (T09)
class AnomalyDetector:
    """Isolation Forest huấn luyện trực tuyến trên cửa sổ trượt (temp, hum).
    Kết hợp 'guard': chỉ báo bất thường khi độ lệch so với trung bình vượt ngưỡng tối thiểu,
    tránh báo sai khi dữ liệu huấn luyện quá ổn định."""

    def __init__(self, cfg):
        self.min_train = cfg.get("min_train", 40)
        self.window = cfg.get("window", 300)
        self.retrain_every = cfg.get("retrain_every", 60)
        self.contamination = cfg.get("contamination", 0.02)
        self.min_t = cfg.get("min_temp_dev", 1.5)
        self.min_h = cfg.get("min_hum_dev", 6.0)
        self.buf = collections.deque(maxlen=self.window)
        self.model = None
        self.since = 0
        self.last_ms = 0.0

    def _fit(self):
        if HAVE_SKLEARN and len(self.buf) >= self.min_train:
            self.model = IsolationForest(n_estimators=100, contamination=self.contamination,
                                         random_state=42).fit(np.array(self.buf))
        self.since = 0

    def update(self, temp, hum):
        """Trả về (is_anomaly, score 0..1, ready)"""
        t0 = time.perf_counter()
        x = [temp, hum]
        n = len(self.buf)
        if n < self.min_train:
            self.buf.append(x)
            return False, 0.0, False
        arr = list(self.buf)
        mt = sum(a[0] for a in arr) / n
        mh = sum(a[1] for a in arr) / n
        if self.model is None:
            self._fit()
        if self.model is not None:
            s = -float(self.model.decision_function([x])[0])          # càng lớn càng bất thường
            score = max(0.0, min(1.0, 0.5 + s * 2))
            flag = self.model.predict([x])[0] == -1
        else:                                                          # fallback z-score
            sd_t = (sum((a[0] - mt) ** 2 for a in arr) / n) ** 0.5 or 1e-3
            z = abs(temp - mt) / sd_t
            score = max(0.0, min(1.0, z / 6))
            flag = z > 3
        guard = abs(temp - mt) >= self.min_t or abs(hum - mh) >= self.min_h
        anomaly = bool(flag and guard)
        if not anomaly:                                                # chỉ học từ mẫu bình thường
            self.buf.append(x)
            self.since += 1
            if self.since >= self.retrain_every:
                self._fit()
        self.last_ms = (time.perf_counter() - t0) * 1000
        return anomaly, round(score, 3), True


# ----------------------------------------------------------------- Node state
class Node:
    def __init__(self, nid, url, ai_cfg):
        self.id, self.url = nid, url.rstrip("/")
        self.status = {}
        self.online = False
        self.last_seen = 0.0
        self.hist = collections.deque(maxlen=240)
        self.ai = AnomalyDetector(ai_cfg)
        self.anomaly, self.score, self.ai_ready = False, 0.0, False
        self.lat = collections.deque(maxlen=500)   # độ trễ HTTP poll (ms)
        self.fails = 0
        self.prev = {}


class Gateway:
    def __init__(self, cfg):
        self.cfg = cfg
        g = cfg["gateway"]
        self.poll = g.get("poll_interval", 3)
        self.pub = g.get("publish_interval", 5)
        self.events = EventStore(os.path.join(BASE, g.get("db_path", "events.db")))
        self.nodes = {n["id"]: Node(n["id"], n["url"], cfg.get("ai", {})) for n in cfg["nodes"]}
        self.mqtt = None
        self.mqtt_ok = False
        self.running = True

    # ---------- polling nodes (T08)
    def poll_loop(self):
        while self.running:
            for n in self.nodes.values():
                self.poll_node(n)
            time.sleep(self.poll)

    def poll_node(self, n):
        t0 = time.perf_counter()
        try:
            r = requests.get(n.url + "/api/status", timeout=2.5)
            r.raise_for_status()
            st = r.json()
            ms = (time.perf_counter() - t0) * 1000
        except Exception as e:
            n.fails += 1
            if n.online and n.fails >= 3:
                n.online = False
                self.events.add(n.id, "NODE_OFFLINE", f"Mất kết nối node ({e.__class__.__name__})")
            return
        n.fails = 0
        with LOCK:
            n.lat.append(ms)
            n.status = st
            n.last_seen = time.time()
            if not n.online:
                n.online = True
                self.events.add(n.id, "NODE_ONLINE", f"Node trực tuyến, fw {st.get('fw', '?')}")
            temp, hum = float(st.get("temp", 0)), float(st.get("hum", 0))
            if st.get("sensor_ok", True):
                n.anomaly, n.score, n.ai_ready = n.ai.update(temp, hum)
            n.hist.append({"t": time.time(), "temp": temp, "hum": hum,
                           "fan": bool(st.get("fan")), "score": n.score})
            self.detect_events(n, st, temp)

    def detect_events(self, n, st, temp):
        p = n.prev
        fan = bool(st.get("fan"))
        if "fan" in p and p["fan"] != fan:
            self.events.add(n.id, "FAN_ON" if fan else "FAN_OFF",
                            f"Quạt {'BẬT' if fan else 'TẮT'} (mode={st.get('mode')}, T={temp:.1f}°C)", temp)
        over = temp > float(st.get("threshold", 1e9))
        if "over" in p and p["over"] != over:
            self.events.add(n.id, "OVER_THRESHOLD" if over else "BACK_TO_NORMAL",
                            f"Nhiệt độ {temp:.1f}°C {'vượt' if over else 'trở lại dưới'} "
                            f"ngưỡng {st.get('threshold')}°C", temp)
        if "anomaly" in p and p["anomaly"] != n.anomaly:
            self.events.add(n.id, "ANOMALY" if n.anomaly else "ANOMALY_CLEARED",
                            f"AI {'phát hiện bất thường' if n.anomaly else 'xác nhận hết bất thường'} "
                            f"(T={temp:.1f}°C, H={st.get('hum')}%, score={n.score})", n.score)
        p.update(fan=fan, over=over, anomaly=n.anomaly)

    # ---------- command distribution (T08)
    def send_cmd(self, node_id, method, params):
        n = self.nodes.get(node_id)
        if not n:
            return {"ok": False, "error": f"unknown node {node_id}"}
        try:
            r = requests.post(n.url + "/api/cmd", json={"method": method, "params": params}, timeout=3)
            self.events.add(node_id, "COMMAND", f"Gateway gửi lệnh {method}({params}) → HTTP {r.status_code}")
            self.poll_node(n)
            return {"ok": r.ok, "node": r.json() if r.ok else r.text}
        except Exception as e:
            return {"ok": False, "error": str(e)}

    # ---------- snapshot for UI / CoreIOT
    def snapshot(self):
        with LOCK:
            nodes = []
            for n in self.nodes.values():
                lat = list(n.lat)
                nodes.append({
                    "id": n.id, "url": n.url, "online": n.online, "status": n.status,
                    "anomaly": n.anomaly, "score": n.score, "ai_ready": n.ai_ready,
                    "ai_ms": round(n.ai.last_ms, 3),
                    "ai_backend": "IsolationForest" if (HAVE_SKLEARN and n.ai.model) else "z-score",
                    "lat_avg": round(sum(lat) / len(lat), 1) if lat else None,
                    "lat_min": round(min(lat), 1) if lat else None,
                    "lat_max": round(max(lat), 1) if lat else None,
                    "lat_n": len(lat), "hist": list(n.hist)[-120:]})
            return {"time": time.time(), "mqtt": self.mqtt_ok, "nodes": nodes}

    def telemetry(self):
        tel, temps, hums, online, anomalies = {}, [], [], 0, 0
        with LOCK:
            for n in self.nodes.values():
                if not n.online:
                    continue
                online += 1
                st = n.status
                tel[f"{n.id}_temp"] = st.get("temp")
                tel[f"{n.id}_hum"] = st.get("hum")
                tel[f"{n.id}_fan"] = 1 if st.get("fan") else 0
                tel[f"{n.id}_anomaly"] = 1 if n.anomaly else 0
                tel[f"{n.id}_score"] = n.score
                temps.append(float(st.get("temp", 0)))
                hums.append(float(st.get("hum", 0)))
                anomalies += 1 if n.anomaly else 0
        tel["nodes_online"] = online
        tel["anomaly_count"] = anomalies
        tel["anomaly"] = 1 if anomalies else 0
        if temps:
            tel["avg_temp"] = round(sum(temps) / len(temps), 2)
            tel["avg_hum"] = round(sum(hums) / len(hums), 2)
        return tel

    # ---------- CoreIOT (MQTT)
    def start_mqtt(self):
        c = self.cfg.get("coreiot", {})
        if not c.get("enabled"):
            log.warning("CoreIOT bị tắt (coreiot.enabled=false) - chỉ chạy local")
            return
        import paho.mqtt.client as mqtt
        try:
            cl = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2, client_id="smartroom-gateway")
        except AttributeError:                      # paho-mqtt 1.x
            cl = mqtt.Client(client_id="smartroom-gateway")
        cl.username_pw_set(c["access_token"])

        def on_connect(client, userdata, flags, rc, properties=None):
            ok = (rc == 0) if isinstance(rc, int) else (not getattr(rc, "is_failure", False))
            self.mqtt_ok = ok
            log.info("MQTT CoreIOT connected=%s rc=%s", ok, rc)
            if ok:
                client.subscribe("v1/devices/me/rpc/request/+")
                client.publish("v1/devices/me/attributes", json.dumps(
                    {"role": "gateway", "nodes": list(self.nodes.keys()),
                     "ai": "IsolationForest" if HAVE_SKLEARN else "z-score"}))
                self.events.add("gateway", "CLOUD_ONLINE", "Gateway kết nối CoreIOT")

        def on_disconnect(client, userdata, *a):
            self.mqtt_ok = False
            log.warning("MQTT disconnected")

        def on_message(client, userdata, msg):
            try:
                rid = msg.topic.rsplit("/", 1)[-1]
                body = json.loads(msg.payload.decode())
                method, params = body.get("method"), body.get("params")
                log.info("RPC từ CoreIOT: %s %s", method, params)
                client.publish(f"v1/devices/me/rpc/response/{rid}",
                               json.dumps(self.handle_rpc(method, params)))
            except Exception as e:
                log.exception("RPC lỗi: %s", e)

        cl.on_connect, cl.on_disconnect, cl.on_message = on_connect, on_disconnect, on_message
        cl.connect_async(c.get("host", "app.coreiot.io"), c.get("port", 1883), keepalive=30)
        cl.loop_start()
        self.mqtt = cl

    def handle_rpc(self, method, params):
        """params: {"node":"node1","value":true} hoặc giá trị đơn (áp dụng cho node đầu tiên)."""
        node, value = None, params
        if isinstance(params, dict):
            node, value = params.get("node"), params.get("value", params.get("params"))
        node = node or next(iter(self.nodes))
        if method in ("setFan", "setMode", "setThreshold", "simHeat"):
            return self.send_cmd(node, method, value)
        if method == "getState":
            return {"ok": True, "telemetry": self.telemetry()}
        return {"ok": False, "error": f"unsupported method {method}"}

    def publish_loop(self):
        while self.running:
            time.sleep(self.pub)
            if self.mqtt and self.mqtt_ok:
                tel = self.telemetry()
                if tel.get("nodes_online"):
                    self.mqtt.publish("v1/devices/me/telemetry", json.dumps(tel))


# ----------------------------------------------------------------- Flask UI/API (T10)
def create_app(gw):
    app = Flask(__name__, static_folder=os.path.join(BASE, "static"))

    @app.get("/")
    def index():
        return send_from_directory(app.static_folder, "index.html")

    @app.get("/api/state")
    def state():
        return jsonify(gw.snapshot())

    @app.get("/api/events")
    def events():
        return jsonify(gw.events.list(int(request.args.get("limit", 100))))

    @app.get("/api/events.csv")
    def events_csv():
        out = io.StringIO()
        w = csv.writer(out)
        w.writerow(["id", "time", "node", "type", "message", "value"])
        for e in reversed(gw.events.list(100000)):
            w.writerow([e["id"], time.strftime("%Y-%m-%d %H:%M:%S", time.localtime(e["ts"])),
                        e["node"], e["type"], e["message"], e["value"]])
        return Response(out.getvalue(), mimetype="text/csv",
                        headers={"Content-Disposition": "attachment; filename=events.csv"})

    @app.post("/api/cmd")
    def cmd():
        b = request.get_json(force=True)
        return jsonify(gw.send_cmd(b.get("node"), b.get("method"), b.get("params")))

    return app


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--config", default=os.path.join(BASE, "config.yaml"))
    args = ap.parse_args()
    logging.basicConfig(level=logging.INFO, format="%(asctime)s %(levelname)s %(message)s")
    with open(args.config, encoding="utf-8") as f:
        cfg = yaml.safe_load(f)
    gw = Gateway(cfg)
    gw.start_mqtt()
    threading.Thread(target=gw.poll_loop, daemon=True).start()
    threading.Thread(target=gw.publish_loop, daemon=True).start()
    g = cfg["gateway"]
    log.info("AI backend: %s", "IsolationForest" if HAVE_SKLEARN else "z-score (thiếu scikit-learn)")
    log.info("Giao diện local: http://localhost:%s", g.get("port", 8080))
    create_app(gw).run(host=g.get("host", "0.0.0.0"), port=g.get("port", 8080), threaded=True)


if __name__ == "__main__":
    main()
