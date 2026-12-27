#!/usr/bin/env python3
"""Turns web/ into a C source file: embed.py <web dir> <out.c>"""
import hashlib
import pathlib
import sys

TYPES = {
    ".html": "text/html; charset=utf-8",
    ".css": "text/css; charset=utf-8",
    ".js": "text/javascript; charset=utf-8",
    ".png": "image/png",
    ".svg": "image/svg+xml",
    ".webmanifest": "application/manifest+json",
}

web, out = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2])
files = sorted(p for p in web.iterdir() if p.suffix in TYPES)
build = hashlib.sha256(b"".join(p.read_bytes() for p in files)).hexdigest()[:12]

code = ['#include "app.h"', ""]
table = []
for i, p in enumerate(files):
    # The service worker names its cache after the build so updates replace it.
    data = p.read_bytes().replace(b"__BUILD__", build.encode())
    code.append(f"static const unsigned char f{i}[] = {{")
    for at in range(0, len(data), 24):
        code.append(",".join(map(str, data[at : at + 24])) + ",")
    code.append("};")
    etag = hashlib.sha256(data).hexdigest()[:16]
    table.append(f'    {{"/{p.name}", "{TYPES[p.suffix]}", f{i}, sizeof f{i}, "\\"{etag}\\""}},')
code += ["", "const Asset g_assets[] = {", *table, "};"]
code.append("const size_t g_asset_count = sizeof g_assets / sizeof *g_assets;")
out.parent.mkdir(parents=True, exist_ok=True)
out.write_text("\n".join(code) + "\n")
