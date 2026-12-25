#!/bin/bash
# install.sh -- Complete installer for WTLIntelGfx-185h-hybrid (macOS 26 x86_64).
# Preserves existing NullMoth (including codeless NMTrustList.kext) and third-party kexts in AuxKC.
set -euo pipefail

[ "$(id -u)" -eq 0 ] || { echo "STOP: please run with sudo: sudo ./install.sh"; exit 1; }
[ "$(uname -m)" = "x86_64" ] || { echo "STOP: x86_64 macOS required"; exit 1; }

HERE="$(cd "$(dirname "$0")" && pwd)"
SRC_LIB="$HERE/Library"
EXT="/Library/Extensions"
GPUBUNDLES="/Library/GPUBundles"
COEXIST_DIR="/Library/Application Support/XeGfxCoexist"
DAEMONS="/Library/LaunchDaemons"
KC="/Library/KernelCollections/AuxiliaryKernelExtensions.kc"
KERNEL="/System/Library/Kernels/kernel"
BOOTKC="/System/Library/KernelCollections/BootKernelExtensions.kc"
SYSKC="/System/Library/KernelCollections/SystemKernelExtensions.kc"
KC_TMP="/Library/KernelCollections/.AuxiliaryKernelExtensions.kc.tmp.$$"
INSPECT_TMP="$(mktemp /tmp/xegfx-auxkc-inspect.XXXXXX)"

cleanup() {
  rm -f "$KC_TMP" "$INSPECT_TMP"
}
trap cleanup EXIT

for req in \
  "$SRC_LIB/Extensions/XeGfx.kext" \
  "$SRC_LIB/Extensions/XeGfxIntelFB.kext" \
  "$SRC_LIB/Extensions/XeGfxAGDC.kext" \
  "$SRC_LIB/Extensions/XeGfxAccel.kext" \
  "$SRC_LIB/GPUBundles/XeGfxMTLDriver.bundle"; do
  [ -d "$req" ] || { echo "STOP: missing package payload: $req"; exit 1; }
done

echo "== 1/4 Installing 4 XeGfx kexts into $EXT"
for k in XeGfx.kext XeGfxIntelFB.kext XeGfxAGDC.kext XeGfxAccel.kext; do
  rm -rf "$EXT/$k"
  ditto "$SRC_LIB/Extensions/$k" "$EXT/$k"
  chown -R root:wheel "$EXT/$k"
  chmod -R 755 "$EXT/$k"
done

echo "== 2/4 Installing XeGfxMTLDriver.bundle and allowlist into $GPUBUNDLES"
mkdir -p "$GPUBUNDLES"
rm -rf "$GPUBUNDLES/XeGfxMTLDriver.bundle"
ditto "$SRC_LIB/GPUBundles/XeGfxMTLDriver.bundle" "$GPUBUNDLES/XeGfxMTLDriver.bundle"
chown -R root:wheel "$GPUBUNDLES/XeGfxMTLDriver.bundle"
if [ ! -f "$GPUBUNDLES/xegfx-allow.txt" ]; then
  install -m 644 "$SRC_LIB/GPUBundles/xegfx-allow.txt" "$GPUBUNDLES/xegfx-allow.txt"
fi
mkdir -p "$GPUBUNDLES/xegfx-mtl"
chmod 777 "$GPUBUNDLES/xegfx-mtl"

echo "== 3/4 Installing coexist daemon, watcher, and kernel tuning plist"
mkdir -p "$COEXIST_DIR" /usr/local/sbin
install -m 644 "$SRC_LIB/Application Support/XeGfxCoexist/run_stages.py" "$COEXIST_DIR/run_stages.py"
if [ -f "$SRC_LIB/Application Support/XeGfxCoexist/mtlprobe" ]; then
  install -m 755 "$SRC_LIB/Application Support/XeGfxCoexist/mtlprobe" "$COEXIST_DIR/mtlprobe"
fi
install -m 755 "$HERE/usr/local/sbin/xegfx-watch" /usr/local/sbin/xegfx-watch

PLIST_LABELS=(org.codebh.xegfx-coexist org.codebh.xegfx-watch)
if [ -f "$SRC_LIB/LaunchDaemons/com.nullmoth.xegfx-shmem-batch.plist" ]; then
  PLIST_LABELS+=(com.nullmoth.xegfx-shmem-batch)
fi
for lbl in "${PLIST_LABELS[@]}"; do
  install -m 644 "$SRC_LIB/LaunchDaemons/$lbl.plist" "$DAEMONS/$lbl.plist"
  chown root:wheel "$DAEMONS/$lbl.plist"
  launchctl bootout "system/$lbl" >/dev/null 2>&1 || true
  launchctl bootstrap system "$DAEMONS/$lbl.plist" >/dev/null 2>&1 || true
done

echo "== 4/4 Rebuilding AuxiliaryKernelExtensions.kc (preserving existing kexts)"
REQ_BIDS=(
  org.watchthelight.XeGfx
  org.watchthelight.XeGfxIntelFB
  org.watchthelight.XeGfxAGDC
  org.watchthelight.XeGfxAccel
)
REQ_PATHS=(
  "$EXT/XeGfx.kext"
  "$EXT/XeGfxIntelFB.kext"
  "$EXT/XeGfxAGDC.kext"
  "$EXT/XeGfxAccel.kext"
)
for pair in \
  "NVRM.kext:com.nullmoth.NVRM" \
  "NVRMFB.kext:com.nullmoth.NVRMFB" \
  "NVAccel.kext:com.nullmoth.NVAccel" \
  "NVRMAGDC.kext:com.nullmoth.NVRMAGDC" \
  "NMTrustList.kext:com.nullmoth.NMTrustList"; do
  k="${pair%%:*}"; b="${pair##*:}"
  if [ -d "$EXT/$k" ]; then
    REQ_BIDS+=("$b")
    REQ_PATHS+=("$EXT/$k")
  fi
done

check_bids() {
  kmutil inspect -a x86_64 -A "$KC_TMP" > "$INSPECT_TMP" 2>&1 || return 1
  local b
  for b in "${REQ_BIDS[@]}"; do
    grep -Eq "^${b}[[:space:]]" "$INSPECT_TMP" || return 1
  done
  return 0
}

BUILT=0
if kmutil create -n aux --volume-root / --allow-missing-kdk --kernel "$KERNEL" \
    -B "$BOOTKC" -S "$SYSKC" --repository "$EXT" -A "$KC_TMP" -z && check_bids; then
  BUILT=1
else
  # Fallback: pass -p for every NullMoth/XeGfx kext so codeless kexts (e.g. NMTrustList.kext) are never dropped.
  rm -f "$KC_TMP"
  PARGS=()
  for p in "${REQ_PATHS[@]}"; do
    PARGS+=(-p "$p")
  done
  if kmutil create -n aux --volume-root / --allow-missing-kdk --kernel "$KERNEL" \
      -B "$BOOTKC" -S "$SYSKC" --repository "$EXT" "${PARGS[@]}" -A "$KC_TMP" -z && check_bids; then
    BUILT=1
  fi
fi

if [ "$BUILT" -ne 1 ]; then
  echo "FAIL: AuxKC rebuild omitted required kexts (existing AuxKC untouched):" >&2
  for b in "${REQ_BIDS[@]}"; do
    grep -Eq "^${b}[[:space:]]" "$INSPECT_TMP" || echo "  missing: $b" >&2
  done
  exit 1
fi

for b in "${REQ_BIDS[@]}"; do
  echo "  ok $b"
done

mv -f "$KC_TMP" "$KC"
chown root:wheel "$KC"
chmod 644 "$KC"

echo ""
echo "== Install complete (reboot manually to take effect)."
echo "   Before rebooting, make sure OpenCore has XeGfxSafe.efi configured via:"
echo "     sudo python3 ./configure-efi-escape.py --oc-dir /Volumes/EFI/EFI/OC"
