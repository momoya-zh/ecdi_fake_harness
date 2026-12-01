#!/usr/bin/env python
# Parse MSVC linker .map files (Publics + Static symbols) to resolve crash RVAs/VAs.
import argparse
import bisect
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DEFAULT_MAP = ROOT / "gui" / "build" / "harness_gui.map"

_BASE_RE = re.compile(r"Preferred load address is\s+([0-9a-fA-F]+)")
_SYM_RE = re.compile(r"^\s*[0-9a-fA-F]{4}:[0-9a-fA-F]+\s+(\S+)\s+([0-9a-fA-F]{8,16})\s+(.*)$")


def parse_map(map_path: Path):
    text = map_path.read_text(encoding="utf-8", errors="replace")
    base = None
    symbols = []  # (rva, name, obj)
    in_syms = False

    for line in text.splitlines():
        if base is None:
            m_base = _BASE_RE.search(line)
            if m_base:
                base = int(m_base.group(1), 16)
                continue
        if "Publics by Value" in line or "Static symbols" in line:
            in_syms = True
            continue
        if in_syms:
            m = _SYM_RE.match(line)
            if m and base is not None:
                name = m.group(1)
                va = int(m.group(2), 16)
                obj = m.group(3).strip()
                if va >= base:
                    symbols.append((va - base, name, obj))

    if base is None:
        raise ValueError(f"Preferred load address not found in {map_path}")
    symbols.sort(key=lambda item: item[0])
    rvas = [s[0] for s in symbols]
    return base, rvas, symbols


def parse_addr(token: str, base: int) -> int:
    s = token.strip()
    if "+" in s:
        s = s.split("+", 1)[1].strip()
    val = int(s, 16) if s.lower().startswith("0x") else int(s, 16)
    if val >= base:
        return val - base
    return val


def resolve_rva(rva: int, rvas: list[int], symbols: list[tuple[int, str, str]]):
    idx = bisect.bisect_right(rvas, rva) - 1
    if idx < 0:
        return None
    sym_rva, name, obj = symbols[idx]
    return sym_rva, name, rva - sym_rva, obj


def run_self_test(map_path: Path) -> int:
    base, rvas, symbols = parse_map(map_path)
    if len(symbols) <= 1000:
        print(f"FAIL: expected >1000 symbols, got {len(symbols)}", file=sys.stderr)
        return 1
    required = ("SnapshotRows", "RebuildUi", "RebuildTranscriptView")
    for needle in required:
        matches = [s for s in symbols if needle in s[1]]
        if not matches:
            print(f"FAIL: symbol {needle!r} not found in {map_path}", file=sys.stderr)
            return 1
        sym_rva, sym_name, _obj = matches[0]
        res = resolve_rva(sym_rva + 0x10, rvas, symbols)
        if res is None or res[1] != sym_name or res[2] != 0x10:
            print(f"FAIL: round-trip mismatch for {sym_name}: got {res}", file=sys.stderr)
            return 1
    print(f"SELF-TEST PASS: base=0x{base:X} symbols={len(symbols)} checked={list(required)}")
    return 0


def main():
    parser = argparse.ArgumentParser(description="Resolve crash addresses using MSVC .map file")
    parser.add_argument("--map", default=str(DEFAULT_MAP), help="Path to harness_gui.map")
    parser.add_argument("--self-test", action="store_true", help="Verify .map parsing & symbol round-trip")
    parser.add_argument("addrs", nargs="*", help="Hex RVA, VA, or module+0xRVA (e.g. 0x2410 harness_gui.exe+0xA533)")
    args = parser.parse_args()

    map_path = Path(args.map)
    if not map_path.exists():
        print(f"MISSING MAP: {map_path}", file=sys.stderr)
        return 2

    if args.self_test:
        return run_self_test(map_path)

    if not args.addrs:
        parser.print_help()
        return 2

    base, rvas, symbols = parse_map(map_path)
    for tok in args.addrs:
        rva = parse_addr(tok, base)
        res = resolve_rva(rva, rvas, symbols)
        if res is None:
            print(f"{tok} -> RVA 0x{rva:X} -> (before first symbol)")
        else:
            _srva, name, off, obj = res
            print(f"{tok} -> RVA 0x{rva:X} -> {name} + 0x{off:X} ({obj})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
