#!/usr/bin/env python3
"""Configure OpenCore EFI with the standalone XeGfxSafe.efi single-boot escape entry.

- Copies XeGfxSafe.efi to EFI/OC/Tools/XeGfxSafe.efi (never overwrites NullMothSafe.efi).
- Appends 'XeGfx: Start once without Intel GPU Metal' to Misc.Tools (idempotent).
- Ensures NVRAM.Delete[AppleBoot] contains 'boot-args' so -xegfxoff auto-clears on next boot.
- Optionally ensures xegfx=1 and -xeintelfbnoguard are present in boot-args.
"""

import argparse
from pathlib import Path
import plistlib
import shutil
import subprocess
import sys
import tempfile

APPLE_BOOT = '7C436110-AB2A-4BBB-A880-FE41995C9F82'
TOOL_PATH = 'XeGfxSafe.efi'
TOOL_ENTRY = {
    'Arguments': '',
    'Auxiliary': False,
    'Comment': 'XeGfx: start macOS once without Intel GPU Metal (-xegfxoff)',
    'Enabled': True,
    'Flavour': 'Auto',
    'FullNvramAccess': True,
    'Name': 'XeGfx: Start once without Intel GPU Metal',
    'Path': TOOL_PATH,
    'RealPath': False,
    'TextMode': True,
}


def find_default_efi():
    here = Path(__file__).resolve().parent
    candidates = [
        here / 'efi' / TOOL_PATH,
        here.parent / 'efi' / 'xegfx-safe' / TOOL_PATH,
    ]
    for p in candidates:
        if p.is_file():
            return p
    return None


def configure_oc_dir(oc_dir: Path, efi_src: Path, ensure_boot_args: bool, remove: bool, dry_run: bool):
    plist_path = oc_dir / 'config.plist'
    tools_dir = oc_dir / 'Tools'
    if not plist_path.is_file():
        raise SystemExit(f'STOP: config.plist not found in {oc_dir}')

    raw = plist_path.read_bytes()
    cfg = plistlib.loads(raw)
    tools = cfg.setdefault('Misc', {}).setdefault('Tools', [])

    if remove:
        before = len(tools)
        tools[:] = [t for t in tools if t.get('Path') != TOOL_PATH]
        removed_entry = before - len(tools)
        target_efi = tools_dir / TOOL_PATH
        if dry_run:
            print(f'[dry-run] Would remove {removed_entry} XeGfxSafe.efi tool entry and {target_efi}')
            return
        tmp = plist_path.with_name('.config.plist.xegfx-tmp')
        try:
            with tmp.open('wb') as f:
                plistlib.dump(cfg, f, sort_keys=False)
            subprocess.run(['plutil', '-lint', str(tmp)], check=True)
            tmp.replace(plist_path)
        finally:
            tmp.unlink(missing_ok=True)
        if target_efi.is_file():
            target_efi.unlink()
        print(f'Removed {removed_entry} XeGfxSafe.efi entry and tool binary (NullMoth entries untouched).')
        return

    if not efi_src or not efi_src.is_file():
        raise SystemExit(f'STOP: {TOOL_PATH} not found (pass --efi-tool <path>)')

    updated_tool = False
    for idx, entry in enumerate(tools):
        if entry.get('Path') == TOOL_PATH:
            tools[idx] = dict(TOOL_ENTRY)
            updated_tool = True
            break
    if not updated_tool:
        tools.append(dict(TOOL_ENTRY))

    # Ensure NVRAM.Delete clears boot-args on each cold boot so -xegfxoff is single-boot only.
    nvram = cfg.setdefault('NVRAM', {})
    del_list = nvram.setdefault('Delete', {}).setdefault(APPLE_BOOT, [])
    if 'boot-args' not in del_list:
        del_list.append('boot-args')

    if ensure_boot_args:
        add_apple = nvram.setdefault('Add', {}).setdefault(APPLE_BOOT, {})
        args = add_apple.get('boot-args', '').split()
        args = [a for a in args if a != '-xegfxoff']
        for tok in ('xegfx=1', '-xeintelfbnoguard'):
            if tok not in args:
                args.append(tok)
        add_apple['boot-args'] = ' '.join(args)

    if dry_run:
        print(f'[dry-run] Target OC dir: {oc_dir}')
        print(f'[dry-run] Would install: {tools_dir / TOOL_PATH} (from {efi_src})')
        print(f'[dry-run] Misc.Tools count: {len(tools)} (NullMothSafe entries preserved)')
        print(f'[dry-run] boot-args: {cfg["NVRAM"]["Add"][APPLE_BOOT].get("boot-args", "")}')
        return

    tools_dir.mkdir(parents=True, exist_ok=True)
    target_efi = tools_dir / TOOL_PATH
    shutil.copy2(efi_src, target_efi)

    tmp = plist_path.with_name('.config.plist.xegfx-tmp')
    try:
        with tmp.open('wb') as f:
            plistlib.dump(cfg, f, sort_keys=False)
        subprocess.run(['plutil', '-lint', str(tmp)], check=True)
        tmp.replace(plist_path)
    finally:
        tmp.unlink(missing_ok=True)

    if target_efi.read_bytes() != efi_src.read_bytes():
        raise SystemExit('STOP: byte verification failed for XeGfxSafe.efi')
    print(f'OK: installed {target_efi} and updated {plist_path} (NullMoth entries untouched).')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    group = parser.add_mutually_exclusive_group(required=True)
    group.add_argument('--oc-dir', type=Path, help='Path to mounted EFI/OC directory')
    group.add_argument('--esp-uuid', help='GPT UUID of the ESP partition to mount temporarily')
    parser.add_argument('--efi-tool', type=Path, default=None, help='Path to XeGfxSafe.efi')
    parser.add_argument('--no-boot-args', action='store_true',
                        help='Do not add xegfx=1 -xeintelfbnoguard to boot-args')
    parser.add_argument('--remove', action='store_true',
                        help='Remove XeGfxSafe.efi and its Misc.Tools entry')
    parser.add_argument('--dry-run', action='store_true', help='Show planned changes without writing')
    args = parser.parse_args()

    efi_src = args.efi_tool or find_default_efi()

    if args.oc_dir:
        configure_oc_dir(args.oc_dir, efi_src, not args.no_boot_args, args.remove, args.dry_run)
        return

    mnt = Path(tempfile.mkdtemp(prefix='xegfx-esp.'))
    try:
        subprocess.run(['diskutil', 'mount', '-mountPoint', str(mnt), args.esp_uuid], check=True)
        configure_oc_dir(mnt / 'EFI' / 'OC', efi_src, not args.no_boot_args, args.remove, args.dry_run)
    finally:
        subprocess.run(['diskutil', 'unmount', str(mnt)], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        try:
            mnt.rmdir()
        except OSError:
            pass


if __name__ == '__main__':
    main()
