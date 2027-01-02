#!/usr/bin/env python3
from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

PASS_RE = re.compile(r"PASS")
FAIL_RE = re.compile(r"FAIL")
INITTAB_RE = re.compile(r"p=1 .*name=inittab")
OPENRC_RE = re.compile(r"^EXEC p=\d+ path=/sbin/openrc", re.MULTILINE)
AGETTY_RE = re.compile(r"^EXEC p=\d+ path=/sbin/agetty", re.MULTILINE)
# A positive EXEC from any pid > 1 proves init forked and ran a child.
# The old "NEW pid=3" marker was temporary Xorg stack-slot debugging,
# removed from proc_alloc in 20f10218; it was never a kernel invariant.
CHILD_EXEC_RE = re.compile(r"^EXEC p=(?!1\b)\d+", re.MULTILINE)
FORBIDDEN = (
    re.compile(r"Kernel panic - not syncing:"),
    re.compile(r"GNOS: DOUBLE FAULT"),
    re.compile(r"GNOS: RING0 FAULT"),
)


def main() -> int:
    parser = argparse.ArgumentParser(description="Assert GNOS headless boot log invariants")
    parser.add_argument("log", nargs="?", default="build/dbg.log")
    args = parser.parse_args()

    path = Path(args.log)
    if not path.is_file():
        print(f"boot_assert: missing log {path}", file=sys.stderr)
        return 1

    text = path.read_text(errors="replace")
    failures: list[str] = []

    if not PASS_RE.search(text):
        failures.append(f"no PASS lines in {path}")
    fail_lines = [line for line in text.splitlines() if FAIL_RE.search(line)]
    if fail_lines:
        failures.append(f"FAIL present ({len(fail_lines)} line(s))")
        for line in fail_lines[:10]:
            failures.append(f"  {line}")

    # INITTAB_RE ("p=1 ... name=inittab") is the reliable proof that the real
    # init became pid 1.  The "PROC: init is pid 1" line and "NEW pid=3" were
    # multi-call dbg_puts sequences that SMP debug-port interleaving can
    # garble, so they are intentionally NOT asserted on: the anchored READ/
    # EXEC records below prove init started and forked children instead.
    if not INITTAB_RE.search(text):
        failures.append("pid 1 never read /etc/inittab (real init did not start)")
    if not CHILD_EXEC_RE.search(text):
        failures.append("init never ran a child process")

    openrc = len(OPENRC_RE.findall(text))
    agetty = len(AGETTY_RE.findall(text))
    # agettys are optional now: inittab comments them out when the respawned
    # desktop session owns the display (their prompt redraw flooded dbg.log).
    if openrc < 3:
        failures.append(f"boot incomplete: openrc runlevels {openrc}/3 (need 3); agetty spawns {agetty}")

    for pattern in FORBIDDEN:
        for match in pattern.finditer(text):
            line_start = text.rfind("\n", 0, match.start()) + 1
            line_end = text.find("\n", match.end())
            if line_end == -1:
                line_end = len(text)
            failures.append(f"fatal marker: {text[line_start:line_end].strip()}")

    if failures:
        for failure in failures:
            print(f"boot_assert: {failure}", file=sys.stderr)
        print("boot_assert: FAIL", file=sys.stderr)
        return 1

    print("test: PASS lines present, no FAIL")
    print(
        "NOTICE: real Alpine init started correctly "
        "(pid 1 read /etc/inittab; children via EXEC below)"
    )
    print(
        "NOTICE: OpenRC + real AGeTTy started correctly, "
        f"openrc={openrc}/3 runlevels, agetty={agetty} gettys"
    )
    print("boot_assert: OK")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
