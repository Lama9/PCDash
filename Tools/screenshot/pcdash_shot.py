# /// script
# requires-python = ">=3.10"
# dependencies = ["pyserial", "pillow"]
# ///
"""
PCDash 屏幕截图工具（HTTP / 串口两种通道）

用法（用 uv 运行，自动创建隔离环境）：
    uv run --index-url https://mirrors.aliyun.com/pypi/simple pcdash_shot.py --http 192.168.11.50
    uv run pcdash_shot.py --http 192.168.11.50 --cc            先切到 CC 详情页再截图（需同时给 --port）
    uv run pcdash_shot.py --port COM8                          串口截图（无 WiFi 时使用）
    uv run pcdash_shot.py --port COM8 --cc -o shots\\cc.png    切到 CC 详情页后截图，完成后切回主屏
    uv run pcdash_shot.py --port COM8 --scale 2                额外保存 2 倍放大图

通道说明：
    HTTP：GET http://<ESP_IP>/screenshot.bmp，16 位 RGB565 BMP（自顶向下），约 1~2 秒
    串口：发送 SHOT，接收
            <<<SHOT_BEGIN w=320 h=240 fmt=rle565 len=N crc=XXXXXXXX>>>
            Base64 行 ...（固件日志行会混入，按 Base64 字符集过滤）
            <<<SHOT_END>>>
          协议与 DHTProject / PowerMeter 一致
"""
from __future__ import annotations

import argparse
import base64
import re
import struct
import sys
import time
import urllib.request
import zlib
from datetime import datetime
from pathlib import Path

from PIL import Image

HERE = Path(__file__).resolve().parent
SHOT_BEGIN_RE = re.compile(
    r"<<<SHOT_BEGIN\s+w=(\d+)\s+h=(\d+)\s+fmt=(\w+)\s+len=(\d+)\s+crc=([0-9A-Fa-f]+)>>>"
)
B64_LINE_RE = re.compile(r"^[A-Za-z0-9+/]+={0,2}$")


def rgb565_to_image(px, w: int, h: int) -> Image.Image:
    """RGB565 像素序列 -> RGB888 图像"""
    rgb = bytearray(w * h * 3)
    for i, p in enumerate(px):
        r, g, b = (p >> 11) & 0x1F, (p >> 5) & 0x3F, p & 0x1F
        rgb[i * 3] = (r << 3) | (r >> 2)
        rgb[i * 3 + 1] = (g << 2) | (g >> 4)
        rgb[i * 3 + 2] = (b << 3) | (b >> 2)
    return Image.frombytes("RGB", (w, h), bytes(rgb))


def decode_rle565(data: bytes, expected: int) -> list[int]:
    """解压 PackBits 风格的 RGB565 RLE 数据"""
    px: list[int] = []
    pos, total = 0, len(data)
    while pos < total:
        ctrl = data[pos]
        pos += 1
        if ctrl & 0x80:
            (v,) = struct.unpack_from("<H", data, pos)
            pos += 2
            px.extend([v] * ((ctrl & 0x7F) + 1))
        else:
            n = ctrl + 1
            px.extend(struct.unpack_from(f"<{n}H", data, pos))
            pos += n * 2
    if len(px) != expected:
        raise ValueError(f"像素数不符：{len(px)} != {expected}")
    return px


def open_port(port: str, baud: int, timeout: float):
    """打开串口，DTR/RTS 保持无效，避免开发板自动复位"""
    import serial
    ser = serial.Serial()
    ser.port, ser.baudrate, ser.timeout = port, baud, timeout
    ser.dtr = False
    ser.rts = False
    ser.open()
    return ser


def send_cmd(ser, cmd: str, wait: float = 0.6) -> None:
    """发送一条命令并等待设备处理"""
    ser.write((cmd + "\n").encode())
    ser.flush()
    time.sleep(wait)
    ser.reset_input_buffer()


def shot_http(host: str, timeout: float) -> Image.Image:
    """经 HTTP 获取 BMP 并解析为图像"""
    url = f"http://{host}/screenshot.bmp"
    with urllib.request.urlopen(url, timeout=timeout) as r:
        data = r.read()
    if data[:2] != b"BM":
        raise ValueError(f"不是 BMP：{data[:64]!r}")
    off = struct.unpack_from("<I", data, 10)[0]
    w, h = struct.unpack_from("<ii", data, 18)
    bpp = struct.unpack_from("<H", data, 28)[0]
    if bpp != 16:
        raise ValueError(f"不支持的位深 {bpp}")
    top_down, h = h < 0, abs(h)
    px = struct.unpack_from(f"<{w * h}H", data, off)
    img = rgb565_to_image(px, w, h)
    return img if top_down else img.transpose(Image.FLIP_TOP_BOTTOM)


def shot_serial(ser, timeout: float) -> tuple[Image.Image, int]:
    """经串口发送 SHOT 并接收、校验"""
    ser.reset_input_buffer()
    ser.write(b"SHOT\n")
    ser.flush()
    header, chunks = None, []
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        line = ser.readline().decode("utf-8", errors="replace").strip()
        if not line:
            continue
        if header is None:
            m = SHOT_BEGIN_RE.search(line)
            if m:
                header = (int(m[1]), int(m[2]), m[3], int(m[4]), int(m[5], 16))
            elif line.startswith("ERR:"):
                raise RuntimeError(line)
        elif line == "<<<SHOT_END>>>":
            break
        elif B64_LINE_RE.match(line):
            chunks.append(line)          # 只收 Base64 行，过滤混入的固件日志
    if header is None:
        raise TimeoutError("等待 SHOT_BEGIN 超时（检查串口号与固件版本）")
    w, h, fmt, length, crc = header
    if fmt != "rle565":
        raise ValueError(f"不支持的格式 {fmt}")
    data = base64.b64decode("".join(chunks))
    if len(data) != length:
        raise ValueError(f"长度不符 {len(data)} != {length}（可能有日志打断了某行，重试）")
    actual = zlib.crc32(data) & 0xFFFFFFFF
    if actual != crc:
        raise ValueError(f"CRC 校验失败 {actual:08X} != {crc:08X}（重试）")
    return rgb565_to_image(decode_rle565(data, w * h), w, h), len(data)


def main() -> int:
    ap = argparse.ArgumentParser(description="PCDash 屏幕截图")
    ap.add_argument("--http", metavar="IP", help="经 WiFi/HTTP 截图（ESP 的 IP）")
    ap.add_argument("--port", help="串口号，如 COM8（串口截图，或配合 --cc 切页）")
    ap.add_argument("--baud", type=int, default=115200)
    ap.add_argument("--cc", action="store_true", help="截图前切到 CC 详情页，完成后切回主屏（需 --port）")
    ap.add_argument("-o", "--output", help="输出 PNG 路径（默认 shots\\shot_时间.png）")
    ap.add_argument("--scale", type=int, default=1, help="额外保存 N 倍放大图")
    ap.add_argument("--retry", type=int, default=3, help="失败重试次数")
    ap.add_argument("--timeout", type=float, default=30.0)
    args = ap.parse_args()
    if not args.http and not args.port:
        ap.error("需要 --http 或 --port")
    if args.cc and not args.port:
        ap.error("--cc 需要 --port 发送切页命令")

    out = Path(args.output) if args.output else HERE / "shots" / f"shot_{datetime.now():%Y%m%d_%H%M%S}.png"
    ser = open_port(args.port, args.baud, 0.3) if args.port else None
    t0 = time.monotonic()
    try:
        if ser and args.cc:
            send_cmd(ser, "SCREEN:CC", 1.0)
        img, info, err = None, "", None
        for attempt in range(1, args.retry + 1):
            try:
                if args.http:
                    img, info = shot_http(args.http, args.timeout), "HTTP BMP"
                else:
                    img, n = shot_serial(ser, args.timeout)
                    info = f"串口 RLE {n}B，压缩比 {img.width * img.height * 2 / n:.1f}x"
                break
            except Exception as e:  # noqa: BLE001 — 截图失败统一重试
                err = e
                print(f"第 {attempt} 次失败：{e}", file=sys.stderr)
                time.sleep(0.5)
        if ser and args.cc:
            send_cmd(ser, "SCREEN:MAIN", 0.3)
    finally:
        if ser:
            ser.close()

    if img is None:
        print(f"ERR: 截图失败：{err}", file=sys.stderr)
        return 1
    out.parent.mkdir(parents=True, exist_ok=True)
    img.save(out)
    if args.scale > 1:
        img.resize((img.width * args.scale, img.height * args.scale), Image.NEAREST).save(
            out.with_name(out.stem + f"_x{args.scale}.png"))
    print(f"OK 截图已保存 -> {out}（{img.width}x{img.height}，{info}，耗时 {time.monotonic() - t0:.1f}s）")
    return 0


if __name__ == "__main__":
    sys.exit(main())
