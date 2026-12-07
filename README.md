![Gemini](https://img.shields.io/badge/AI-Gemini-4285F4)
![GPT](https://img.shields.io/badge/AI-GPT-10A37F)
![DeepSeek](https://img.shields.io/badge/AI-DeepSeek-4D6BFE)

# WTLIntelGfx-185h-hybrid

> **说明**：本仓库为个人适配与优化进度存档，主要围绕本机环境持续迭代。因个人精力有限，无法及时响应或处理所有 Pull Request 与 Issue。

## 本机环境

- **机型**：Lenovo ThinkBook 16+ 2024 IMH（21LE）
- **处理器 / 核显**：Intel Core Ultra 9 185H / Intel Arc Graphics（Meteor Lake Xe-LPG，`8086:7d55`）
- **独显（共存）**：NVIDIA GeForce RTX 4060 Laptop GPU（`10de:28a0`，搭配 NullMoth 驱动栈）
- **内屏**：3200×2000（原生 EDID 60Hz / 165Hz）
- **系统版本**：macOS Tahoe 26.7.1（Build `25G241`）

## 当前可用状态

- BIOS「核显模式」下**开机直接进入 Metal 3 加速桌面**（内核自动推进 stages 1–7、AGDC/K5、head 4 display pipe 与 `iop=1`，无需 WindowServer 二次重启），背光调节与日常流畅度可用。
- 提供独立 OpenCore 单次禁用逃生工具 `XeGfxSafe.efi`（`XeGfx: Start once without Intel GPU Metal`，向 NVRAM 追加 `-xegfxoff` 退回 `XeGfxIntelFB` 纯软件安全桌面，下次重启自动恢复；不覆盖 NullMoth 的 `NullMothSafe.efi`）。
- 与 NullMoth 独显栈静态隔离共存，通过 BIOS 切换「核显模式 / 独显直连」即可自动切换驱动。
- 常见 App Sandbox 沙盒应用（如系统「照片」、Goodnotes 等）可正常使用核显 Metal。
- 核显休眠唤醒（S3/S0ix）、动态 modeset 以及 BIOS 混合模式热切换仍未支持。

具体改动记录、安装说明与技术细节请直接查看：

- [完整包安装与卸载说明（package/安装说明.md）](package/安装说明.md)
- [更新日志（CHANGELOG.md）](CHANGELOG.md)
- [驱动工作原理（docs/HOW-IT-WORKS.md）](docs/HOW-IT-WORKS.md)
- [用户态构建说明（userland/BUILD.md）](userland/BUILD.md)
- [第三方源码与许可证说明（xkpi/NOTICE.md）](xkpi/NOTICE.md)

## 鸣谢与许可证

本项目基于 [watchthelight/WTLIntelGfx](https://github.com/watchthelight/WTLIntelGfx)（上游 `861757f`）与 NullMoth 开源生态进行个人适配，各组件遵循其原有许可证，详见 `LICENSE`、`NOTICE`、[xkpi/NOTICE.md](xkpi/NOTICE.md) 及 [licenses/PolyForm-Noncommercial-1.0.0.md](licenses/PolyForm-Noncommercial-1.0.0.md)。
