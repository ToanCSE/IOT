#!/usr/bin/env python3
"""Node giả lập (cùng API với firmware) để test gateway khi chưa có mạch.
   python tools/mock_node.py --port 5001"""
import argparse, math, random, time
from flask import Flask, jsonify, request

app = Flask(__name__)
S = {"node": "node1", "fan": False, "mode": "auto", "threshold": 32.0, "sim": 0.0,
     "fw": "1.0.0-mock", "t0": time.time()}

def read():
    t = time.time() - S["t0"]
    temp = 29.0 + 0.6 * math.sin(t / 30) + random.uniform(-0.15, 0.15) + S["sim"]
    hum = 62.0 + 1.5 * math.cos(t / 40) + random.uniform(-0.4, 0.4) - S["sim"] * 0.8
    if S["mode"] == "auto":
        if temp > S["threshold"]: S["fan"] = True
        elif temp < S["threshold"] - 1.5: S["fan"] = False
    return round(temp, 2), round(hum, 2)

@app.get("/api/status")
def status():
    t, h = read()
    return jsonify(node=S["node"], temp=t, hum=h, fan=S["fan"], mode=S["mode"],
                   threshold=S["threshold"], fw=S["fw"], rssi=-55, sensor_ok=True,
                   uptime=int(time.time() - S["t0"]), sim=S["sim"])

@app.post("/api/cmd")
def cmd():
    b = request.get_json(force=True); m, p = b.get("method"), b.get("params")
    if m == "setFan": S["mode"] = "manual"; S["fan"] = bool(p)
    elif m == "setMode": S["mode"] = "auto" if str(p).lower() == "auto" else "manual"
    elif m == "setThreshold": S["threshold"] = float(p)
    elif m == "simHeat": S["sim"] = float(p or 0)
    else: return jsonify(ok=False, error="unknown"), 400
    return jsonify(ok=True)

if __name__ == "__main__":
    ap = argparse.ArgumentParser(); ap.add_argument("--port", type=int, default=5001)
    app.run(host="0.0.0.0", port=ap.parse_args().port)
