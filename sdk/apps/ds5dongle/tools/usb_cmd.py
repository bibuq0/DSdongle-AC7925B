#!/usr/bin/env python3
"""通过 USB HID 输出报告给 ds5dongle 发调试命令。

用法：python usb_cmd.py F|G|J|K|P
报告格式：report id 0x02 + 63 字节，载荷以 AA 55 开头，第 4 字节为命令字符。
"""
import sys
import hid

VID = 0x054C
PID = 0x0CE6


def build(cmd: str) -> bytes:
    payload = bytes([0xAA, 0x55, ord(cmd[0])])
    body = payload + bytes(63 - len(payload))
    return bytes([0x02]) + body


def main() -> int:
    cmd = sys.argv[1] if len(sys.argv) > 1 else "P"
    data = build(cmd)
    found = False
    for info in hid.enumerate(VID, PID):
        found = True
        print("path=%s if=%s usage_page=0x%04x usage=0x%04x" % (
            info["path"].decode(errors="replace") if isinstance(info["path"], bytes) else info["path"],
            info.get("interface_number"),
            info.get("usage_page") or 0,
            info.get("usage") or 0))
        try:
            dev = hid.device()
            dev.open_path(info["path"])
            n = dev.write(data)
            dev.close()
            print("  wrote %d bytes, cmd=%s" % (n, cmd))
        except Exception as exc:  # noqa: BLE001
            print("  write failed: %s" % exc)
    if not found:
        print("device 054C:0CE6 not found")
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
