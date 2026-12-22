#!/usr/bin/env python3
"""Redirect sceKernelApr* imports from libkernel to libSceAmpr in a PS5 fake-SELF eboot.bin.

On PS5 firmware (e.g. 14.10) where sceKernelMprotect denies inline patching of
libkernel text, pair this script with the Varringard/ampr-emu-ng build of
libSceAmpr.sprx (which exports all sceKernelApr* symbols directly).

Usage:
    python3 tools/patch_eboot_apr.py path/to/eboot.bin [--dry-run] [--no-backup]
"""
import argparse
import base64
import hashlib
from pathlib import Path
import re
import shutil
import sys

NID_SALT = bytes.fromhex("518D64A635DED8C1E6B039B1C3E55230")

APR_SYMBOLS = [
    "sceKernelAprResolveFilepathsToIds",
    "sceKernelAprResolveFilepathsToIdsAndFileSizes",
    "sceKernelAprResolveFilepathsWithPrefixToIds",
    "sceKernelAprResolveFilepathsWithPrefixToIdsAndFileSizes",
    "sceKernelAprResolveFilepathsToIdsForEach",
    "sceKernelAprResolveFilepathsToIdsAndFileSizesForEach",
    "sceKernelAprResolveFilepathsWithPrefixToIdsForEach",
    "sceKernelAprResolveFilepathsWithPrefixToIdsAndFileSizesForEach",
    "sceKernelAprGetFileSize",
    "sceKernelAprGetFileStat",
    "sceKernelAprSubmitCommandBuffer",
    "sceKernelAprSubmitCommandBuffer_TEST",
    "sceKernelAprSubmitCommandBufferAndGetResult",
    "sceKernelAprSubmitCommandBufferAndGetResult_TEST",
    "sceKernelAprSubmitCommandBufferAndGetId",
    "sceKernelAprWaitCommandBuffer",
    "sceKernelWaitCommandBufferCompletion",
]

AMPR_PROBES = [
    "sceAmprCommandBufferConstructor",
    "sceAmprCommandBufferReset",
    "sceAmprCommandBufferSetBuffer",
    "sceAmprAprCommandBufferConstructor",
    "sceAmprAprCommandBufferReadFile",
    "sceAmprAmmCommandBufferConstructor",
]


def compute_nid(name: str) -> str:
    digest = hashlib.sha1(name.encode("ascii") + NID_SALT).digest()
    return base64.b64encode(digest[:8][::-1]).decode("ascii").rstrip("=").replace("/", "-")


def find_ampr_suffix(data: bytes) -> tuple[str, str]:
    for probe in AMPR_PROBES:
        nid = compute_nid(probe).encode("ascii")
        m = re.search(re.escape(nid) + rb"#([^#\x00]+)#([^#\x00]+)\x00", data)
        if m:
            return m.group(1).decode("ascii"), m.group(2).decode("ascii")
    raise RuntimeError(
        "Could not find an existing libSceAmpr import in this binary. "
        "It may not use AMPR/libSceAmpr directly."
    )


def patch_file(path: Path, dry_run: bool = False, backup: bool = True) -> int:
    data = bytearray(path.read_bytes())
    ampr_lib, ampr_mod = find_ampr_suffix(data)
    target_suffix = f"#{ampr_lib}#{ampr_mod}".encode("ascii")
    print(f"Detected libSceAmpr import suffix: {target_suffix.decode('ascii')}")

    patched = 0
    already = 0
    for sym in APR_SYMBOLS:
        nid = compute_nid(sym).encode("ascii")
        pat = re.compile(re.escape(nid) + rb"#([^#\x00]+)#([^#\x00]+)\x00")
        for m in list(pat.finditer(data)):
            old_suffix = f"#{m.group(1).decode('ascii')}#{m.group(2).decode('ascii')}".encode("ascii")
            if old_suffix == target_suffix:
                already += 1
                print(f"  [ok]    {sym} already points to libSceAmpr ({old_suffix.decode('ascii')})")
                continue
            if len(old_suffix) != len(target_suffix):
                print(
                    f"  [skip]  {sym}: suffix length mismatch "
                    f"({old_suffix.decode('ascii')} vs {target_suffix.decode('ascii')})",
                    file=sys.stderr,
                )
                continue
            start = m.start() + len(nid)
            end = start + len(target_suffix)
            data[start:end] = target_suffix
            patched += 1
            print(
                f"  [patch] {sym} @ 0x{m.start():x}: "
                f"{old_suffix.decode('ascii')} -> {target_suffix.decode('ascii')}"
            )

    if patched == 0:
        if already > 0:
            print("Nothing to patch (already patched).")
        else:
            print("No sceKernelApr* imports found in this binary.")
        return 0

    if dry_run:
        print(f"Dry run complete: would patch {patched} import(s).")
        return patched

    if backup:
        bak = path.with_name(path.name + ".orig")
        if not bak.exists():
            shutil.copy2(path, bak)
            print(f"Backup saved: {bak}")
        else:
            print(f"Backup already exists, leaving untouched: {bak}")

    path.write_bytes(data)
    print(f"Patched {patched} import(s) in {path}.")
    return patched


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Redirect sceKernelApr* imports from libkernel to libSceAmpr."
    )
    parser.add_argument("target", type=Path, help="Path to PS5 eboot.bin (fake SELF)")
    parser.add_argument("--dry-run", action="store_true", help="Report changes without writing")
    parser.add_argument("--no-backup", action="store_true", help="Do not create .orig backup")
    args = parser.parse_args()
    if not args.target.is_file():
        print(f"File not found: {args.target}", file=sys.stderr)
        return 1
    try:
        patch_file(args.target, dry_run=args.dry_run, backup=not args.no_backup)
    except Exception as exc:
        print(f"Error: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
