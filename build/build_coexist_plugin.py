#!/usr/bin/env python3
"""Build the 21LE XeGfx Metal bundle with a private Objective-C and cache namespace."""

import argparse
from pathlib import Path
import plistlib
import re
import shutil
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[1]
PLUGIN = 'XeGfxMTLDriver'
DEVICE = 'XeGfxMTLDevice'
PLUGIN_PATH = f'/Library/GPUBundles/{PLUGIN}.bundle'
HEADLESS_CHECK = r'''    if (!strcmp(me, "WindowServer")) {
        char args[4096];
        size_t len = sizeof args;
        if (sysctlbyname("kern.bootargs", args, &len, NULL, 0) == 0 && len && len <= sizeof args) {
            args[len - 1] = 0;
            char *pos = args, *arg;
            while ((arg = strsep(&pos, " \t\r\n")) != NULL)
                if (!strcmp(arg, "xegfx-headless=1")) return false;
        }
        // The daemon arms the Intel scanout pipe before WindowServer can take Arc.
        int iop = 0;
        size_t iop_len = sizeof iop;
        if (sysctlbyname("debug.xegfxaccel_iop", &iop, &iop_len, NULL, 0) != 0 || iop != 1)
            return false;
    }
'''


def run(*args):
    subprocess.run(args, check=True)


def replace(data, before, after):
    if data.count(before) != 1:
        raise ValueError(f'Expected exactly one match for {before[:100]!r}')
    return data.replace(before, after)


def replace_range(data, begin, end, body):
    start = data.index(begin)
    stop = data.index(end, start)
    return data[:start] + body + data[stop:]


def isolate_plugin(source):
    plugin = source / 'plugin'
    files = [path for path in plugin.iterdir() if path.suffix in ('.h', '.m', '.c')]
    definitions = '\n'.join(path.read_text() for path in files)
    names = set(re.findall(r'@implementation\s+(NV\w+)', definitions))
    names.update(re.findall(r'@protocol\s+(NVMTL\w+)\s*(?=[<\n])', definitions))
    classes = re.compile(r'\b(?:' + '|'.join(sorted(names)) + r')\b')

    for path in files:
        data = path.read_text()
        if path.name == 'NVMTLDevice.m':
            data = replace_range(data, '__attribute__((constructor)) static void nvmtl_nvdec_in_decode_service',
                                 'static void nvmtl_nvenc_hevc_register', '')
            data = replace_range(data, 'static bool nvmtl_angle_chrome_family',
                                 'static bool nvmtl_process_is_allowed', '')
            data = replace(data, 'if (mine && mine != live)', 'if (mine != 0x8086 || mine != live)')
            data = replace(data, '    if (!f) f = fopen("/Library/Extensions/nvmtl-allow.txt", "r");\n', '')
            data = data.replace('/Library/GPUBundles/nvmtl-allow.txt', '/Library/GPUBundles/xegfx-allow.txt')
            data = data.replace('cannot read nvmtl-allow.txt', 'cannot read xegfx-allow.txt')
            data = replace(data, '    if (ok && !nvmtl_gpu_policy_allows(me)) return false;\n', '')
            data = replace_range(data, '    // A headless NVIDIA GPU', '    if (getenv("NVMTL_ENABLE"))', HEADLESS_CHECK)
            data = replace(data, '    nvmtl_gl_caps_enable();\n', '')
        elif path.name == 'NVMTLObjects.m':
            data = replace_range(data, '__attribute__((constructor)) static void nvmtl_conf_knobs',
                                 'static int nvmtl_dontcare_clears', '')
        elif path.name == 'NVMTLGLVBlank.m':
            data = data.replace('__attribute__((constructor)) static void', 'static void')
        elif path.name == 'nvmtl_vk.c':
            data = replace_range(data, 'static inline const char *nvmtl_pick_vk', '#include <IOKit/IOKitLib.h>', '')
            data = replace_range(data, 'static uint16_t g_vendor;', '\nstatic void *g_lib;', '''uint64_t nvmtl_card_registry_id;
static uint16_t nvmtl_pci_field(io_service_t pci, CFStringRef key)
{
    uint16_t value = 0;
    CFDataRef data = IORegistryEntryCreateCFProperty(pci, key, kCFAllocatorDefault, 0);
    if (data && CFGetTypeID(data) == CFDataGetTypeID() && CFDataGetLength(data) >= 2) {
        const UInt8 *bytes = CFDataGetBytePtr(data);
        value = (uint16_t)(bytes[0] | (bytes[1] << 8));
    }
    if (data) CFRelease(data);
    return value;
}

uint16_t nvmtl_vk_set_accelerator(mach_port_t accel)
{
    io_registry_entry_t pci = IO_OBJECT_NULL;
    if (!IOObjectConformsTo(accel, "NMXAccel") ||
        IORegistryEntryGetParentEntry(accel, kIOServicePlane, &pci) != KERN_SUCCESS)
        return 0;
    uint16_t vendor = nvmtl_pci_field(pci, CFSTR("vendor-id"));
    uint16_t device = nvmtl_pci_field(pci, CFSTR("device-id"));
    IOObjectRelease(pci);
    return vendor == 0x8086 && device == 0x7d55 ? vendor : 0;
}

uint16_t nvmtl_vk_vendor(void) { return 0x8086; }

static const char *nvmtl_icd_lib_path(void)
{
    static char path[PATH_MAX];
    Dl_info info;
    if (!dladdr((const void *)&nvmtl_icd_lib_path, &info) || !info.dli_fname)
        return NULL;
    const char *end = strrchr(info.dli_fname, '/');
    if (!end || snprintf(path, sizeof path, "%.*s/libvulkan_intel.dylib",
                         (int)(end - info.dli_fname), info.dli_fname) >= sizeof path)
        return NULL;
    return path;
}
#define NVMTL_ICD_LIB nvmtl_icd_lib_path()
''')
            data = replace_range(data, '    if (!getenv("NVRM_FLUSH_TIMEOUT_MS"))', '    if (g_lib) {',
                                 '    const char *icd = NVMTL_ICD_LIB;\n'
                                 '    if (!icd) return -1;\n'
                                 '    g_lib = dlopen(icd, RTLD_NOW | RTLD_LOCAL | RTLD_FIRST);\n')
            data = replace_range(data, '    if (!pvkGetInstanceProcAddr) {\n        if (!getenv("VK_ICD_FILENAMES"))',
                                 '    pvkCreateInstance =', '    if (!pvkGetInstanceProcAddr) return -1;\n')
            data = replace(data, '    snprintf(g_name, sizeof g_name, "%s", pp.deviceName);',
                           '    if (pp.vendorID != 0x8086 || pp.deviceID != 0x7d55) return -1;\n'
                           '    snprintf(g_name, sizeof g_name, "%s", pp.deviceName);')
            data = data.replace('IOServiceMatching("NVAccel")', 'IOServiceMatching("NMXAccel")')
        data = data.replace('/Library/GPUBundles/nvmtl/', '/Library/GPUBundles/xegfx-mtl/')
        data = data.replace('/Library/GPUBundles/NVIDIAShared.bundle', f'{PLUGIN_PATH}/Contents/Resources/NVIDIAShared.bundle')
        # The WindowServer sandbox uses fallback directories. A shared
        # SPIR-V directory lets either translator prune the other driver's cache.
        data = data.replace('nvmtl/', 'xegfx-mtl/').replace('/nvmtl-link-', '/xegfx-mtl-link-')
        data = data.replace('/tmp/nvmtl', '/tmp/xegfx-mtl').replace('%s/nvmtl.log', '%s/xegfx-mtl.log')
        data = data.replace('NVRM_FLUSH_TIMEOUT_MS', 'XEGFX_MTL_FLUSH_TIMEOUT_MS').replace('nvmtl-mesa', 'xegfx-mtl-mesa')
        data = data.replace('"/tmp/xegfx-mtl-", 11', '"/tmp/xegfx-mtl-", sizeof("/tmp/xegfx-mtl-") - 1')
        data = data.replace('"/private/tmp/xegfx-mtl-", 19',
                            '"/private/tmp/xegfx-mtl-", sizeof("/private/tmp/xegfx-mtl-") - 1')
        data = data.replace('debug.nmxaccel_headless', 'debug.xegfxaccel_headless')
        data = data.replace('debug.nvaccelfb', 'debug.xegfxaccelfb')
        data = data.replace('debug.nvaccel_', 'debug.xegfxaccel_')
        data = re.sub(r'"NVMTL_([A-Z0-9_]+)"', r'"XEGFX_MTL_\1"', data)
        path.write_text(classes.sub(lambda match: 'XeGfx' + match[0].removeprefix('NV'), data))

    probe = source / 'userland/tools/mtlprobe.m'
    data = replace(probe.read_text(), 'NSClassFromString(@"NVMTLDevice")', f'NSClassFromString(@"{DEVICE}")')
    data = replace(data, 'if (bad) return 4;', 'if (bad || cb.status != MTLCommandBufferStatusCompleted) return 4;')
    data = replace(data, 'int dok = c[1]', 'int dok = cb2.status == MTLCommandBufferStatusCompleted && c[1]')
    probe.write_text(data)


def compile_plugin(source, include, binary):
    run('xcrun', 'clang', '-arch', 'x86_64', '-bundle', '-fobjc-arc', '-O1', '-fvisibility=hidden',
        '-Wno-deprecated-declarations', '-Wno-objc-protocol-property-synthesis', '-Wno-objc-protocol-method-implementation',
        '-Wno-protocol', '-Wno-incomplete-implementation', '-mmacosx-version-min=15.0',
        '-I', include, '-I', source / 'plugin', '-o', binary,
        source / 'plugin/NVMTLDevice.m',
        source / 'plugin/nvmtl_dlss.c',
        source / 'plugin/dlss/elfhost.c',
        source / 'plugin/dlss/lnxlibc.c',
        '-framework', 'Foundation', '-framework', 'Metal', '-framework', 'IOSurface',
        '-framework', 'IOKit', '-framework', 'CoreFoundation', '-framework', 'MetalFX',
        '-framework', 'Security', '-liconv')


def build_userland(source, headers, output, assets):
    bundle = output / f'{PLUGIN}.bundle'
    contents = bundle / 'Contents'
    binaries = contents / 'MacOS'
    binaries.mkdir(parents=True)
    (output / 'xegfx-allow.txt').write_text('*\n')
    (contents / 'Info.plist').write_bytes(plistlib.dumps({
        'CFBundleExecutable': PLUGIN, 'CFBundleIdentifier': 'org.codebh.XeGfxMTLDriver',
        'CFBundlePackageType': 'BNDL', 'CFBundleInfoDictionaryVersion': '6.0', 'CFBundleVersion': '1.0',
    }))
    compile_plugin(source, headers, binaries / PLUGIN)
    run('xcrun', 'clang', '-fobjc-arc', '-o', output / 'mtlprobe', source / 'userland/tools/mtlprobe.m',
        '-framework', 'Foundation', '-framework', 'Metal', '-framework', 'IOKit')
    nvmtl_tr = Path('/Library/GPUBundles/NVMTLDriver.bundle/Contents/MacOS/libnvmtl_translate.dylib')
    for name in ('libdrm.2.dylib', 'libvulkan_intel.dylib', 'libnvmtl_translate.dylib'):
        library = binaries / name
        src_lib = nvmtl_tr if (name == 'libnvmtl_translate.dylib' and nvmtl_tr.is_file()) else (assets / name)
        shutil.copyfile(src_lib, library)
        dependencies = subprocess.check_output(['otool', '-L', library], text=True).splitlines()[2:]
        for line in dependencies:
            dependency = line.strip().split(' (', 1)[0]
            if dependency.endswith('/libdrm.2.dylib') and dependency != '@loader_path/libdrm.2.dylib':
                run('install_name_tool', '-change', dependency, '@loader_path/libdrm.2.dylib', library)
        run('install_name_tool', '-id', f'@loader_path/{name}', library)
        run('codesign', '--force', '--sign', '-', library)
    air_runtime = binaries / 'air-runtime'
    air_runtime.mkdir()
    for library in (assets / 'air-runtime').glob('*.dylib'):
        # Clone unchanged AIR libraries on APFS. cp falls back to copying
        # across volumes or on filesystems without copy-on-write support.
        target = air_runtime / library.name
        if subprocess.check_output(['/usr/bin/xattr', library]):
            shutil.copyfile(library, target)  # Keep extended attributes out of the bundle.
        else:
            run('/bin/cp', '-c', library, target)
    if not (air_runtime / 'libLLVM.dylib').is_file():
        raise ValueError("XeGfx AIR runtime is missing libLLVM.dylib")
    for path in bundle.rglob('*'):
        path.chmod(0o755 if path.is_dir() or path.parent == binaries or path.suffix == '.dylib' else 0o644)
    run('codesign', '--force', '--sign', '-', bundle)
    run('codesign', '--verify', '--deep', '--strict', bundle)



def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('headers', type=Path, help='Vulkan-Headers/include')
    parser.add_argument('runtime', type=Path, help='XeGfx bundle Contents/MacOS with ANV, libdrm and translator')
    args = parser.parse_args()
    output = ROOT / 'out' / 'Metal'
    if output.is_symlink() or output.parent.is_symlink():
        parser.error('Metal build output must stay inside the checkout')
    output.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='xegfx-metal-') as temp:
        source = Path(temp)
        shutil.copytree(ROOT / 'plugin', source / 'plugin')
        (source / 'userland/tools').mkdir(parents=True)
        shutil.copy2(ROOT / 'userland/tools/mtlprobe.m', source / 'userland/tools/mtlprobe.m')
        isolate_plugin(source)
        # Publish only after signature verification. Keep the previous build on failure.
        with tempfile.TemporaryDirectory(dir=output) as staging:
            stage = Path(staging)
            build_userland(source, args.headers.resolve(), stage, args.runtime.resolve())
            bundle = output / f'{PLUGIN}.bundle'
            if bundle.exists():
                shutil.rmtree(bundle)
            for artifact in stage.iterdir():
                artifact.replace(output / artifact.name)
    print(bundle)


if __name__ == '__main__':
    main()
