#!/usr/bin/env python3
"""串口抓取：把 ESP32 的启动日志 / 心跳写入文件，同时打印到终端。

用法:
    python tools/serial_capture.py --port COM6 --seconds 30 --out serial.log
    python tools/serial_capture.py --port COM6 --seconds 30 --reset   # 写 DTR/RTS 复位后抓
"""
import argparse
import time
import sys

try:
    import serial
except ImportError:
    sys.exit("需要 pyserial: python -m pip install pyserial")


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", default="COM6")
    ap.add_argument("--baud", type=int, default=115200)
    ap.add_argument("--seconds", type=float, default=20)
    ap.add_argument("--out", default="serial.log")
    ap.add_argument("--reset", action="store_true", help="用 DTR/RTS 硬复位后开始抓")
    a = ap.parse_args()

    s = serial.Serial(a.port, a.baud, timeout=0.2)
    if a.reset:
        # ESP32 自动下载电路：EN=RTS, IO0=DTR
        s.dtr = False
        s.rts = True
        time.sleep(0.15)
        s.rts = False
        time.sleep(0.05)

    t0 = time.time()
    buf = bytearray()
    try:
        with open(a.out, "wb") as f:
            while time.time() - t0 < a.seconds:
                d = s.read(4096)
                if d:
                    f.write(d)
                    f.flush()
                    buf += d
                    sys.stdout.write(d.decode("utf-8", "replace"))
                    sys.stdout.flush()
    finally:
        s.close()

    print(f"\n\n=== captured {len(buf)} bytes -> {a.out} ===")


if __name__ == "__main__":
    main()
