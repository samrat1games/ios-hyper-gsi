#!/usr/bin/env python3
"""
gsi/android-bridge-host.py: Host-side Android API Bridge for ios-hyper-gsi.

Exposes host Android APIs (Termux:API / dumpsys / getprop on Android, or native
macOS equivalents during development/testing on Apple Silicon) over a lightweight
HTTP+JSON API on 127.0.0.1:8098, reachable from inside the iOS 27.2 VM via QEMU
user-NAT gateway http://10.0.2.2:8098.

Endpoints:
  GET  /v1/health     - Bridge status & host OS
  GET  /v1/device     - Host model, SoC, CPU cores, RAM, Android/macOS version
  GET  /v1/battery    - Real host battery percentage & charging status
  GET  /v1/network    - Real host Wi-Fi/network interface & IP status
  GET  /v1/sensors    - Host accelerometer/gyroscope snapshot (Android Termux:API)
  GET  /v1/clipboard  - Read host clipboard
  POST /v1/clipboard  - Write host clipboard
  POST /v1/vibrate    - Trigger host vibration (Android Termux:API)
"""
import http.server
import json
import os
import platform
import re
import shutil
import socketserver
import subprocess
import sys
import time

PORT = int(os.environ.get("ANDROID_BRIDGE_PORT", "8098"))
HOST = os.environ.get("ANDROID_BRIDGE_HOST", "127.0.0.1")


def run_cmd(cmd, timeout=2.0, input_text=None):
    try:
        res = subprocess.run(
            cmd,
            input=input_text,
            capture_output=True,
            text=True,
            timeout=timeout,
        )
        if res.returncode == 0:
            return res.stdout.strip()
    except Exception:
        pass
    return None


def is_android():
    return (
        os.path.exists("/system/build.prop")
        or "ANDROID_ROOT" in os.environ
        or shutil.which("getprop") is not None
    )


def get_device_info():
    if is_android():
        return {
            "platform": "android",
            "model": run_cmd(["getprop", "ro.product.model"]) or "Android",
            "manufacturer": run_cmd(["getprop", "ro.product.manufacturer"]) or "unknown",
            "soc": run_cmd(["getprop", "ro.board.platform"]) or platform.machine(),
            "android_version": run_cmd(["getprop", "ro.build.version.release"]) or "unknown",
            "sdk": run_cmd(["getprop", "ro.build.version.sdk"]) or "unknown",
            "cpus": os.cpu_count() or 4,
        }
    return {
        "platform": platform.system().lower(),
        "model": run_cmd(["sysctl", "-n", "hw.model"]) or platform.machine(),
        "manufacturer": "Apple" if sys.platform == "darwin" else "Linux",
        "soc": run_cmd(["sysctl", "-n", "machdep.cpu.brand_string"]) or platform.machine(),
        "os_version": platform.mac_ver()[0] if sys.platform == "darwin" else platform.release(),
        "cpus": os.cpu_count() or 4,
    }


def get_battery_info():
    if is_android():
        if shutil.which("termux-battery-status"):
            out = run_cmd(["termux-battery-status"])
            if out:
                try:
                    return json.loads(out)
                except Exception:
                    pass
        out = run_cmd(["dumpsys", "battery"])
        if out:
            level = re.search(r"level:\s*(\d+)", out)
            status = re.search(r"status:\s*(\d+)", out)
            temp = re.search(r"temperature:\s*(\d+)", out)
            return {
                "percentage": int(level.group(1)) if level else 100,
                "charging": status.group(1) in ("2", "5") if status else False,
                "temperature_c": (int(temp.group(1)) / 10.0) if temp else 30.0,
                "source": "android-dumpsys",
            }
    elif sys.platform == "darwin":
        out = run_cmd(["pmset", "-g", "batt"])
        if out:
            pct = re.search(r"(\d+)%", out)
            charging = "AC Power" in out or "charging;" in out or "charged;" in out
            return {
                "percentage": int(pct.group(1)) if pct else 100,
                "charging": charging,
                "source": "macos-pmset",
            }
    return {"percentage": 100, "charging": True, "source": "fallback"}


def get_network_info():
    if is_android():
        if shutil.which("termux-wifi-connectioninfo"):
            out = run_cmd(["termux-wifi-connectioninfo"])
            if out:
                try:
                    data = json.loads(out)
                    data["source"] = "android-termux-wifi"
                    return data
                except Exception:
                    pass
        out = run_cmd(["dumpsys", "wifi"])
        if out:
            ssid = re.search(r'SSID:\s*"?([^",\n]+)"?', out)
            rssi = re.search(r"RSSI:\s*(-?\d+)", out)
            speed = re.search(r"Link speed:\s*(\d+)", out)
            return {
                "connected": True,
                "ssid": ssid.group(1) if ssid else "Android-WiFi",
                "rssi": int(rssi.group(1)) if rssi else -50,
                "link_speed_mbps": int(speed.group(1)) if speed else 150,
                "source": "android-dumpsys-wifi",
            }
    elif sys.platform == "darwin":
        ip = run_cmd(["ipconfig", "getifaddr", "en0"]) or run_cmd(["ipconfig", "getifaddr", "en1"]) or ""
        return {
            "connected": bool(ip),
            "interface": "en0",
            "host_ip": ip,
            "source": "macos-en0",
        }
    return {"connected": True, "source": "fallback"}


def get_sensors_info():
    if is_android() and shutil.which("termux-sensor"):
        out = run_cmd(["termux-sensor", "-s", "Accelerometer,Gyroscope", "-n", "1"], timeout=3.0)
        if out:
            try:
                return json.loads(out)
            except Exception:
                pass
    return {"available": False, "note": "Install Termux:API on Android for live accelerometer/gyroscope"}


def get_clipboard():
    if is_android() and shutil.which("termux-clipboard-get"):
        return run_cmd(["termux-clipboard-get"]) or ""
    if sys.platform == "darwin" and shutil.which("pbpaste"):
        return run_cmd(["pbpaste"]) or ""
    return ""


def set_clipboard(text):
    if is_android() and shutil.which("termux-clipboard-set"):
        return run_cmd(["termux-clipboard-set"], input_text=text) is not None
    if sys.platform == "darwin" and shutil.which("pbcopy"):
        return run_cmd(["pbcopy"], input_text=text) is not None
    return False


def do_vibrate(ms=50):
    if is_android() and shutil.which("termux-vibrate"):
        return run_cmd(["termux-vibrate", "-d", str(int(ms))]) is not None
    return False


class BridgeHandler(http.server.BaseHTTPRequestHandler):
    def log_message(self, fmt, *args):
        sys.stderr.write("[android-bridge] " + (fmt % args) + "\n")
        sys.stderr.flush()

    def send_json(self, code, payload):
        body = json.dumps(payload, separators=(",", ":")).encode("utf-8")
        self.send_response(code)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        path = self.path.split("?", 1)[0]
        if path == "/v1/health":
            self.send_json(200, {
                "ok": True,
                "android": is_android(),
                "platform": platform.system().lower(),
                "ts": int(time.time()),
            })
        elif path == "/v1/device":
            self.send_json(200, get_device_info())
        elif path == "/v1/battery":
            self.send_json(200, get_battery_info())
        elif path == "/v1/network":
            self.send_json(200, get_network_info())
        elif path == "/v1/sensors":
            self.send_json(200, get_sensors_info())
        elif path == "/v1/clipboard":
            self.send_json(200, {"text": get_clipboard()})
        else:
            self.send_json(404, {"error": "not_found"})

    def do_POST(self):
        path = self.path.split("?", 1)[0]
        length = int(self.headers.get("Content-Length", "0"))
        raw = self.rfile.read(min(length, 65536)).decode("utf-8", errors="replace") if length > 0 else ""
        if path == "/v1/clipboard":
            ok = set_clipboard(raw)
            self.send_json(200, {"ok": ok})
        elif path == "/v1/vibrate":
            ms = 50
            try:
                ms = int(json.loads(raw).get("ms", 50)) if raw else 50
            except Exception:
                pass
            self.send_json(200, {"ok": do_vibrate(ms), "ms": ms})
        else:
            self.send_json(404, {"error": "not_found"})


class ThreadedTCPServer(socketserver.ThreadingMixIn, socketserver.TCPServer):
    allow_reuse_address = True
    daemon_threads = True


def main():
    with ThreadedTCPServer((HOST, PORT), BridgeHandler) as httpd:
        sys.stderr.write(
            f"[android-bridge] listening on {HOST}:{PORT} "
            f"(mode={'android' if is_android() else platform.system().lower()})\n"
        )
        sys.stderr.flush()
        httpd.serve_forever()


if __name__ == "__main__":
    main()
