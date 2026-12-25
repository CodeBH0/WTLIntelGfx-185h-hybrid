# 更新日志（185H 个人存档）

本文件记录 `WTLIntelGfx-185h-hybrid` 在 ThinkBook 16+ 2024（Core Ultra 9 185H / Meteor Lake `8086:7d55`）上的个人适配与修复历程。

---

## 2026-12-26

### v2.6.0-185h：10-bit/HDR10 与 30-bit 零拷贝直翻、跨重启背光记忆、Phase 4 UI 性能收口与 60/120/165 Hz 硬件高刷
- **10-bit 桌面、HDR10 与原生 30-bit `'l10r'` 零拷贝直翻（`XeGfxIntelFB 0.25 → 0.27` / `XeGfxAccel 0.9.20 → 0.9.21`）**：
  - `XeGfxIntelFB` 实现 Display 14 10-bpc VDSC 1.1 PPS（VESA Table E-5 RC 参数）、`TRANS_DDI_BPC_10`、`PIPE_MISC_BPC_10`、`TRANS_MSA_10_BPC`、`PLANE_CTL_FORMAT_XRGB_2101010` 及 8-bpc 链路兜底回退；支持 CTA-861 PQ EDID 检测、`0x5xx00` HDR10 BT.2100 孪生模式、DP 1.4a HDR Static Metadata SDP 与 VSC BT.2020 SDP。
  - 复用 `nvfb10bit=1` / `nvfbhdr=1` / `nvfb30bitexp=1` 开关（另支持 `xeintelfb10bit` / `-xeintelfbno10bit` / `-xeintelfbnohdr` 逃生）。
  - `XeGfxAccel` 零拷贝 `xeflip` 原生直翻 `'l10r'`（同 VBlank 原子切换 `PLANE_CTL`），并提供 64-bit 整型无 SIMD 的 `'BGRA'`/`'l10r'`/`'RGhA'` 拷贝回退路径。
  - **修复 8-bit ↔ 10-bit 切换红屏闪烁（`0.27` / `0.9.21`）**：`xifbMtlSwitchScanout` 期间保持 `PLANE_CTL` 匹配旧缓冲像素格式（消除 8-bit `ARGB8888` Alpha=`0xFF` 被错读成 10-bit 纯红的 ~500 ms 闪烁），由 `XeGfxAccel`（`xeflip` 首帧直翻或早期拷贝路径 `sfence` 后）原子切换 `PLANE_CTL`。
- **跨重启与跨卡内屏背光记忆（`XeGfxIntelFB 0.26 → 0.27`）**：
  - 新增 `xifb_backlight.h`，与 NullMoth 共用 NVRAM 变量 `/options/nullmoth-backlight`（v2 3 字节小端 `0..65535`，兼容旧 1 字节/v1），Intel↔Intel 与 Intel↔NVIDIA 重启后均保持上次关机前亮度。
  - `XeGfxIntelFramebuffer::start()` 映射 BAR0 后立即恢复 PWM；`XeGfxBacklight` 切换为 4 键 `0..65535` 协议（`brightness`/`linear-brightness` 互同步、`brightness-probe`↔`linear-brightness-probe` 互同步）、拦截启动满亮与电源态 `255` 覆盖，并采用 2 s 防抖落盘。
- **Phase 1–4 全链路 UI 性能优化（`XeGfx 0.0.57 → 0.0.59` / `XeGfxAccel 0.9.17 → 0.9.21` / `XeGfxMTLDriver` Phase 4）**：
  - **Metal 插件与 ANV**：引入 `ic2`、`nobusy`、`surfkey`、`poolkeep`、Mesa ANV `slabmap` 与 `ebsel v3` 按命令缓冲选择性 BO 提交（`avg_bo 228.3 → 48.0`、`uptr 170.1 → 0.2`），修复 `tileload` 渲染残影并收敛 8-slot `fbloop`。
  - **内核栈**：`XeGfx 0.0.59` 实现 GuC/SLPC 调频、PFN pctrie + slab、`sg_kmalloc→kmalloc`、`shmem_batch=8`、`nc_reuse=256`、`user_coalesce=1` 与 `ws_high_pid` 高优调度；`XeGfxAccel` 支持 2 线程并行 CLWB 写回、扫描线精准唤醒与开机竞态修复。
  - **实测收益**：60 Hz 台前调度重负载 9 轮镜像 A/B `fps 39.6 → 46.8/s (+18.2%)`、`sub 1061.9 → 353.0 ms (-66.8%)`、`p95 39.16 → 33.76 ms`、零残影；120 Hz 日用桌面 `present 118.8 FPS`、`blur 82.2 FPS`。
- **Display 14 原生 60 / 120 / 165 Hz 硬件刷新率切换（`XeGfxIntelFB 0.24`）**：
  - 支持 `/Library/NullMoth/edid-override/` EDID/DisplayID 覆盖与 3200×2000 60/120/165 Hz 硬件切换（C10 PHY HBR3、CDCLK、双 VDSC 引擎、全寄存器快照回滚）。
- **发行包与安装脚本升级**：纳入 `com.nullmoth.xegfx-shmem-batch.plist` 与最新 `xegfx-watch`；`install.sh` / `uninstall.sh` 重建 `AuxKC` 新增 `-p` 兜底以防止无代码 `NMTrustList.kext` 被 `kmutil` 静默丢弃；`build_release_tarball.py` 自动校验签名与脚本语法。

---

## 2026-12-07

### v2.0.0-185h：开机直进 Metal 态、OpenCore 单次禁用逃生入口与完整发行打包
- **OpenCore 单次禁用逃生通道（`XeGfxSafe.efi` + `-xegfxoff`）**：
  - 新增独立 freestanding UEFI 应用 [efi/xegfx-safe/XeGfxSafe.c](efi/xegfx-safe/XeGfxSafe.c) 与构建脚本 [efi/xegfx-safe/build_efi.py](efi/xegfx-safe/build_efi.py)，在 OpenCore 菜单提供 `XeGfx: Start once without Intel GPU Metal`（向 Apple NVRAM `boot-args` 追加 `-xegfxoff`，依赖 `NVRAM.Delete` 在下次重启自动清除，不覆盖 NullMoth 的 `NullMothSafe.efi`）。
  - 统一 `-xegfxoff` 语义：禁用 `XeGfx`、`XeGfxAccel`、`XeGfxAGDC`、`run_stages.py` 与 `xegfx-watch`，同时保留 `XeGfxIntelFB` 提供纯软件安全桌面（避免 21LE GOP 显存位于 BAR 外导致黑屏）。
- **开机直接进入 Metal 3 加速桌面**：
  - `XeGfx.kext` 新增 `0x7d558086` PCI 匹配（`XeGfxResidentPCI`），内置 `xegfx.gtawake=2`，开机自动推进 stages 1–7（受 `xegfx=1`、`-xegfxoff`、`-xegfxnoauto` 门控；BIOS 独显直连下无 `8086:7d55` 零加载）。
  - `XeGfxAGDC.kext` 监听 `XeGfxIntelFramebuffer` 发布并带早启动重试，自动开启 `AGDC=1` 与 `K5=1`。
  - `XeGfxAccel.kext` 自动注册 head 4 display pipe 与 `iop=1`，并在 `XeGfxIntelFB` 完成 `enableController()`（`XeGfxControllerReady=true`）后自动补发 `deliverModeChange()`，消除早期空指针 panic 与 `pipe->active=0` 黑屏。
  - `run_stages.py` 检测到内核已就绪时直接记录退出，不再 `kickstart -k WindowServer`；`xegfx-watch` 零拷贝翻屏启用延迟由 30 s 缩至 3 s。
- **完整包与 EFI 配置脚本**：新增 [package/install.sh](package/install.sh)、[package/uninstall.sh](package/uninstall.sh)、[package/configure-efi-escape.py](package/configure-efi-escape.py)、[package/build_release_tarball.py](package/build_release_tarball.py) 与 [package/安装说明.md](package/安装说明.md)。

### 修复 App Sandbox 沙盒应用 Metal 不可用（照片不渲染 / Goodnotes 崩溃）
- **`XeGfx.kext`**：在 `xg_fd.cpp` 记录 devfs 节点槽位名称映射，新增 `xg_fd_remote_open()` / `xg_fd_remote_close()`，并通过 `XeGfxResident::callPlatformFunction` 暴露 `"xgDrmOpen"` / `"xgDrmClose"`。
- **`XeGfxAccel.kext`**：扩展 `'XGDR'`（`IOAccelXeGfxDRMClient`）用户客户端，新增 selector `2`（远程打开 DRM 节点）与 selector `3`（远程关闭），在 `initWithTask` 记录所属 PID 并在 `clientClose` / `free` 自动回收全部未关闭实例，防止进程异常退出造成内核句柄泄漏。
- **`libdrm.2.dylib`**：新增 [userland/patches/libdrm-xegfx-sandbox.patch](userland/patches/libdrm-xegfx-sandbox.patch)，当沙盒进程访问 `/dev/dri` 触发 `EPERM`/`EACCES` 时，在 `drmGetDevices2`、`drmGetDevice2` 与 `drmXeGfxOpen` 中自动回退到 `'XGDR'` 远程打开 `renderD128` 并以管道占位 fd 承载 ioctl 与映射。
- **实机验证**：重启进入核显模式后，「照片」应用内图片恢复正常渲染，Goodnotes 不再因 Metal 设备为空触发断言崩溃。

### 修复 I-116 核显整机假死（`XeGfx 0.0.51`）
- 抓获 panic 现场确认根因为 `linux_synchronize_rcu()` 持全局关中断自旋锁 `xg_thread_lock_mtx` 调用 `ck_epoch_synchronize_wait()`，在 `sched_bind()` 为空操作时引发跨核 AB-BA 死锁。
- 在 `ck_epoch_synchronize_wait()` 放锁休眠 1 tick，实机长时间运行不再出现整机卡死，最大关中断耗时降至约 `21 μs`，无内存泄漏。

### 核显显示流畅度与异步翻屏优化（`XeGfxAccel 0.9.11` + Metal 插件底座升级）
- **`XeGfxAccel 0.9.11`**：将 `xeflip` 零拷贝槽跨扩大至 32 MiB（适配 3200×2000 内屏），实现 64 槽位单槽精准唤醒同步、`surface_gpu_wait_ms=250` 与异步流水线翻屏（`xeflip_async=1`）。
- **`XeGfxMTLDriver.bundle`**：升级至 3.1 / Smoother V1.6 插件底座，加入 ANV `nvmtl_host_range_writable` 只读宿主页拦截，修复只读页导入导致的设备丢失；桌面流畅度显著提升，Dock 图标串色消失。

---

## 2026-12-04 ~ 2026-12-05

### 核显点亮与双卡静态隔离共存（ThinkBook 16+ 21LE）
- 恢复 `XeGfxIntelFB 0.14` 的 `bootvram` 补丁（`xifbAddConsoleRange`、`IOFBDependentID/Index`、NVRMTiming、VBL 与 `XeGfxBacklight`），解决本机 GOP 显存位于 BAR 外导致 WindowServer 无法打开 framebuffer 的问题。
- 新增 [build/build_coexist_plugin.py](build/build_coexist_plugin.py)，将核显 Metal 插件、ObjC 类名、allowlist 与 SPIR-V 缓存目录完全独立，与 NullMoth 独显栈静态隔离共存。
- 配合单份 `auto` OpenCore 配置与 PCI 感知守护脚本，实现「BIOS 切核显/独显直连即自动切换驱动」，双向回归验收通过。

---

## 上游基线（`861757f` 之前）

- 本分支分叉自上游 `WTLIntelGfx` 提交 `861757f`（`n-384`：25G416 环境下 Intel GPU 运行 WindowServer + texture barrier 快照刷新）。
- 上游已完成基础 FreeBSD LinuxKPI/i915 移植、GuC 提交、Mesa ANV 与 `libdrm` macOS 适配及早期 WindowServer `O_RDONLY` + `'XGDR'` ioctl 通道。
