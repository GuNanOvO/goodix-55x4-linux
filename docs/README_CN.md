# Goodix 55x4 指纹传感器 Linux 驱动

[![CI](https://github.com/GuNanOvO/goodix-55x4-linux/actions/workflows/build.yml/badge.svg)](https://github.com/GuNanOvO/goodix-55x4-linux/actions/workflows/build.yml)

Goodix 55x4 系列（GF3208/GF3268）指纹传感器 Linux 驱动。USB `27c6:5584`、`27c6:55a4`、`27c6:55b4`，常见于 Lenovo ThinkBook、ThinkPad、IdeaPad 及淘宝 DIY 模块。

基于 [TheWeirdDev/libfprint](https://github.com/TheWeirdDev/libfprint)、[jedbillyb/libfprint](https://github.com/jedbillyb/libfprint/tree/goodix-55b4-fixes) 和 [mpi3d/goodix-fp-dump](https://github.com/mpi3d/goodix-fp-dump) 的成果。

[English README](../README.md) · [编译指南](BUILDING.md) · [技术细节](TECHNICAL.md) · [安全说明](SECURITY.md) · [逆向记录](RE_NOTES.md)

---

## 背景

汇顶（Goodix）不提供 Linux 驱动。其传感器出厂固件仅适配 Windows（Intel SGX PSK 方案 + WBDI 框架）。截至 2026 年，**上游 libfprint 未支持 55x4 系列**——Debian/Ubuntu 打包的 libfprint 将 `27c6:55a4` 列为"已知但不支持"。

## 方案

本驱动替换系统 libfprint，提供：

| 能力 | 说明 |
|------|------|
| **硬件识别** | 通过 USB ID 发现传感器（`27c6:5584`、`27c6:55a4`、`27c6:55b4`） |
| **固件兼容** | 接受 `GF3268_RTSEC_APP_*` 与 `GF3208_RTSEC_APP_*`（`10041`、`10056` 及联想原厂 `10062`+ 免刷固件可用） |
| **PSK 自动补给** | 检测到 Windows 写入的 PSK 后自动写入社区密钥并回读校验，无需手动操作 |
| **TLS 与 OpenSSL 3.x** | 修复 PSK 加密套件在 OpenSSL 3.x 下被拒的问题，并在 `>= 10060` 固件自动跳过 `0xd4` |
| **自适应 FDT 阈值** | 从传感器 `FDT_MODE` 回复动态学习每颗芯片的分区手指检测阈值（`base >> 1`），配合主机端空白帧校验，避免误触或卡死在 `FDT UP` |
| **OpenCV 4 / 5 兼容** | 同时支持 `opencv4` 与 `opencv5`（适配 Arch 等滚动发行版） |
| **双系统安全** | systemd 服务在启动时自动校准 PSK，Windows/Linux 切换无感 |
| **TLS 会话预热** | 跨验证重试缓存 TLS 会话，瞬时重新认证 |

## 支持硬件

| USB ID | 芯片 | 已验证平台 |
|--------|------|-----------|
| `27c6:55a4` | GF3208 / GF3268（`10041` 及原厂 `10062` 免刷） | Debian forky/sid, Lenovo ThinkBook 16 G4+ IAP |
| `27c6:55b4` | GF3268（`10041` / `10042` / `10056`） | Void Linux, Lenovo IdeaPad Flex 5；Fedora 44, Lenovo IdeaPad Flex 5 14（[#2](https://github.com/GuNanOvO/goodix-55x4-linux/issues/2)）；Linux Mint 22, Lenovo ThinkPad L490（[#3](https://github.com/GuNanOvO/goodix-55x4-linux/issues/3)） |
| `27c6:5584` | GF3208（原厂 `10042` 免刷） | Ubuntu 26.04.1 LTS, Lenovo IdeaPad 530S-14IKB（[#5](https://github.com/GuNanOvO/goodix-55x4-linux/issues/5)） |

> **已知限制——固件 `GF3268_RTSEC_APP_10024`**：搭载 `GF3268_RTSEC_APP_10024`（搭配 `MILAN_RTSEC_IAP_10013`，如 Lenovo IdeaPad C340-14API、小新 Air-14API 2019 的 `27c6:55b4` 传感器）目前**暂不支持**，PSK 写入命令（`0xe0`）会超时且密钥未生效。请勿盲目刷写固件，排查进展与诊断信息见 [#1](https://github.com/GuNanOvO/goodix-55x4-linux/issues/1)。

## 安装

### 快速：预编译 .deb

> **注意：** Release 产物由 GitHub Actions 自动构建，**未经 GPG 签名**。生产环境建议从源码编译。Release 页面提供 SHA256 校验和验证。

```bash
# 先从同一个 Release 下载 ubuntu-24.04 的 .deb 和 SHA256SUMS。
sha256sum -c SHA256SUMS  # 校验完整性
sudo dpkg -i goodix-gf32xx-driver_*.deb
sudo apt install --fix-broken -y
```

从 [Releases](https://github.com/GuNanOvO/goodix-55x4-linux/releases) 下载。CI 当前仅构建 Ubuntu 24.04；Debian、Arch 等系统请从源码编译。.deb 只提供运行时库，不覆盖发行版的开发头文件和 GIR 文件。

### 从源码编译

```bash
git clone https://github.com/GuNanOvO/goodix-55x4-linux.git
cd goodix-55x4-linux
sudo ./tools/install.sh
```

安装脚本自动处理依赖、编译驱动并写入 udev 规则。PSK 辅助服务会被安装，但默认不启用；驱动本身会在激活时配置 PSK。需要开机辅助服务时，可执行 `sudo env INSTALL_PSK_SERVICE=1 ./tools/install.sh`。详见 [BUILDING.md](BUILDING.md)。

### 一次性：刷固件（可选，10062+ 原厂固件通常无需刷写）

> **说明：** 如果传感器已是 `GF3208`/`GF3268_RTSEC_APP_10062`（或 `10056`），现在可直接免刷固件使用。若固件为 `10024`，请勿盲目刷写（见 [#1](https://github.com/GuNanOvO/goodix-55x4-linux/issues/1)）。

> **警告：** 固件刷写工具以 root 权限运行第三方 Python 代码，直接与 USB 传感器通信。执行前请审阅 [mpi3d/goodix-fp-dump](https://github.com/mpi3d/goodix-fp-dump) 源码。刷写前工具会自动备份当前固件。

如果你的传感器从未被本驱动接触过，可能需要刷入社区固件**一次**。这是因为传感器片上固件决定了 PSK 和协议版本。

```bash
git clone --recurse-submodules https://github.com/mpi3d/goodix-fp-dump.git
cd goodix-fp-dump
python3 -m venv .venv && source .venv/bin/activate
pip install pyusb crcmod python-periphery spidev
sudo systemctl stop fprintd
python3 -c "import driver_55x4; driver_55x4.main(0x55a4)"
sudo systemctl start fprintd
```

一次性步骤完成后，PSK 自动补给机制处理后续所有场景。

## 使用

```bash
# 安装 fprintd
sudo apt install -y fprintd libpam-fprintd

# 录入指纹
fprintd-enroll -f right-index-finger $USER

# 验证
fprintd-verify $USER
#   verify-match     → 正确手指
#   verify-no-match  → 错误手指（预期行为）

# 启用系统级指纹认证（sudo / 登录 / 锁屏）
sudo pam-auth-update
# 勾选 "Fingerprint authentication" → 确认
```

## 源码安装脚本的安装内容

| 路径 | 用途 |
|------|------|
| `/usr/lib/x86_64-linux-gnu/libfprint-2.so*` | 含 goodixtls55x4 驱动的 libfprint |
| `/etc/udev/rules.d/99-goodix-fp.rules` | USB 设备权限（`0660 plugdev`） |
| `/usr/local/bin/goodix-psk-autofix` | PSK 检测与自动修复脚本 |
| `/etc/systemd/system/goodix-psk-autofix.service` | 可选服务，显式启用后在 fprintd 之前运行 |

## 双系统

Windows/Linux 切换会导致 PSK 被重写。本驱动自动处理：

```
启动后第一次指纹激活
  → 驱动读取传感器 PSK 哈希
  → 不匹配？驱动写入社区密钥
  → 建立 TLS 连接并采集指纹
```

可选的开机辅助服务可以提前完成检查，并在写入后复核哈希。Windows 使用传感器时可能再次配置自己的 PSK。

## 问题排查

### "failed to claim device"

有进程占用了设备，通常是 fprintd 本身。

```bash
sudo systemctl restart fprintd
```

### fprintd-list 看不到设备

检查 USB 设备可见性：

```bash
lsusb -d 27c6:
# 期望输出: "Shenzhen Goodix Technology Co.,Ltd. Goodix FingerPrint Device"
```

如果设备可见但 fprintd 不识别，udev 规则可能未加载：

```bash
sudo udevadm control --reload-rules && sudo udevadm trigger
```

### 录入指纹时卡住 / 误判手指按压

手指检测（FDT）阈值因传感器个体而异：驱动会从传感器自身的 `FDT_MODE` 回复中读取各区域本底值并动态推导阈值，从而避免空盘误判手指按下或卡死在 `FDT UP` 阶段。排障时可通过以下环境变量控制（设置在 `fprintd` 服务环境中）：

- `GOODIX55X4_FDT_LEARN=0` — 禁用动态学习，强制回退到编译内置的静态阈值表。
- `GOODIX55X4_TOUCH_DIFF=<n>` — 主机端判定有效按压所需的单像素平均背景差值（默认 `300`）。

开启 `G_MESSAGES_DEBUG=all` 后，`fprintd` 日志会打印学到的阈值（`FDT thresholds learned from sensor: ...`）或回退原因。

如果设备仍无法检测到手指，可以用 [goodix-fp-dump](https://github.com/mpi3d/goodix-fp-dump) 的 `run_55a4.py` 脚本验证传感器能正常采图，并附带上述日志提 Issue。

### "Device reported an error: Cannot run while suspended"

传感器过热或超时。等待 30 秒重试即可。

## 修改说明

本驱动 fork 自 `TheWeirdDev/libfprint`（`55b4-experimental`），整合了 [PR #3](https://github.com/TheWeirdDev/libfprint/pull/3)（jedbillyb）的 14 个 commit：

- PSK 自动补给（不匹配时写入，匹配时跳过）
- PSK 写入帧格式修复（未初始化结构体 → 显式 payload）
- 固件版本前缀匹配（`GF3268_RTSEC_APP_*`）
- OpenSSL 3.x PSK 加密套件启用
- 多个命令的 payload 大小修复
- TLS 会话预热缓存
- sigfm 匹配阈值优化

加上我们的扩展：图像路由修复（cmd `0xd0` 接受）、udev 规则、PSK 自动修复服务、CI/CD 流水线、安全加固。

完整技术文档见 [TECHNICAL.md](TECHNICAL.md)。

## 安全

社区 PSK 是硬编码和公开的。TLS 通道提供**传输加密**（防止 USB 总线被动嗅探），但**不对主机进行身份认证**。指纹模板存储在 `/var/lib/fprint/`（0600）和传感器 MCU（加密通道）中。OpenSSL `@SECLEVEL=0` 配置仅作用于进程内传感器 socketpair，不影响系统其他 TLS 连接。USB 设备权限限制为 `plugdev` 组（`0660`），非全局可写。

详见 [SECURITY.md](SECURITY.md)。

## 许可

LGPL-2.1

## 致谢

本项目基于以下开源工作：

- [TheWeirdDev/libfprint](https://github.com/TheWeirdDev/libfprint) — goodixtls 驱动原作
- [jedbillyb/libfprint](https://github.com/jedbillyb/libfprint/tree/goodix-55b4-fixes) — PSK 补给、OpenSSL 修复、固件匹配
- [mpi3d/goodix-fp-dump](https://github.com/mpi3d/goodix-fp-dump) — 固件刷写与 PSK 配置工具
- [goodix-fp-linux-dev](https://github.com/goodix-fp-linux-dev) — 社区固件维护

KDE 锁屏使用独立的 `kde-fingerprint` PAM 配置。密码通道 `kde` 应与指纹通道分开，避免重复申请设备；修改 `common-auth` 不会自动改变独立指纹通道的重试次数。

本驱动在电脑端用 SIGFM/OpenCV 匹配；模板由 fprintd 保存在 `/var/lib/fprint/`，并非由本驱动存入 MCU。
