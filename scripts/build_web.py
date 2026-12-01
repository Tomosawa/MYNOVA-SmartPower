#!/usr/bin/env python3
"""
MYNOVA-SmartPower v2 Web UI Builder (Zero-dependency Python 3)

Bundles web/index.html + local CSS/JS assets into a single minified HTML
document, compresses it with gzip level 9 (deterministic mtime=0), computes
a 16-hex SHA-256 ETag, and generates include/WebAssets.h (PROGMEM byte array).
"""

import gzip
import hashlib
import os
import re
import struct
import sys
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
WEB_DIR = ROOT / "web"
INDEX_HTML = WEB_DIR / "index.html"
OUT_HEADER = ROOT / "include" / "WebAssets.h"
MAX_GZIP_BYTES = 34 * 1024  # Hard cap 34 KB (bilingual UI + WiFi console & crash view + page guides)


def minify_css(css: str) -> str:
    # Strip block comments
    css = re.sub(r"/\*.*?\*/", "", css, flags=re.S)
    # Collapse runs of whitespace to single spaces
    css = re.sub(r"\s+", " ", css).strip()
    # Remove spaces around safe CSS structural delimiters
    css = re.sub(r"\s*([{}:;,>~])\s*", r"\1", css)
    # Restore space after comma inside color-mix/rgba isn't needed, but keep space before !important
    css = css.replace(";}", "}")
    return css


def minify_js(js: str) -> str:
    """
    Token-aware conservative JS minifier:
    - Preserves single/double strings, nested template literals (${...} brace stacks),
      and regex literals verbatim.
    - Strips // line comments and /* */ block comments.
    - Strips leading/trailing whitespace on each line and removes blank lines.
    - Collapses horizontal whitespace outside literals while preserving newlines (100% ASI-safe).
    """
    out = []
    i = 0
    n = len(js)
    # Track last non-whitespace char/token to disambiguate regex literal vs division
    prev_non_ws = ""
    prev_word = ""
    saw_ws = False
    regex_prev_chars = set("([{:;,=!&|?+-*%^~<>")
    regex_prev_words = {
        "return", "case", "throw", "in", "of", "typeof", "void",
        "delete", "new", "else", "do", "yield", "await",
    }
    # Stack of nested template literals: each frame is {"in_tpl": bool, "brace_depth": int}
    tpl_stack = []

    def is_ident_char(ch: str) -> bool:
        return ch.isalnum() or ch in ("_", "$")

    def update_prev(ch: str):
        nonlocal prev_non_ws, prev_word, saw_ws
        if is_ident_char(ch):
            prev_word = ch if saw_ws else (prev_word + ch)
            saw_ws = False
        elif not ch.isspace():
            prev_word = ""
            saw_ws = False
        if not ch.isspace():
            prev_non_ws = ch

    while i < n:
        c = js[i]

        # Raw text inside a template literal (not inside an active ${...} expression)
        if tpl_stack and tpl_stack[-1]["in_tpl"]:
            if c == "\\" and i + 1 < n:
                out.append(c)
                out.append(js[i + 1])
                i += 2
                continue
            if c == "`":
                out.append(c)
                tpl_stack.pop()
                prev_non_ws = "`"
                prev_word = ""
                saw_ws = False
                i += 1
                continue
            if c == "$" and i + 1 < n and js[i + 1] == "{":
                out.append("${")
                tpl_stack[-1]["in_tpl"] = False
                tpl_stack[-1]["brace_depth"] = 0
                prev_non_ws = "{"
                prev_word = ""
                saw_ws = False
                i += 2
                continue
            out.append(c)
            i += 1
            continue

        # Line comment
        if c == "/" and i + 1 < n and js[i + 1] == "/":
            i += 2
            while i < n and js[i] != "\n":
                i += 1
            saw_ws = True
            continue

        # Block comment
        if c == "/" and i + 1 < n and js[i + 1] == "*":
            i += 2
            had_nl = False
            while i + 1 < n and not (js[i] == "*" and js[i + 1] == "/"):
                if js[i] == "\n":
                    had_nl = True
                i += 1
            i += 2
            saw_ws = True
            if had_nl:
                while out and out[-1] == " ":
                    out.pop()
                if out and out[-1] != "\n":
                    out.append("\n")
            elif out and is_ident_char(out[-1]) and i < n and is_ident_char(js[i]):
                out.append(" ")
            continue

        # Single or double quoted string literal
        if c in ("'", '"'):
            quote = c
            out.append(c)
            update_prev(c)
            i += 1
            while i < n:
                ch = js[i]
                out.append(ch)
                if ch == "\\" and i + 1 < n:
                    i += 1
                    out.append(js[i])
                elif ch == quote:
                    update_prev(ch)
                    i += 1
                    break
                i += 1
            continue

        # Template literal start (including nested inside ${...})
        if c == "`":
            out.append(c)
            tpl_stack.append({"in_tpl": True, "brace_depth": 0})
            prev_non_ws = "`"
            prev_word = ""
            saw_ws = False
            i += 1
            continue

        # Brace depth tracking inside ${...} template expressions
        if c == "{" and tpl_stack:
            tpl_stack[-1]["brace_depth"] += 1
            out.append(c)
            update_prev(c)
            i += 1
            continue

        if c == "}" and tpl_stack:
            if tpl_stack[-1]["brace_depth"] == 0:
                out.append(c)
                tpl_stack[-1]["in_tpl"] = True
                prev_non_ws = "}"
                prev_word = ""
                saw_ws = False
                i += 1
                continue
            tpl_stack[-1]["brace_depth"] -= 1
            out.append(c)
            update_prev(c)
            i += 1
            continue

        # Regex literal heuristic
        if c == "/" and (prev_non_ws == "" or prev_non_ws in regex_prev_chars or prev_word in regex_prev_words):
            out.append(c)
            i += 1
            in_class = False
            while i < n:
                ch = js[i]
                out.append(ch)
                if ch == "\\" and i + 1 < n:
                    i += 1
                    out.append(js[i])
                elif ch == "[":
                    in_class = True
                elif ch == "]":
                    in_class = False
                elif ch == "/" and not in_class:
                    i += 1
                    while i < n and js[i].isalpha():
                        out.append(js[i])
                        i += 1
                    prev_non_ws = "/"
                    prev_word = ""
                    saw_ws = False
                    break
                elif ch == "\n":
                    i += 1
                    break
                i += 1
            continue

        # Whitespace handling
        if c in (" ", "\t", "\r"):
            saw_ws = True
            # Look ahead to next non-horizontal-ws char
            j = i + 1
            while j < n and js[j] in (" ", "\t", "\r"):
                j += 1
            nxt = js[j] if j < n else ""
            prev_ch = out[-1] if out else ""
            tight = set("{}()[];,=?:&|<>!")
            if (
                prev_ch
                and prev_ch not in (" ", "\n")
                and nxt
                and nxt != "\n"
                and not (prev_ch in tight or nxt in tight)
            ):
                out.append(" ")
            i = j
            continue

        if c == "\n":
            saw_ws = True
            while out and out[-1] == " ":
                out.pop()
            if out and out[-1] != "\n":
                out.append("\n")
            i += 1
            continue

        out.append(c)
        update_prev(c)
        i += 1

    if tpl_stack:
        raise RuntimeError("Unterminated template literal in JS")

    while out and out[-1] in (" ", "\n"):
        out.pop()
    return "".join(out)


def minify_html_shell(html: str) -> str:
    # Protect <style> and <script> blocks from HTML whitespace collapsing
    blocks = []

    def stash(m):
        idx = len(blocks)
        blocks.append(m.group(0))
        return f"__BLK_{idx}__"

    html = re.sub(r"<(style|script)\b[^>]*>.*?</\1>", stash, html, flags=re.S | re.I)
    # Strip HTML comments
    html = re.sub(r"<!--.*?-->", "", html, flags=re.S)
    # Collapse inter-line whitespace between tags while preserving intentional horizontal inline spaces
    html = re.sub(r">\s*\n\s*<", "><", html)
    html = re.sub(r"\s{2,}", " ", html).strip()

    for idx, content in enumerate(blocks):
        html = html.replace(f"__BLK_{idx}__", content)
    return html


def bundle_html(index_path: Path) -> str:
    base_dir = index_path.parent
    html = index_path.read_text(encoding="utf-8")

    # Inline local <link rel="stylesheet" href="...">
    def inline_css(m):
        href = m.group(1)
        if href.startswith(("http://", "https://", "//", "data:")):
            raise RuntimeError(f"External stylesheet not allowed: {href}")
        css_path = (base_dir / href).resolve()
        css_raw = css_path.read_text(encoding="utf-8")
        return f"<style>{minify_css(css_raw)}</style>"

    html = re.sub(
        r'<link\s+[^>]*rel=["\']stylesheet["\'][^>]*href=["\']([^"\']+)["\'][^>]*/?>',
        inline_css,
        html,
        flags=re.I,
    )

    # Inline local <script src="..."></script>
    def inline_js(m):
        src = m.group(1)
        if src.startswith(("http://", "https://", "//")):
            raise RuntimeError(f"External script not allowed: {src}")
        js_path = (base_dir / src).resolve()
        js_raw = js_path.read_text(encoding="utf-8")
        return f"<script>{minify_js(js_raw)}</script>"

    html = re.sub(
        r'<script\s+[^>]*src=["\']([^"\']+)["\'][^>]*>\s*</script>',
        inline_js,
        html,
        flags=re.I,
    )

    bundled = minify_html_shell(html)

    # Guard against accidental external URLs (allow XMLNS http://www.w3.org/2000/svg)
    sanitized = bundled.replace("http://www.w3.org/2000/svg", "")
    ext = re.findall(r"https?://[^\s\"'<>]+", sanitized)
    if ext:
        raise RuntimeError(f"External URLs found in bundled HTML: {ext}")

    return bundled


def generate_header(gz_bytes: bytes, etag_hex: str, raw_len: int) -> str:
    lines = [
        "#pragma once",
        "// Auto-generated by scripts/build_web.py — DO NOT EDIT MANUALLY",
        f"// Raw minified HTML: {raw_len} bytes | Gzipped (-9): {len(gz_bytes)} bytes",
        "#include <stddef.h>",
        "#include <stdint.h>",
        "#if defined(__has_include)",
        "#  if __has_include(<pgmspace.h>)",
        "#    include <pgmspace.h>",
        "#  elif __has_include(<avr/pgmspace.h>)",
        "#    include <avr/pgmspace.h>",
        "#  endif",
        "#endif",
        "#ifndef PROGMEM",
        "#  define PROGMEM",
        "#endif",
        "",
        f'static const char WEB_INDEX_ETAG[] = "\\"{etag_hex}\\"";',
        f"static const size_t WEB_INDEX_HTML_GZ_LEN = {len(gz_bytes)};",
        "static const uint8_t WEB_INDEX_HTML_GZ[] PROGMEM = {",
    ]
    per_line = 16
    for off in range(0, len(gz_bytes), per_line):
        chunk = gz_bytes[off : off + per_line]
        hex_vals = ", ".join(f"0x{b:02x}" for b in chunk)
        suffix = "," if off + per_line < len(gz_bytes) else ""
        lines.append(f"  {hex_vals}{suffix}")
    lines.append("};")
    lines.append("")
    return "\n".join(lines)


def compress_gzip_deterministic(raw_bytes: bytes) -> bytes:
    """
    Produce an RFC 1952 gzip stream (level 9) that is byte-for-byte identical
    across macOS, Linux, and Windows.

    Python 3.12+ gzip.compress(..., mtime=0) delegates to zlib's wbits=31
    header generator, which embeds zlib's platform-specific OS_CODE byte
    (0x13 on macOS, 0x03 on Linux, etc.) at offset 9. Constructing the
    10-byte RFC 1952 header explicitly with MTIME=0, XFL=0x02 (max compression),
    and OS=0xFF (unknown) eliminates OS-dependent header drift.
    """
    header = b"\x1f\x8b\x08\x00\x00\x00\x00\x00\x02\xff"
    co = zlib.compressobj(level=9, method=zlib.DEFLATED, wbits=-15)
    deflated = co.compress(raw_bytes) + co.flush()
    trailer = struct.pack(
        "<II",
        zlib.crc32(raw_bytes) & 0xFFFFFFFF,
        len(raw_bytes) & 0xFFFFFFFF,
    )
    gz_bytes = header + deflated + trailer
    if gzip.decompress(gz_bytes) != raw_bytes:
        raise RuntimeError("Gzip round-trip verification failed")
    return gz_bytes


def build(write_debug_html: bool = False) -> tuple[int, int, str]:
    bundled = bundle_html(INDEX_HTML)
    raw_bytes = bundled.encode("utf-8")
    gz_bytes = compress_gzip_deterministic(raw_bytes)
    etag_hex = hashlib.sha256(gz_bytes).hexdigest()[:16]

    if len(gz_bytes) > MAX_GZIP_BYTES:
        raise RuntimeError(
            f"Gzipped Web UI too large: {len(gz_bytes)} B > {MAX_GZIP_BYTES} B limit"
        )

    OUT_HEADER.parent.mkdir(parents=True, exist_ok=True)
    header_text = generate_header(gz_bytes, etag_hex, len(raw_bytes))
    if not OUT_HEADER.exists() or OUT_HEADER.read_text(encoding="utf-8") != header_text:
        OUT_HEADER.write_text(header_text, encoding="utf-8")

    if write_debug_html:
        (WEB_DIR / ".dist_index.html").write_text(bundled, encoding="utf-8")

    return len(raw_bytes), len(gz_bytes), etag_hex


def main() -> int:
    write_dbg = "--emit-html" in sys.argv
    raw_len, gz_len, etag = build(write_debug_html=write_dbg)
    ratio = (1.0 - gz_len / raw_len) * 100.0 if raw_len else 0.0
    print(f"[build_web] raw={raw_len} B, gzip={gz_len} B ({gz_len/1024:.2f} KB, -{ratio:.1f}%), etag=\"{etag}\"")
    print(f"[build_web] wrote {os.path.relpath(OUT_HEADER, ROOT)}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
