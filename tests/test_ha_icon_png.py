#!/usr/bin/env python3
"""The Home Assistant device's icon compiled into hub_daemon (payload/source/ha_icon_png.h) is
docs/images/home_assistant_icon.png, byte for byte. After a change of the image, run this file
with --print and paste the array it prints into the header."""

import os
import re
import sys

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..")
PNG = os.path.join(ROOT, "docs", "images", "home_assistant_icon.png")
HEADER = os.path.join(ROOT, "payload", "source", "ha_icon_png.h")


def main():
    data = open(PNG, "rb").read()
    if "--print" in sys.argv:
        for i in range(0, len(data), 16):
            print("    " + ", ".join("0x%02x" % b for b in data[i:i + 16]) + ",")
        return 0
    text = open(HEADER).read()
    body = text[text.index("{") + 1:text.index("};")]
    compiled = bytes(int(h, 16) for h in re.findall(r"0x([0-9a-fA-F]{2})", body))
    ok = compiled == data and data.startswith(b"\x89PNG\r\n\x1a\n") and len(data) <= 16384
    print("  %s ha_icon_png.h is docs/images/home_assistant_icon.png (%d bytes)" % ("PASS" if ok else "FAIL", len(data)))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
