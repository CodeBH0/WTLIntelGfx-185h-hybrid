#!/usr/bin/env python3
"""Run and record the XeGfx stages one at a time."""

import argparse
from pathlib import Path
import os
import plistlib
import re
import struct
import subprocess
import time


SYSCTL = '/usr/sbin/sysctl'
IOREG = '/usr/sbin/ioreg'
KMUTIL = '/usr/bin/kmutil'
PLUGIN = '/Library/GPUBundles/XeGfxMTLDriver.bundle/Contents/MacOS/XeGfxMTLDriver'


def run(*args):
    return subprocess.check_output(args)


def registry(selector, name):
    output = run(IOREG, '-a', '-r', selector, name, '-d', '1')
    return plistlib.loads(output) if output.strip() else []


def require(condition, message):
    if not condition:
        raise SystemExit(message)


COEXIST = '/Library/Application Support/XeGfxCoexist'
GTAWAKE = COEXIST + '/gtawake'


def arm_gtawake(output):
    """Apply the gtawake level from the marker file before the stages start.

    The shim reads xegfx.gtawake=2 out of debug.xegfx_env inside xg_gt_check() (stage 4), and a boot-arg cannot
    set it (xg_env_has() scans only xg_env). So the write has to land between the kext load and stage 4.
    Best effort: a failure here must never keep the display from coming up.
    """
    try:
        marker = Path(GTAWAKE)
        if not marker.is_file():
            return
        level = marker.read_text().strip() or '2'
        token = f'xegfx.gtawake={level}'
        env = run(SYSCTL, '-n', 'debug.xegfx_env').decode(errors='replace').strip()
        lines = [f'marker: {marker}', f'level: {level}', f'before: {env}']
        if token not in env.split():
            value = (env + ' ' + token).strip()
            done = subprocess.run((SYSCTL, '-w', 'debug.xegfx_env=' + value), capture_output=True, text=True)
            lines.append(('write rc=%d %s' % (done.returncode, (done.stdout or '') + (done.stderr or ''))).strip())
        after = run(SYSCTL, '-n', 'debug.xegfx_env').decode(errors='replace').strip()
        lines.append(f'after: {after}')
        (output / 'gtawake.txt').write_text('\n'.join(lines) + '\n')
    except Exception as error:  # noqa: BLE001 - the stages matter more than this probe
        try:
            (output / 'gtawake.txt').write_text(f'failed: {error}\n')
        except Exception:
            pass


def results():
    return struct.unpack('=8i', run(SYSCTL, '-b', 'debug.xegfx_results'))


def save(command, path):
    with path.open('wb') as output:
        return subprocess.run(command, stdout=output, stderr=subprocess.STDOUT).returncode


def prepare_display_pipe(output):
    panel = registry('-c', 'Rp01Readout')
    require(len(panel) == 1 and panel[0].get('PanelMxds') == 2
            and panel[0].get('PanelRuntimeRequested') is not True,
            'Arc display-pipe setup requires the 4060 panel route and an unused watchdog.')
    framebuffers = registry('-c', 'XeGfxIntelFramebuffer')
    require(len(framebuffers) == 1 and framebuffers[0].get('IOFBDependentIndex') == 0
            and framebuffers[0].get('XeGfxConsoleAperture') is True,
            'The Arc framebuffer has no firmware scanout aperture.')
    arm_display_pipe(output, framebuffers[0], panel[0])


def arm_display_pipe(output, framebuffer, panel=None):
    framebuffer_id = framebuffer['IORegistryEntryID']
    native_timing = framebuffer.get('NVRMTiming')

    controls = ('debug.xegfx_agdc', 'debug.xegfx_agdc_fbmap', 'debug.xegfx_agdc_k5',
                'debug.xegfxaccelfb', 'debug.xegfxaccel_heads_published',
                'debug.xegfxaccel_heads_registered', 'debug.xegfxaccel_heads_piped', 'debug.xegfxaccel_iop')
    snapshot = output / 'display-pipe-sysctls.txt'
    require(not save((SYSCTL, *controls), snapshot),
            f'The installed Arc drivers did not publish all display-pipe controls. See {snapshot}.')
    # IONDRV and AGDC expose framebuffer 0. The XeGfx accelerator stores the
    # Intel boot framebuffer in its own slot 4.
    panel_head_mask = 1 << 4
    steps = []
    if int(run(SYSCTL, '-n', 'debug.xegfx_agdc')) != 1:
        steps.append(('debug.xegfx_agdc', 1))
    if (isinstance(native_timing, bytes) and len(native_timing) == 52
            and (panel is None or (panel.get('PanelRuntimeArcTimingFramebuffer') == framebuffer_id
                                   and panel.get('PanelRuntimeArcGopTiming') == native_timing))):
        timing_millihz_16 = struct.unpack('<13I', native_timing)[10] << 16
        measured_millihz_16 = framebuffer.get('XeGfxMeasuredRefresh16', 0) * 1000
        if measured_millihz_16 and abs(timing_millihz_16 - measured_millihz_16) <= timing_millihz_16 // 20:
            steps.append(('debug.xegfx_agdc_k5', 1))
    pipe_present = int(run(SYSCTL, '-n', 'debug.xegfxaccel_heads_piped')) & panel_head_mask
    if not pipe_present:
        steps.append(('debug.xegfxaccelfb', 1))
    if not pipe_present or int(run(SYSCTL, '-n', 'debug.xegfxaccel_iop')) != 1:
        steps.append(('debug.xegfxaccelfb', 3))
    for control, value in steps:
        write_log = output / f'{control}-{value}.txt'
        require(not save((SYSCTL, '-w', f'{control}={value}'), write_log),
                f'{control}={value} failed. See {write_log}.')
        if control == 'debug.xegfx_agdc':
            for _ in range(10):
                if int(run(SYSCTL, '-n', control)) == 1:
                    break
                time.sleep(0.5)
            require(int(run(SYSCTL, '-n', control)) == 1,
                    'XeGfx AGDC did not publish a device controller. See debug.xegfx_agdc and the kernel log.')

    check_log = output / 'display-pipe-after.txt'
    with check_log.open('wb') as log:
        log.write(run(SYSCTL, *controls))
    agdc_map = run(SYSCTL, '-n', 'debug.xegfx_agdc_fbmap').decode().split()
    require(agdc_map[:3] == ['n=1', '[0]id', f'{framebuffer_id:#x}'],
            f'AGDC did not register this Arc framebuffer. See {check_log}.')
    registered = int(run(SYSCTL, '-n', 'debug.xegfxaccel_heads_registered'))
    piped = int(run(SYSCTL, '-n', 'debug.xegfxaccel_heads_piped'))
    require(registered & piped & panel_head_mask,
            f'NMXAccel slot 4 has no scanout-backed display pipe. See {check_log}.')

    transactions = output / 'display-pipe-iop.txt'
    require(not save((SYSCTL, '-w', 'debug.xegfxaccel_surface_gpu_on=1'),
                     output / 'surface-gpu-marks.txt'),
            'WindowServer completion marks could not be enabled.')
    require(not save((SYSCTL, '-w', 'debug.xegfxaccel_iop=1'), transactions)
            and int(run(SYSCTL, '-n', 'debug.xegfxaccel_iop')) == 1,
            f'Arc display-pipe transactions could not be enabled. See {transactions}.')
    print(f'Arc display pipe ready: framebuffer={framebuffer_id:#x} AGDC=1 '
          f'registered={registered:#x} piped={piped:#x} iop=1')


def wait_for_arc_panel():
    for _ in range(30):
        framebuffers = registry('-c', 'XeGfxIntelFramebuffer')
        if len(framebuffers) == 1 and framebuffers[0].get('IOFBDependentIndex', 0) == 0:
            return framebuffers[0]
        time.sleep(1)
    raise SystemExit('The firmware panel framebuffer did not bind to XeGfxIntelFB.')


DGPU_ID = (0x10de, 0x28a0)
ARC_ID = (0x8086, 0x7d55)


def pci_gpu_ids():
    """Return the (vendor, device) IDs of the PCI display controllers."""
    ids = set()
    for device in registry('-c', 'IOPCIDevice'):
        vendor = device.get('vendor-id')
        product = device.get('device-id')
        if not (isinstance(vendor, bytes) and isinstance(product, bytes)):
            continue
        if len(vendor) < 2 or len(product) < 2:
            continue
        ids.add((int.from_bytes(vendor[:2], 'little'), int.from_bytes(product[:2], 'little')))
    return ids


def coexist_mode(bootargs):
    args = bootargs.split() if isinstance(bootargs, bytes) else list(bootargs)
    if b'-xegfxoff' in args:
        return None
    if b'xegfx=1' not in args:
        return None
    if b'xegfx-headless=1' in args:
        require(b'-nvoff' not in args and b'-xeintelfboff' in args,
                'Headless mode requires NVIDIA and -xeintelfboff.')
        return 'headless'
    # The explicit profiles and the emergency overrides keep a direct switch.
    if b'-xeintelfboff' in args:
        return None
    online = pci_gpu_ids()
    arc = ARC_ID in online
    dgpu = DGPU_ID in online
    if not arc:
        return None
    if dgpu:
        # Both GPUs online: future hybrid boot. Leave WindowServer alone until an
        # explicit hybrid route exists.
        return None
    return 'igfx'


def kernel_display_pipe_ready():
    try:
        stage = int(run(SYSCTL, '-n', 'debug.xegfx_stage').strip())
        agdc = int(run(SYSCTL, '-n', 'debug.xegfx_agdc').strip())
        piped = int(run(SYSCTL, '-n', 'debug.xegfxaccel_heads_piped').strip())
        iop = int(run(SYSCTL, '-n', 'debug.xegfxaccel_iop').strip())
        return stage == 7 and agdc == 1 and (piped & (1 << 4)) != 0 and iop == 1
    except Exception:
        return False


def start_coexist(args):
    mode = coexist_mode(run(SYSCTL, '-n', 'kern.bootargs').split())
    if mode is None:
        return
    boot = run(SYSCTL, '-n', 'kern.bootsessionuuid').decode().strip()
    require(re.fullmatch(r'[0-9a-fA-F-]{36}', boot), 'Invalid boot session UUID.')
    output = args.output / boot
    output.mkdir(parents=True, exist_ok=True)
    if mode == 'igfx':
        # Kernel auto-boot (3B) runs stages 1..7, AGDC+K5, display pipe, and IOP before
        # WindowServer starts. Give the async thread_calls a short window to finish, then
        # exit cleanly without kickstarting WindowServer.
        for _ in range(25):
            if kernel_display_pipe_ready():
                save((SYSCTL, 'debug.xegfx_stage', 'debug.xegfx_agdc', 'debug.xegfx_agdc_k5',
                      'debug.xegfxaccel_heads_piped', 'debug.xegfxaccel_surface_gpu_on',
                      'debug.xegfxaccel_iop'), output / 'kernel-ready.txt')
                return
            try:
                if int(run(SYSCTL, '-n', 'debug.xegfx_stage').strip()) < 7:
                    break
            except Exception:
                break
            time.sleep(0.2)
    panel = wait_for_arc_panel() if mode == 'igfx' else None
    if save((SYSCTL, '-n', 'debug.xegfx_stage'), output / 'initial-stage.txt'):
        status = save((KMUTIL, 'load', '-b', 'org.watchthelight.XeGfx'), output / 'kmutil-load.txt')
        require(not status, f'XeGfx load failed. See {output}/kmutil-load.txt.')
    arm_gtawake(output)
    run_stages(output, args.mtlprobe, 7, builtin_relocation=True)
    if panel is not None:
        arm_display_pipe(output, panel)
        restarted = output / 'windowserver-restarted'
        try:
            with restarted.open('x'):
                pass
        except FileExistsError:
            return
        result = save(('/bin/launchctl', 'kickstart', '-k', 'system/com.apple.WindowServer'),
                      output / 'windowserver-restart.txt')
        if result:
            restarted.unlink()
            raise SystemExit(f'WindowServer kickstart failed. See {output}/windowserver-restart.txt.')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('output', type=Path, help='new evidence directory for this boot')
    parser.add_argument('mtlprobe', type=Path, help='the isolated mtlprobe executable')
    parser.add_argument('--through', type=int, choices=range(1, 8), default=7)
    parser.add_argument('--prepare-display-pipe', action='store_true',
                        help='register the Arc AGDC and scanout pipe after the Metal probe passes')
    parser.add_argument('--boot-source', choices=('1401', 'internal'), default='internal',
                        help='kept for compatibility; the boot entry is no longer checked')
    parser.add_argument('--arc-panel', action='store_true',
                        help='Arc owns the panel (XeGfxIntelFB); do not require PanelRoute or an RTX framebuffer')
    parser.add_argument('--coexist-boot', action='store_true',
                        help='route a coexistence boot by the online PCI GPU and kern.bootargs')
    args = parser.parse_args()
    if args.prepare_display_pipe and args.through != 7:
        parser.error('--prepare-display-pipe requires stage 7')
    require(os.geteuid() == 0, 'The XeGfx stage sysctls require administrator privileges.')
    if args.coexist_boot:
        start_coexist(args)
        return
    require(run('/usr/bin/sw_vers', '-buildVersion').strip() == b'25G241'
            and b'xegfx-hybrid=1' in run(SYSCTL, '-n', 'kern.bootargs').split(),
            'Boot a hybrid config first.')
    arc = registry('-n', 'GFX0')
    require(len(arc) == 1 and arc[0].get('xegfx-hybrid') == b'\x01'
            and arc[0].get('vendor-id') == b'\x86\x80\x00\x00'
            and arc[0].get('device-id') == b'\x55\x7d\x00\x00', 'Arc 8086:7d55 was not enabled by this EFI.')
    if args.arc_panel:
        framebuffers = registry('-c', 'XeGfxIntelFramebuffer')
        require(len(framebuffers) == 1 and framebuffers[0].get('IOFBDependentIndex') == 0,
                'Need the XeGfxIntelFramebuffer as the boot/panel framebuffer.')
    else:
        panel = registry('-c', 'Rp01Readout')
        require(len(panel) == 1 and panel[0].get('PanelRouteStatus') == 0
                and panel[0].get('PanelRouteResult') == 2 and panel[0].get('PanelMxds') == 2
                and panel[0].get('PanelRuntimeRequested') is not True
                and registry('-c', 'NVRMNVDAFramebuffer'),
                'Need an unused PanelRuntime watchdog and the 4060 framebuffer on route 2.')

    output = args.output
    output.mkdir()
    (output / 'boot-session.txt').write_bytes(run(SYSCTL, '-n', 'kern.bootsessionuuid'))
    for name in ('Rp01Readout', 'NVRMNVDAFramebuffer', 'NVAccel', 'XeGfxIntelFramebuffer'):
        save((IOREG, '-r', '-c', name, '-w0', '-l', '-d', '2'), output / f'before-{name}.txt')
    if save((SYSCTL, '-n', 'debug.xegfx_stage'), output / 'initial-stage.txt'):
        status = save((KMUTIL, 'load', '-b', 'org.local.XgFbMove'), output / 'kmutil-load-fbmove.txt')
        require(not status, f'kmutil load -b org.local.XgFbMove failed. See {output}/kmutil-load-fbmove.txt.')
        moved = registry('-n', 'GFX0')[0].get('xgfbmove-result', '')
        (output / 'xgfbmove-result.txt').write_text(f'{moved}\n')
        require(isinstance(moved, str) and re.match(r'^XgFbMove 1\.2 status [01] ', moved),
                f'GOP relocation did not succeed. See {output}/xgfbmove-result.txt.')
        status = save((KMUTIL, 'load', '-b', 'org.watchthelight.XeGfx'), output / 'kmutil-load.txt')
        require(not status, f'kmutil load -b org.watchthelight.XeGfx failed. See {output}/kmutil-load.txt.')
    arm_gtawake(output)
    run_stages(output, args.mtlprobe, args.through)
    if args.prepare_display_pipe:
        prepare_display_pipe(output)


def run_stages(output, mtlprobe, through, builtin_relocation=False):
    require(all(value >= 0 for value in results()), 'This boot already contains a failed XeGfx stage.')

    for stage in range(int(run(SYSCTL, '-n', 'debug.xegfx_stage')) + 1, through + 1):
        if stage == 4 and not builtin_relocation:
            services = registry('-c', 'XeGfxResident')
            probe = services[0].get('XeGfxProbe', {}) if services else {}
            require('pipe-a-lit' in probe, 'Stage 2 did not publish the Intel pipe state.')
            if probe['pipe-a-lit']:
                # The register is 32-bit and IORegistry sign-extends some samples.
                surface = probe.get('plane-surf-1-a', 0) & 0xfffff000
                size = probe.get('boot-fb-size', 0)
                require(size > 0, 'Pipe A is active but its firmware scanout aperture is unknown.')
                require(surface + size <= 0xfee00000,
                        f'GOP GGTT {surface:#x} + {size:#x} overlaps the GuC reservation. Stage 4 was skipped.')
        os.sync()
        status = save((SYSCTL, '-w', f'debug.xegfx_stage={stage}'), output / f'stage{stage}-sysctl.txt')
        result = results()
        (output / f'stage{stage}-results.txt').write_text(f'{result}\n')
        save((SYSCTL, '-b', 'debug.xegfx_log'), output / f'stage{stage}-log.txt')
        save((IOREG, '-r', '-c', 'XeGfxResident', '-w0', '-l'), output / f'stage{stage}-ioreg.txt')
        os.sync()
        require(status == 0 and result[stage] == 1, f'Stage {stage} failed with result {result[stage]}. See {output}.')
    if through == 7:
        # registerService() from stage 7 offers the accelerator to IOKit; give matching a moment
        # to bind it before calling the stage a failure.
        for _ in range(20):
            if registry('-c', 'NMXAccel'):
                break
            time.sleep(0.5)
        require(registry('-c', 'NMXAccel'), 'XeGfx reached stage 7 but NMXAccel did not bind.')
        command = ('/usr/bin/env', f'NM_TEST_PLUGIN={PLUGIN}', str(mtlprobe.resolve(strict=True)))
        status = save(command, output / 'mtlprobe.txt')
        print((output / 'mtlprobe.txt').read_text(errors='replace'), end='')
        require(not status, f'Private mtlprobe exited with status {status}.')


if __name__ == '__main__':
    main()
