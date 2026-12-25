#!/usr/bin/env python3
"""Assemble the full WTLIntelGfx-185h-hybrid release tarball (pkgroot/ layout)."""

import argparse
from pathlib import Path
import shutil
import subprocess
import tempfile

REPO = Path(__file__).resolve().parent.parent
PKG = REPO / 'package'
DEFAULT_SRC = Path('/')


def copy_tree(src: Path, dst: Path):
    if dst.exists():
        shutil.rmtree(dst)
    dst.parent.mkdir(parents=True, exist_ok=True)
    subprocess.run(['cp', '-R', str(src), str(dst)], check=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--version', default='v2.6.0-185h', help='Release version string')
    parser.add_argument('--src-root', type=Path, default=DEFAULT_SRC,
                        help='Root containing Library/Extensions and Library/GPUBundles (default: /)')
    parser.add_argument('--out', type=Path, default=REPO / 'xegfx-185h-v2.6-full.tar.gz',
                        help='Output .tar.gz path')
    args = parser.parse_args()

    src = args.src_root
    if not (src / 'Library/Extensions/XeGfx.kext').is_dir():
        raise SystemExit(f'STOP: source root missing XeGfx.kext: {src}')

    with tempfile.TemporaryDirectory(dir='/tmp', prefix='xegfx-pkg.') as tmp:
        root = Path(tmp) / 'pkgroot'
        root.mkdir()

        # 1. Kexts
        kexts = ('XeGfx.kext', 'XeGfxIntelFB.kext', 'XeGfxAGDC.kext', 'XeGfxAccel.kext')
        for k in kexts:
            dst = root / 'Library/Extensions' / k
            copy_tree(src / 'Library/Extensions' / k, dst)
            subprocess.run(['codesign', '--verify', '--deep', '--strict', str(dst)], check=True)

        # 2. Metal bundle + allowlist
        bundle_dst = root / 'Library/GPUBundles/XeGfxMTLDriver.bundle'
        copy_tree(src / 'Library/GPUBundles/XeGfxMTLDriver.bundle', bundle_dst)
        subprocess.run(['codesign', '--verify', '--deep', '--strict', str(bundle_dst)], check=True)
        allow_src = src / 'Library/GPUBundles/xegfx-allow.txt'
        allow_dst = root / 'Library/GPUBundles/xegfx-allow.txt'
        if allow_src.is_file():
            shutil.copy(allow_src, allow_dst)
        else:
            allow_dst.write_text('*\n')

        # 3. Coexist daemon, mtlprobe, watcher, and LaunchDaemon plists
        coexist_dst = root / 'Library/Application Support/XeGfxCoexist'
        coexist_dst.mkdir(parents=True, exist_ok=True)
        shutil.copy(PKG / 'coexist/run_stages.py', coexist_dst / 'run_stages.py')
        mtlprobe = src / 'Library/Application Support/XeGfxCoexist/mtlprobe'
        if mtlprobe.is_file():
            shutil.copy(mtlprobe, coexist_dst / 'mtlprobe')

        sbin = root / 'usr/local/sbin'
        sbin.mkdir(parents=True, exist_ok=True)
        shutil.copy(PKG / 'coexist/xegfx-watch.py', sbin / 'xegfx-watch')
        (sbin / 'xegfx-watch').chmod(0o755)

        daemons = root / 'Library/LaunchDaemons'
        daemons.mkdir(parents=True, exist_ok=True)
        for plist in (
            'org.codebh.xegfx-coexist.plist',
            'org.codebh.xegfx-watch.plist',
            'com.nullmoth.xegfx-shmem-batch.plist',
        ):
            p_src = PKG / 'coexist' / plist
            if p_src.is_file():
                shutil.copy(p_src, daemons / plist)

        # 4. Standalone OpenCore EFI escape tool + configurator
        efi_dst = root / 'efi'
        efi_dst.mkdir(parents=True, exist_ok=True)
        shutil.copy(REPO / 'efi/xegfx-safe/XeGfxSafe.efi', efi_dst / 'XeGfxSafe.efi')
        shutil.copy(PKG / 'configure-efi-escape.py', root / 'configure-efi-escape.py')
        (root / 'configure-efi-escape.py').chmod(0o755)

        # 5. Installer, uninstaller, docs, licenses, VERSION
        for name in ('install.sh', 'uninstall.sh'):
            dst = root / name
            shutil.copy(PKG / name, dst)
            dst.chmod(0o755)
            subprocess.run(['bash', '-n', str(dst)], check=True)
        shutil.copy(PKG / '安装说明.md', root / '安装说明.md')
        shutil.copy(REPO / 'LICENSE', root / 'LICENSE')
        shutil.copy(REPO / 'NOTICE', root / 'NOTICE')
        copy_tree(REPO / 'licenses', root / 'licenses')
        (root / 'VERSION').write_text(args.version + '\n')

        # Pack cleanly without macOS AppleDouble (._*) metadata files
        args.out.parent.mkdir(parents=True, exist_ok=True)
        env = {'COPYFILE_DISABLE': '1', 'PATH': '/usr/bin:/bin'}
        subprocess.run(['tar', '-czf', str(args.out), '-C', tmp, 'pkgroot'], check=True, env=env)
        print(f'Built {args.out} ({args.out.stat().st_size} B)')


if __name__ == '__main__':
    main()
