# /// script
# requires-python = ">=3.10"
# ///
"""
网页前端本地调试用的模拟服务器（不需要开发板）。

用法（在本目录下）：
    uv run mock_server.py            然后浏览器打开 http://127.0.0.1:8080/

直接读取 src/index.html（修改后刷新即可），接口与固件一致，数据为模拟生成：
    /api/now  /api/info  /api/reboot  /api/camera/*  /screenshot.bmp
"""
import json
import math
import random
import struct
import sys
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import parse_qs, urlparse

HERE = Path(__file__).resolve().parent
START = time.time()
# 模拟数据源：(名称, IP, 是否在线)；CUR 为当前显示槽位
PCS = [("Lama-inc", "192.168.11.66", True), ("Studio", "192.168.11.69", True), ("Office", "192.168.11.70", False)]
CUR = {"slot": 0}
MOCK_AP = "--ap" in sys.argv          # uv run mock_server.py --ap  模拟配网热点模式

FS_OPTS = [[0, "QQVGA (160x120)"], [5, "QVGA (320x240)"], [8, "VGA (640x480)"], [9, "SVGA (800x600)"],
           [10, "XGA (1024x768)"], [11, "HD (1280x720)"], [13, "UXGA (1600x1200)"], [21, "QSXGA (2560x1920)"]]
CAM = {"active": False, "framesize": 8, "quality": 10, "brightness": 0, "contrast": 0, "saturation": 0,
       "sharpness": 1, "ae_level": 0, "wb_mode": 0, "lenc": 1, "aec2": 1, "vflip": 1, "hmirror": 0, "focus": 0}


SETTINGS = {"pcs": [{"ip": "192.168.11.66", "port": 18266}, {"ip": "192.168.11.69", "port": 18266}], "maxPc": 6,
            "defPort": 18266, "autoScroll": False, "scrollSec": 3, "hwMode": 5, "audio": True, "volume": 25,
            "voicePack": True, "voiceCnt": [8, 8, 8], "voiceMax": 99, "hostname": "pcdash", "tz": "CST-8",
            "ntp1": "ntp.aliyun.com", "ntp2": "cn.pool.ntp.org", "lastSync": time.time() - 120,
            "mdisc": False, "discLast": 0}
# 模拟 mDNS 搜索结果
DISC = [{"id": "Lama-inc", "ip": "192.168.11.66", "port": 18266}, {"id": "Studio", "ip": "192.168.11.69", "port": 18266},
        {"id": "NewPC", "ip": "192.168.11.80", "port": 18266}]


def settings_json():
    d = {k: v for k, v in SETTINGS.items() if k not in ("lastSync", "discLast")}
    last = SETTINGS["discLast"]
    d.update(discBusy=bool(last) and time.time() - last < 3, discAgo=int(time.time() - last) if last else -1, disc=DISC if last else [])
    d.update(timeValid=True, time=time.strftime("%Y-%m-%d %H:%M:%S"), lastSyncAgo=int(time.time() - SETTINGS["lastSync"]))
    return d


def now_json():
    t = time.time()
    lt = time.localtime(t)
    cpu = 30 + 25 * math.sin(t / 7) + random.uniform(-3, 3)
    pc = lambda slot, pid, ip, online: {
        "slot": slot, "id": pid, "src": 1, "ip": ip, "online": online, "age": 1 if online else 75,
        "cpuName": "i7-12700KF", "cpu": round(max(0, cpu), 1), "cpuTemp": 52, "cpuFreq": 4700, "cpuPower": 65,
        "mem": {"pct": 48.2, "used": 15.4, "total": 31.9}, "net": {"up": 4200, "dn": 13300},
        "gpu": {"valid": True, "name": "GTX 1660", "usage": 3, "temp": 41, "mem": 12, "power": 18},
        "wth": {"valid": True, "city": "北京", "desc": "晴", "temp": -2, "hum": 18, "wind": "西北风 3级"},
        "lun": {"valid": True, "gz_y": "丙午年", "mo": "冬月", "dy": "十二", "jq": ""},
    }
    return {
        "uptime": int(t - START), "time": time.strftime("%H:%M:%S", lt), "date": time.strftime("%Y-%m-%d", lt),
        "cur": CUR["slot"], "pcs": [pc(i, *PCS[i]) for i in range(len(PCS))],
        "room": {"valid": True, "t": 24, "h": 21},
        "cc": {"valid": True, "state": "busy", "count": 2,
               "quota": {"valid": True, "h5": 37, "d7": 64, "h5s": 8100, "d7s": 260000},
               "sessions": [{"id": "a1b2c3d4", "name": "PCDash 配网", "state": "busy", "act": "Edit web_server.cpp", "mdl": "Opus 5.5", "ctx": 42},
                            {"id": "e5f6a7b8", "name": "DHTProject", "state": "success", "act": "", "mdl": "Sonnet 5.5", "ctx": 12}]},
    }


def info_json():
    return {"app": "PCDash", "version": "1.6.0", "build": "Dec 31 2026 12:00:00", "uptime": int(time.time() - START),
            "cpuMHz": 240, "heap": 141000, "heapMin": 98000, "heapMaxBlock": 65000, "psram": 5100000, "psramTotal": 8388608,
            "mac": "AA:BB:CC:DD:EE:FF", "hostname": "pcdash.local", "reset": "POWERON",
            "wifi": {"mode": "portal", "connected": False, "ssid": "", "ip": "", "rssi": 0, "ap": True,
                     "apSsid": "PCDash-4BB8", "apIp": "192.168.4.1", "apClients": 1} if MOCK_AP else
                    {"mode": "connected", "connected": True, "ssid": "Lama-inc", "ip": "192.168.11.50", "rssi": -58,
                     "ap": False, "apSsid": "PCDash-4BB8", "apIp": "", "apClients": 0}}


def cam_status(ok=True, err=""):
    left = max(0, 180 - int(time.time() - CAM.get("last", 0))) if CAM["active"] else 0
    name = dict((v, n) for v, n in FS_OPTS).get(CAM["framesize"], "?")
    return dict(CAM, ok=ok, error=err, sensor="OV5640" if CAM["active"] else "--", af_supported=True, af_ready=CAM["active"],
                free_heap=120000, max_block=60000, framesize_name=name, max_framesize=21, preview_max=11, fs_opts=FS_OPTS,
                idle_left_s=left, psram=True, mode=1)


def frame_svg(label):
    """模拟摄像头帧：带时间戳的 SVG（浏览器可直接当图片解码）"""
    ts = time.strftime("%H:%M:%S")
    hue = int(time.time() * 40) % 360
    return (f'<svg xmlns="http://www.w3.org/2000/svg" width="640" height="480"><rect width="640" height="480" fill="hsl({hue},40%,25%)"/>'
            f'<text x="320" y="240" font-size="48" fill="#fff" text-anchor="middle">{label} {ts}</text></svg>').encode()


def screenshot_bmp():
    """模拟屏幕截图：320x240 RGB565 渐变 BMP（与固件格式一致：BI_BITFIELDS，自顶向下）"""
    w, h = 320, 240
    hdr = b"BM" + struct.pack("<IHHI", 66 + w * h * 2, 0, 0, 66)
    hdr += struct.pack("<IiiHHIIiiII", 40, w, -h, 1, 16, 3, w * h * 2, 2835, 2835, 0, 0)
    hdr += struct.pack("<III", 0xF800, 0x07E0, 0x001F)
    px = bytearray()
    for y in range(h):
        for x in range(w):
            v = ((x * 31 // w) << 11) | ((y * 63 // h) << 5) | 12
            px += struct.pack("<H", v)
    return hdr + bytes(px)


class H(BaseHTTPRequestHandler):
    def log_message(self, *a):
        pass

    def send(self, code, body, ctype="application/json; charset=utf-8", extra=None):
        if isinstance(body, (dict, list)):
            body = json.dumps(body, ensure_ascii=False).encode()
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        for k, v in (extra or {}).items():
            self.send_header(k, v)
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        u = urlparse(self.path)
        q = {k: v[0] for k, v in parse_qs(u.query).items()}
        p = u.path
        if p == "/":
            return self.send(200, (HERE / "src" / "index.html").read_bytes(), "text/html; charset=utf-8")
        if p == "/api/now":
            return self.send(200, now_json())
        if p == "/api/info":
            return self.send(200, info_json())
        if p == "/api/settings":
            return self.send(200, settings_json())
        if p == "/api/scan":
            return self.send(200, {"scanning": False, "list": [{"ssid": "Lama-inc", "rssi": -45, "open": False},
                                                                {"ssid": "autx", "rssi": -60, "open": False},
                                                                {"ssid": "Guest", "rssi": -78, "open": True}]})
        if p == "/screenshot.bmp":
            return self.send(200, screenshot_bmp(), "image/bmp")
        if p == "/api/camera/status":
            return self.send(200, cam_status())
        if p == "/api/camera/capture":
            if not CAM["active"]:
                return self.send(409, {"ok": False, "error": "摄像头未开启"})
            CAM["last"] = time.time()
            return self.send(200, frame_svg("PREVIEW"), "image/svg+xml")
        if p == "/api/camera/snapshot":
            if not CAM["active"]:
                return self.send(409, {"ok": False, "error": "摄像头未开启"})
            time.sleep(1)
            return self.send(200, frame_svg("SNAPSHOT"), "image/svg+xml", {"X-Frame-Size": "2560x1920"})
        if p == "/api/camera/control":
            if not CAM["active"]:
                return self.send(409, cam_status(False, "请先开启摄像头后再调节参数"))
            CAM[q.get("var", "")] = int(q.get("val", 0))
            return self.send(200, cam_status())
        self.send(404, {"error": "not found"})

    def do_POST(self):
        p = urlparse(self.path).path
        if p == "/api/camera/start":
            time.sleep(0.6)
            CAM["active"], CAM["last"] = True, time.time()
            print("[MOCK] 摄像头开启")
            return self.send(200, cam_status())
        if p == "/api/camera/stop":
            CAM["active"] = False
            print("[MOCK] 摄像头关闭")
            return self.send(200, cam_status())
        if p == "/api/camera/af":
            return self.send(200, {"ok": True, "af_focused": True})
        if p == "/api/reboot":
            return self.send(200, {"ok": True})
        if p == "/api/settings":
            n = int(self.headers.get("Content-Length") or 0)
            body = json.loads(self.rfile.read(n) or b"{}")
            print("[MOCK] 设置:", body)
            SETTINGS.update({k: v for k, v in body.items() if k in SETTINGS})
            return self.send(200, {"ok": True, "queued": len(body)})
        if p in ("/api/wifi", "/api/forget", "/api/portal"):
            n = int(self.headers.get("Content-Length") or 0)
            print("[MOCK]", p, self.rfile.read(n).decode() if n else "")
            return self.send(200, {"ok": True})
        if p == "/api/discover":
            SETTINGS["discLast"] = time.time()
            return self.send(200, {"ok": True})
        if p == "/api/pc/select":
            # 模拟设备：仅允许切到在线的槽位
            n = int(self.headers.get("Content-Length") or 0)
            slot = json.loads(self.rfile.read(n) or b"{}").get("slot", -1)
            if not (isinstance(slot, int) and 0 <= slot < len(PCS) and PCS[slot][2]):
                return self.send(409, {"ok": False, "error": "offline"})
            CUR["slot"] = slot
            print("[MOCK] 切换到 PC", slot)
            return self.send(200, {"ok": True})
        if p == "/api/time/sync":
            SETTINGS["lastSync"] = time.time()
            return self.send(200, {"ok": True})
        self.send(404, {"error": "not found"})


if __name__ == "__main__":
    print("PCDash 网页模拟服务器: http://127.0.0.1:8080/")
    ThreadingHTTPServer(("127.0.0.1", 8080), H).serve_forever()
