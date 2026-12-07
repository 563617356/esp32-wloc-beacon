#!/usr/bin/env python3
"""
由实地 WiFi 扫描 CSV 生成 ESP32 配置 JSON。

CSV 格式（表头可选）：
  bssid,ssid,channel,rssi,auth
  AA:BB:CC:DD:EE:01,CoffeeShop,6,-45,wpa2
  ...

用法：
  python gen_config.py --scan scan.csv --lat 22.544577 --lon 113.94114 -o config.json
  # 无扫描文件时生成示例配置：
  python gen_config.py --sample -o config.json
"""
import argparse, csv, json, sys, time

DEFAULT_UUID = "E2C56DB5-DFFB-48D2-B060-D0F5A71096E0"


def valid_mac(s: str) -> bool:
    parts = s.replace("-", ":").split(":")
    return len(parts) == 6 and all(len(p) == 2 and all(c in "0123456789abcdefABCDEF" for c in p) for p in parts)


def read_scan(path: str, max_aps: int):
    wifi = []
    with open(path, newline="", encoding="utf-8-sig") as f:
        reader = csv.DictReader(f)
        for row in reader:
            bssid = (row.get("bssid") or row.get("BSSID") or row.get("mac") or "").strip()
            if not valid_mac(bssid):
                continue
            def num(key, default):
                try:
                    return int(float(row.get(key, default)))
                except (ValueError, TypeError):
                    return default
            wifi.append({
                "bssid": bssid.upper(),
                "ssid": (row.get("ssid") or row.get("SSID") or "AP")[:32],
                "channel": num("channel", 6),
                "rssi": num("rssi", -50),
                "auth": (row.get("auth") or "wpa2").lower(),
            })
            if len(wifi) >= max_aps:
                break
    if not wifi:
        print("WARNING: no valid BSSID found in scan CSV", file=sys.stderr)
    return wifi


def sample_config():
    return {
        "version": int(time.time() * 1000),
        "updated_at": int(time.time()),
        "target": {"lat": 22.544577, "lon": 113.94114, "accuracy": 25},
        "wifi": [
            {"bssid": "AA:BB:CC:DD:EE:01", "ssid": "TargetAP-1", "channel": 6, "rssi": -45, "auth": "wpa2"},
            {"bssid": "AA:BB:CC:DD:EE:02", "ssid": "TargetAP-2", "channel": 11, "rssi": -55, "auth": "wpa2"},
            {"bssid": "AA:BB:CC:DD:EE:03", "ssid": "TargetAP-3", "channel": 1, "rssi": -62, "auth": "open"},
        ],
        "ble": [
            {"mac": "C2:00:00:00:00:01", "uuid": DEFAULT_UUID, "major": 1, "minor": 1, "power": -59},
            {"mac": "C2:00:00:00:00:02", "uuid": DEFAULT_UUID, "major": 1, "minor": 2, "power": -63},
        ],
        "tx": {"wifi_power_dbm": 12, "ble_power_dbm": 0, "slot_ms": 120, "frames_per_ap": 6},
        "schedule": {"wifi_on": True, "ble_on": True, "duty_cycle": 100},
    }


def main():
    ap = argparse.ArgumentParser(description="Generate ESP32 beacon config JSON")
    ap.add_argument("--scan", help="WiFi scan CSV path")
    ap.add_argument("--lat", type=float, default=22.544577)
    ap.add_argument("--lon", type=float, default=113.94114)
    ap.add_argument("--accuracy", type=int, default=25)
    ap.add_argument("--sample", action="store_true", help="use sample BSSID/BLE data")
    ap.add_argument("--max-aps", type=int, default=24)
    ap.add_argument("-o", "--output", default="config.json")
    args = ap.parse_args()

    cfg = sample_config() if (args.sample or not args.scan) else {
        "version": int(time.time() * 1000),
        "updated_at": int(time.time()),
        "target": {"lat": args.lat, "lon": args.lon, "accuracy": args.accuracy},
        "wifi": read_scan(args.scan, args.max_aps),
        "ble": sample_config()["ble"],
        "tx": sample_config()["tx"],
        "schedule": sample_config()["schedule"],
    }
    cfg["target"] = {"lat": args.lat, "lon": args.lon, "accuracy": args.accuracy}
    cfg["version"] = int(time.time() * 1000)
    cfg["updated_at"] = int(time.time())

    with open(args.output, "w", encoding="utf-8") as f:
        json.dump(cfg, f, ensure_ascii=False, indent=2)
    print(f"Wrote {args.output}: {len(cfg['wifi'])} APs, {len(cfg['ble'])} BLE beacons, "
          f"target=({args.lat},{args.lon})")


if __name__ == "__main__":
    main()
