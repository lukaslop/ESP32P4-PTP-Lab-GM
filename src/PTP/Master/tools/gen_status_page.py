#!/usr/bin/env python3
"""Regenerate the embedded page in main/status_page.h from main/index.html.

index.html is the source of truth. Everything in status_page.h outside the
STATUS_PAGE_HTML string literal (header comment, macros, JSON contract) is
kept as-is. A token written as @NAME(ARGS)@ in index.html is emitted as a C
macro concatenated into the string, e.g. @SP_STR(X)@ -> " SP_STR(X) ".

    python3 tools/gen_status_page.py            # rewrite status_page.h
    python3 tools/gen_status_page.py --extract  # status_page.h -> index.html
"""
import ast
import re
import sys
from pathlib import Path

MAIN = Path(__file__).resolve().parent.parent / "main"
HDR = MAIN / "status_page.h"
SRC = MAIN / "index.html"
START = "static const char STATUS_PAGE_HTML[] =\n"
TOKEN = re.compile(r"@([A-Za-z_][A-Za-z0-9_]*\([^)@]*\))@")


def split_header(text):
    i = text.index(START) + len(START)
    j = text.index('"</html>\\n";\n', i) + len('"</html>\\n";\n')
    return text[:i], text[i:j], text[j:]


def c_escape(s):
    return s.replace("\\", "\\\\").replace('"', '\\"').replace("\t", "\\t")


def html_to_c(html):
    out = []
    lines = html.split("\n")
    if lines and lines[-1] == "":
        lines.pop()
    for n, line in enumerate(lines):
        parts, pos = [], 0
        for m in TOKEN.finditer(line):
            parts.append('"' + c_escape(line[pos:m.start()]) + '" ' + m.group(1) + ' ')
            pos = m.end()
        tail = c_escape(line[pos:]) + "\\n"
        lit = "".join(parts) + '"' + tail + '"'
        out.append("    " + lit + (";" if n == len(lines) - 1 else "") + "\n")
    return "".join(out)


def c_to_html(body):
    html = []
    for raw in body.splitlines():
        line = raw.strip().rstrip(";")
        # split into string literals and bare macro tokens
        pieces = re.findall(r'"((?:[^"\\]|\\.)*)"|([A-Za-z_][A-Za-z0-9_]*\([^)]*\))', line)
        s = ""
        for lit, macro in pieces:
            s += ast.literal_eval('"' + lit + '"') if not macro else "@" + macro + "@"
        html.append(s)
    return "".join(html)


def main():
    pre, body, post = split_header(HDR.read_text())
    if "--extract" in sys.argv:
        SRC.write_text(c_to_html(body))
        print(f"wrote {SRC}")
        return
    new = pre + html_to_c(SRC.read_text()) + post
    HDR.write_text(new)
    print(f"wrote {HDR}")


if __name__ == "__main__":
    main()
