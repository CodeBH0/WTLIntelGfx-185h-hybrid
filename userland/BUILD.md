# 用户态组件构建说明（libdrm / Mesa ANV / XeGfxMTLDriver）

本文记录在 x86_64 macOS 上构建核显用户态组件（`libdrm.2.dylib`、`libvulkan_intel.dylib` 与 `XeGfxMTLDriver.bundle`）的方法与补丁顺序。

---

## 1. 上游源码与补丁清单

| 组件 | 上游提交 | 按顺序应用的补丁 |
|---|---|---|
| `libdrm` | `b97cbde15c5c3abfe44d78e8f57139e50f612fec`（2.4.134） | 1. `patches/libdrm-macos.patch`<br>2. `patches/libdrm-xegfx.patch`<br>3. `patches/libdrm-xegfx-sandbox.patch`（App Sandbox `'XGDR'` 远程 DRM 通道） |
| `Mesa`（ANV） | `bffd91947efc1932da99aca69fc540d6d4201b0c`（26.3.0-devel） | 1. `patches/mesa-macos.patch`<br>2. `patches/mesa-xegfx.patch` |

> 注：修复 App Sandbox 沙盒问题（照片不渲染 / Goodnotes 崩溃）只需重新编译 `libdrm.2.dylib` 并更新内核 `XeGfx.kext` / `XeGfxAccel.kext`，**无需重新编译 Mesa ANV**。

---

## 2. 快速编译 `libdrm.2.dylib`（无需 Meson / Ninja）

下载并解压 `libdrm` `b97cbde` 源码后，按顺序打上三份补丁，直接用 Apple `clang` 即可在 2 秒内产出 `libdrm.2.dylib`：

```bash
# 1. 生成 fourcc 静态表
python3 gen_table_fourcc.py include/drm/drm_fourcc.h generated_static_table_fourcc.h

# 2. 生成最小 config.h
cat << 'EOF' > config.h
#define HAVE_ALLOCA_H 1
#define HAVE_SYS_SYSCTL_H 1
#define HAVE_OPEN_MEMSTREAM 1
#define HAVE_VISIBILITY 1
#define UDEV 0
#define _GNU_SOURCE 1
EOF

# 3. 编译并签名
xcrun clang -arch x86_64 -mmacosx-version-min=11.0 -O2 -dynamiclib -fvisibility=hidden \
  -compatibility_version 2.0.0 -current_version 2.0.0 \
  -install_name @loader_path/libdrm.2.dylib \
  -I. -Iinclude/drm -include config.h \
  xf86drm.c xf86drm_xegfx.c xf86drmHash.c xf86drmRandom.c xf86drmSL.c xf86drmMode.c \
  -framework IOKit -o libdrm.2.dylib
codesign --force --sign - libdrm.2.dylib
```

替换 `/Library/GPUBundles/XeGfxMTLDriver.bundle/Contents/MacOS/libdrm.2.dylib` 后，必须重新签名整个 bundle 并校验：

```bash
sudo codesign --force --sign - /Library/GPUBundles/XeGfxMTLDriver.bundle/Contents/MacOS/libdrm.2.dylib
sudo codesign --force --sign - /Library/GPUBundles/XeGfxMTLDriver.bundle
codesign --verify --deep --strict /Library/GPUBundles/XeGfxMTLDriver.bundle
```

---

## 3. 完整 Mesa ANV 构建（可选）

如需从头重编 `libvulkan_intel.dylib`，可参考 `scripts/` 下的构建脚本：
1. `scripts/env.sh`：配置 `SDKROOT`、`MACOSX_DEPLOYMENT_TARGET` 与工具链路径。
2. `scripts/build_libdrm.sh`：构建核心 `libdrm`（关闭 `-Dintel` 以避免依赖 `libpciaccess`）。
3. `scripts/build_host_clc.sh`：构建宿主机 `mesa_clc` 与 `vtn_bindgen2`。
4. `scripts/build_mesa.sh`：以 `-Dvulkan-drivers=intel -Dllvm=disabled -Dmesa-clc=system` 构建 `libvulkan_intel.dylib`（最低系统版本 `14.4`，因 `futex.c` 使用 `os_sync_wait_on_address`）。

---

## 4. 构建共存隔离版 `XeGfxMTLDriver.bundle`

使用仓库根目录的 [build/build_coexist_plugin.py](../build/build_coexist_plugin.py)：

```bash
python3 build/build_coexist_plugin.py <Vulkan-Headers/include> <现有运行库目录>
```

固定复用仓库内的 `out/Metal/`。编译和签名校验成功后覆盖同名产物。不要按实验或版本另存 bundle，回滚使用统一备份系统。

脚本会自动将 Objective-C 类名重写为 `XeGfx*`、隔离 allowlist 与缓存路径、拷贝并修正 `@loader_path/libdrm.2.dylib` 链接路径，并完成嵌套 ad-hoc 签名与 `codesign --verify --deep --strict` 校验。
