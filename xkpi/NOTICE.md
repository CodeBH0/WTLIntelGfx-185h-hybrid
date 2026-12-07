# `xkpi` 与 `userland` 第三方源码及许可证说明

本目录（`xkpi/`）为 `XeGfx.kext` 构建时的覆盖层（`XEGFX_OVERLAY`），用于替换 `drm-kmod` 中仅限 GPL 的文件以及合入尚未进入 FreeBSD 上游的 LinuxKPI 修复。

## `xkpi/` 覆盖文件来源

| 路径 | 来源与改动说明 | 许可证 |
|---|---|---|
| `include/linux/dma-buf.h`、`dma-fence-unwrap.h`、`sync_file.h`、`src/dmabuf/nmx_dma_buf.c`、`nmx_dma_fence_unwrap.c` | NullMoth `nvidia-macos-driver` 提交 `bf2dee3`（`gpu-port/xkpi/override/`） | PolyForm Noncommercial 1.0.0 |
| `include/uapi/linux/sync_file.h` | Linux v6.14 接口头文件 | GPL-1.0+ WITH Linux-syscall-note |
| `include/drm/drm_format_helper.h`、`exclude.txt` | 本分支/上游 WTLIntelGfx 编写 | MIT |
| `src/lkpi/linux_schedule.c` | FreeBSD `linux_schedule.c`（`d2145e9`），修复 `woken_wake_function` 丢失唤醒导致 GuC 响应超时（参考 VedCloud/Meteor-Lake-Xe-LPG-Metal-Graphics） | BSD-2-Clause |
| `src/lkpi/linux_page.c` | FreeBSD `linux_page.c`（`d2145e9`），将 `vmap`/`linuxkpi_vmap_pfn`/`vunmap` 改写为经 `xg_vm_vmap_pa()` 由 IOKit 映射 | BSD-2-Clause |
| `src/i915/intel_breadcrumbs.c` | `drm-kmod` `intel_breadcrumbs.c`，合入 `signal_irq_work()` UAF 修复 | MIT |
| `src/i915/xg_i915_exec.c`、`xg_i915_map.c`、`xg_drm_sync.c`、`xg_drm_sync.h` | 上游 WTLIntelGfx 编写（stage 4–6 验证、GEM ioctl 映射、隐式 fence 同步与 `DRM_IOCTL_GET_PCIINFO`） | MIT |
| `src/i915/intel_display_device.c` | `drm-kmod` `intel_display_device.c`，新增 `compat.linuxkpi.i915_xegfx_no_display` 开关 | MIT |
| `src/drm/xg_drm_nohelpers.c` | 上游 WTLIntelGfx 编写（替换 GPL-only 的 HDCP/writeback 桩函数） | MIT |
| `src/i915/i915_gem_stolen.c` | `drm-kmod` `i915_gem_stolen.c`，新增 `xg_stolen_start()` 避让 BIOS GOP 控制台显存 | MIT |

## `userland/` 补丁与脚本来源

| 路径 | 来源与改动说明 | 许可证 |
|---|---|---|
| `patches/mesa-macos.patch`、`patches/libdrm-macos.patch`、`tools/vkprobe.c`、`drmlist.c`、`fill.comp` | NullMoth `nvidia-macos-driver` 提交 `bf2dee3`（`gpu-port/`） | PolyForm Noncommercial 1.0.0 |
| `scripts/`、`BUILD.md`、`*.ini` | 本分支/上游 WTLIntelGfx 编写 | BSD-2-Clause |
| `patches/libdrm-xegfx.patch`、`patches/mesa-xegfx.patch` | 上游 WTLIntelGfx 编写（dma-buf / sync_file 占位 fd 与 libdrm ioctl/mmap 适配） | MIT |
| `patches/libdrm-xegfx-sandbox.patch` | 本 185H 个人分支编写（App Sandbox 沙盒下经 `'XGDR'` 远程打开 `renderD128`） | MIT |

上游拉取源码：[Mesa](https://gitlab.freedesktop.org/mesa/mesa) `bffd919`（MIT）、[libdrm](https://gitlab.freedesktop.org/mesa/drm) `b97cbde`（MIT）。
