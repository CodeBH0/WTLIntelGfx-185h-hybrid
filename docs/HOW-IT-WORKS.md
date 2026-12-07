# 驱动工作原理与架构说明

本文简述 `WTLIntelGfx-185h-hybrid` 在 macOS Tahoe（26.7.1 / `25G241`）上驱动 Intel Meteor Lake 核显（`8086:7d55`）并与 NVIDIA 独显共存的整体架构。

---

## 1. 五层驱动栈

1. **内核 DRM / i915 层（`XeGfx.kext`）**
   - 通过 FreeBSD LinuxKPI 兼容层（`shim/` 与 `xkpi/`）在 XNU 内核中运行 `drm-kmod` 的 i915 驱动，内置 Meteor Lake GuC 固件（`mtl_guc_70.bin`），按 stage 1–7 顺序完成 PCI 探测、GGTT/stolen 保留、GuC 启动与提交队列初始化。
   - 向下为每个 DRM 节点（`dri/card0`、`dri/renderD128`）提供 devfs 克隆设备，每次打开分配独立 `xg_fd_inst` 与 `drm_file`。
   - 为避免 I-116 跨核死锁，`ck_epoch_synchronize_wait()` 在等待 RCU 宽限期前会主动释放关中断自旋锁 `xg_thread_lock_mtx`。

2. **固件帧缓冲与背光层（`XeGfxIntelFB.kext`）**
   - 继承 `IONDRVFramebuffer`，受 `xegfx=1` 启动参数门控，避免在独显模式下干扰 `NVRMFB`。
   - 通过 `bootvram` 逻辑把 BIOS GOP 控制台显存地址纳入 deviceMemory、发布 `IOFBDependentID/Index`、提供 NVRMTiming / VBL 以及 `XeGfxBacklight` 亮度控制，使 WindowServer 能够正常打开并接管内屏。

3. **AGDC 桥接层（`XeGfxAGDC.kext`）**
   - 响应 AppleGraphicsDeviceControl 的注册与 K5 链路应答，将在线 framebuffer 绑定至显示管线槽位。

4. **IOAccelerator 加速器层（`XeGfxAccel.kext` / `NMXAccel`）**
   - 实现 `IOGraphicsAccelerator2` 子类 `NMXAccel`，向 WindowServer 与 Metal 应用提供表面（IOSurface）提交、显示管线翻屏（`xeflip` 32 MiB 零拷贝 + 64 槽位异步流水线 `xeflip_async=1`）及 `'XGDR'` IOKit 用户客户端。

5. **用户态 Metal 与 Vulkan 层（`XeGfxMTLDriver.bundle`）**
   - `XeGfxMTLDriver`（类名与缓存空间完全隔离，不与 `NVMTLDriver` 冲突）实现 `MTLDevice` / `MTLCommandBuffer` 等 Metal 协议，通过 `libnvmtl_translate.dylib` 将 AIR 着色器翻译为 SPIR-V，再提交给同包内的 Mesa ANV（`libvulkan_intel.dylib`）与 `libdrm.2.dylib`。

---

## 2. 沙盒访问通道（`'XGDR'` 远程 DRM）

macOS 不同进程对 `/dev/dri` 的沙盒限制分三类，本分支通过统一通道全部覆盖：

| 进程类型 | `/dev/dri` 权限 | 访问路径 |
|---|---|---|
| 普通非沙盒进程 | 允许 `O_RDWR` 与 `ioctl` | 直接 `open("/dev/dri/renderD128", O_RDWR)` + `ioctl` |
| WindowServer | 仅允许 `O_RDONLY`，禁止 `ioctl` | `open(..., O_RDONLY)` 获取实例 minor，ioctl 转发至 `'XGDR'` selector `0` |
| **App Sandbox 沙盒应用**（照片、Goodnotes 等） | **完全禁止** `opendir`/`stat`/`open` `/dev/dri*` | `libdrm` 捕获 `EPERM`/`EACCES`，经 `'XGDR'` selector `2`（`xgDrmOpen`）在内核创建 DRM 实例，以本地管道占位 fd 承载所有 `drmIoctl` / `drmNmxMmap` / `drmGetDevice2`，关闭或进程退出时通过 selector `3` 与 `clientClose()` 自动回收 |

由于 macOS 系统沙盒规则（`system.sb` 的 `(system-graphics)`）默认允许所有图形应用通过 IOKit 打开 `IOAccelerator` 的用户客户端，`'XGDR'` 通道无需关闭 SIP 或修改任何系统沙盒策略即可让全部 App Sandbox 应用获得完整核显 Metal 加速。

---

## 3. 双卡共存隔离策略

- **命名空间隔离**：`build/build_coexist_plugin.py` 在编译期将核显插件的 Objective-C 类名前缀由 `NV` 重写为 `XeGfx`，并将 allowlist（`/Library/GPUBundles/xegfx-allow.txt`）、SPIR-V 缓存（`/Library/GPUBundles/xegfx-mtl/`）与 sysctl 前缀（`debug.xegfxaccel_*`）与独显栈彻底分离。
- **硬件互斥与自动路由**：21LE 机型在 BIOS「核显模式」下隐藏 `10de:28a0`，在「独显直连」下隐藏 `8086:7d55`。系统统一使用一份 `auto` OpenCore 配置，开机守护脚本根据在线 PCI 设备决定是否加载 `XeGfx.kext` 并拉起核显显示管线。
