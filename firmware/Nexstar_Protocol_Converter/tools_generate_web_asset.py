#!/usr/bin/env python3
"""Generate the compressed full Web UI from the streamed page source.

The ESP32 serves the generated asset with one response instead of issuing a
large sequence of chunked writes from the HTTP callback.  The saved STA
password is intentionally omitted; the UI still accepts a new value and the
status endpoint repopulates non-secret settings.
"""

import ast
import gzip
import re
from pathlib import Path


ROOT = Path(__file__).resolve().parent
SOURCE = ROOT / "Nexstar_Protocol_Converter.ino"
OUTPUT = ROOT / "web_ui_asset.h"


def decode_cpp_string(raw: str) -> str:
    return ast.literal_eval('"' + raw + '"')


def extract_page() -> bytes:
    source = SOURCE.read_text(encoding="utf-8")
    start = source.index("void sendWebPage()")
    end = source.index("void handleLogsPage()", start)
    block = source[start:end]
    chunks = []
    for line in block.splitlines():
        if "server.sendContent(F(\"" in line:
            match = re.search(r'server\.sendContent\(F\("((?:\\.|[^"\\])*)"\)\);', line)
            if not match:
                raise RuntimeError(f"Unable to parse UI chunk: {line[:120]}")
            chunks.append(decode_cpp_string(match.group(1)))
        elif "server.sendContent(FW_NAME);" in line:
            match = re.search(r'FW_NAME\s*=\s*"([^"]+)"', source)
            if not match:
                raise RuntimeError("FW_NAME declaration not found")
            chunks.append(match.group(1))
        elif "server.sendContent(FW_VERSION);" in line:
            match = re.search(r'FW_VERSION\s*=\s*"([^"]+)"', source)
            if not match:
                raise RuntimeError("FW_VERSION declaration not found")
            chunks.append(match.group(1))
        elif "server.sendContent(htmlEscape(staPass));" in line:
            continue

    page = "".join(chunks)
    if not page.startswith("<!doctype html>") or not page.endswith("</html>"):
        raise RuntimeError("Generated UI does not have a complete HTML document")
    return page.encode("utf-8")


def emit_header(data: bytes) -> None:
    compressed = gzip.compress(data, compresslevel=9, mtime=0)
    lines = []
    for offset in range(0, len(compressed), 16):
        lines.append("  " + ", ".join(f"0x{value:02x}" for value in compressed[offset:offset + 16]) + ",")
    header = """#pragma once

#include <Arduino.h>

// Generated from Nexstar_Protocol_Converter.ino.
// Do not edit manually; rerun tools_generate_web_asset.py.
static const uint8_t WEB_UI_GZIP[] PROGMEM = {{
{bytes}
}};
static const size_t WEB_UI_GZIP_SIZE = sizeof(WEB_UI_GZIP);
""".format(bytes="\n".join(lines))
    OUTPUT.write_text(header, encoding="utf-8", newline="\n")
    print(f"source_bytes={len(data)} gzip_bytes={len(compressed)} output={OUTPUT}")


if __name__ == "__main__":
    emit_header(extract_page())
