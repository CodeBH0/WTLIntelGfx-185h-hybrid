#!/bin/bash
# uninstall.sh -- Remove WTLIntelGfx-185h-hybrid runtime files and rebuild AuxKC.
# Preserves NullMoth (including codeless NMTrustList.kext) and all other kexts in /Library/Extensions.
set -euo pipefail

[ "$(id -u)" -eq 0 ] || { echo "STOP: please run with sudo: sudo ./uninstall.sh"; exit 1; }

EXT="/Library/Extensions"
GPUBUNDLES="/Library/GPUBundles"
DAEMONS="/Library/LaunchDaemons"
KC="/Library/KernelCollections/AuxiliaryKernelExtensions.kc"
KERNEL="/System/Library/Kernels/kernel"
BOOTKC="/System/Library/KernelCollections/BootKernelExtensions.kc"
SYSKC="/System/Library/KernelCollections/SystemKernelExtensions.kc"
KC_TMP="/Library/KernelCollections/.AuxiliaryKernelExtensions.kc.tmp.$$"

cleanup() {
  rm -f "$KC_TMP"
}
trap cleanup EXIT

echo "== 1/3 Unloading and removing XeGfx LaunchDaemons and scripts"
for lbl in org.codebh.xegfx-coexist org.codebh.xegfx-watch com.nullmoth.xegfx-shmem-batch; do
  launchctl bootout "system/$lbl" >/dev/null 2>&1 || true
  rm -f "$DAEMONS/$lbl.plist"
done
rm -rf "/Library/Application Support/XeGfxCoexist"
rm -f /usr/local/sbin/xegfx-watch

echo "== 2/3 Removing XeGfx kexts and Metal bundle"
for k in XeGfx.kext XeGfxIntelFB.kext XeGfxAGDC.kext XeGfxAccel.kext; do
  rm -rf "$EXT/$k"
done
rm -rf "$GPUBUNDLES/XeGfxMTLDriver.bundle" "$GPUBUNDLES/xegfx-mtl"
rm -f "$GPUBUNDLES/xegfx-allow.txt"

echo "== 3/3 Rebuilding AuxiliaryKernelExtensions.kc"
PARGS=()
for k in NVRM.kext NVRMFB.kext NVAccel.kext NVRMAGDC.kext NMTrustList.kext; do
  [ -d "$EXT/$k" ] && PARGS+=(-p "$EXT/$k")
done
if [ "${#PARGS[@]}" -gt 0 ]; then
  kmutil create -n aux --volume-root / --allow-missing-kdk --kernel "$KERNEL" \
    -B "$BOOTKC" -S "$SYSKC" --repository "$EXT" "${PARGS[@]}" -A "$KC_TMP" -z
else
  kmutil create -n aux --volume-root / --allow-missing-kdk --kernel "$KERNEL" \
    -B "$BOOTKC" -S "$SYSKC" --repository "$EXT" -A "$KC_TMP" -z
fi
mv -f "$KC_TMP" "$KC"
chown root:wheel "$KC"
chmod 644 "$KC"

echo "== Uninstall complete (reboot manually to take effect)."
echo "   To also remove the OpenCore escape entry:"
echo "     sudo python3 ./configure-efi-escape.py --oc-dir /Volumes/EFI/EFI/OC --remove"
