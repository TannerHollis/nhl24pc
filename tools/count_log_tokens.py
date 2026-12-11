# SPDX-FileCopyrightText: Copyright 2026 nhl24pc contributors
# SPDX-License-Identifier: GPL-2.0-or-later
"""Counts token-shaped text in logs. Prints counts only, never the text.

  python count_log_tokens.py <file or folder> [...]

Exit code 0: none found. 1: some found. 2: nothing to read.
"""
import base64
import pathlib
import re
import sys

KINDS = {
    "jwt": re.compile(rb"(?<![A-Za-z0-9])eyJ[A-Za-z0-9_-]{10,}"),
    "auth code": re.compile(rb"AUTHEN\d*(?::|%3[Aa])(?!\(hidden)[A-Za-z0-9_\-+/=.%]{8,}"),
    "named value": re.compile(
        rb"(?:access|refresh|id|session|auth)[_-]?token(?:[\"'\\ ]{0,4})(?:=|:|%3[Dd])[\"'\\ ]{0,4}"
        rb"(?!\(hidden)[A-Za-z0-9_\-+/=.%]{12,}", re.I),
    "password": re.compile(rb"passw(?:or)?d[\"'\\ ]{0,4}[=:][\"'\\ ]{0,4}(?!\(hidden)[^\s\"'&,]{4,}", re.I),
    "bearer": re.compile(rb"Bearer (?!\(hidden)[A-Za-z0-9_\-+/=.]{16,}"),
}
RUN = re.compile(rb"[A-Za-z0-9+/_-]{40,}={0,2}")
VALUE = re.compile(rb'(?:access|refresh|id)Token:\s+\{|\bcode:\s+\{|ps4Ticket:\s+\{', re.I)


def encoded(run: bytes) -> bool:
    for skip in range(4):
        part = run[skip:].rstrip(b"=").replace(b"-", b"+").replace(b"_", b"/")
        part = part[: len(part) // 4 * 4]
        try:
            text = base64.b64decode(part)
        except ValueError:
            continue
        if b"eyJ" in text or b"AUTHEN" in text or b"ZXlK" in text:
            return True
    return False


def count(data: bytes) -> dict:
    found = {name: len(rx.findall(data)) for name, rx in KINDS.items()}
    found["encoded"] = sum(1 for m in RUN.finditer(data)
                           if b"eyJ" not in m.group() and encoded(m.group()))
    lines = data.split(b"\n")
    found["value line"] = sum(
        1 for a, b in zip(lines, lines[1:])
        if VALUE.search(a) and re.search(rb'value: "(?!\(hidden)[^"]+"', b) and b"AUTHEN" not in b
        and b"eyJ" not in b)
    return found


def main() -> int:
    files = []
    for arg in sys.argv[1:]:
        p = pathlib.Path(arg)
        files += sorted(f for f in p.rglob("*") if f.suffix in (".log", ".txt", ".csv")) if p.is_dir() else [p]
    if not files:
        print(__doc__)
        return 2
    total = 0
    for f in files:
        found = {k: n for k, n in count(f.read_bytes()).items() if n}
        total += sum(found.values())
        print(f"{f}: " + (", ".join(f"{k} {n}" for k, n in found.items()) or "0"))
    print(f"TOTAL {total} in {len(files)} files")
    return 1 if total else 0


sys.exit(main())
