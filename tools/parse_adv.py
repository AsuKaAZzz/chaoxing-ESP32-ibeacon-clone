#!/usr/bin/env python3
"""解析 BLE 广播十六进制串，输出 AD 结构与长度自洽校验。

用法:
    python3 parse_adv.py "<ADV_HEX>"
    python3 parse_adv.py --file raw.txt
"""
import sys

KNOWN = {
    0x01: "Flags",
    0x09: "Complete Local Name",
    0xFF: "Manufacturer Specific",
    0x16: "Service Data (16-bit UUID)",
    0x03: "Complete 16-bit UUIDs",
}


def parse(hexstr: str):
    raw = bytes.fromhex("".join(hexstr.split()).replace("0x", "").replace("0X", ""))
    total = len(raw)
    print(f"total {total} bytes")
    i = 0
    ok = True
    while i < total:
        ln = raw[i]
        if ln == 0:
            print(f"  [{i:02d}] padding 0x00")
            i += 1
            continue
        end = i + 1 + ln
        if end > total:
            print(f"  [{i:02d}] BAD len={ln} 超出剩余 {total - i - 1} 字节")
            ok = False
            break
        typ = raw[i + 1]
        val = raw[i + 2:end]
        name = KNOWN.get(typ, f"type 0x{typ:02X}")
        extra = ""
        if typ == 0xFF and val[:2] == b"\x4c\x00" and val[2:4] == b"\x02\x15":
            uuid = val[4:20].hex()
            major = int.from_bytes(val[20:22], "big")
            minor = int.from_bytes(val[22:24], "big")
            tx = int.from_bytes(val[24:25], "big", signed=True)
            extra = (f"  iBeacon uuid={uuid} major={major} minor={minor} tx={tx}dBm")
        elif typ == 0x09:
            extra = f"  name={val.decode('ascii', 'replace')}"
        elif typ == 0x16:
            extra = f"  uuid16=0x{int.from_bytes(val[:2], 'little'):04X} data={val[2:].hex().upper()}"
        print(f"  [{i:02d}] len={ln:2d} {name}{extra}")
        i = end

    adv_max = 31
    if total > adv_max:
        print(f"\n注意：{total} 字节超过单包 31 上限，应拆为 ADV + SCAN_RSP")
    print("结构自洽" if ok else "结构异常")
    return 0 if ok else 1


if __name__ == "__main__":
    if len(sys.argv) < 2:
        print(__doc__)
        sys.exit(2)
    if sys.argv[1] == "--file":
        with open(sys.argv[2]) as f:
            sys.exit(parse(f.read()))
    sys.exit(parse(" ".join(sys.argv[1:])))
