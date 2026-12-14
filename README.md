# gxfp5120-fast — Goodix GXFP5120 指纹驱动（HUAWEI KLVD-WXX9 / ITE EC）

> 版本 **v0.30（fast-v30）** · 2026-12-14 · 状态：**实验性，已实机验证**
> 单次验证 **touch→frame 约 200–230ms**；同指匹配约 6/8，异指 2/2 正确拒绝。

本仓库提供针对 **HUAWEI KLVD-WXX9**（Goodix GXFP5120，ITE EC 固件 `GF_ITE_EC_20066`）的 libfprint 驱动与安装包，适配 **Deepin 25（x86_64）**：内核 6.18.x、fprintd 1.94.x、libfprint 1.94.9、OpenSSL 3.x。

> **适用硬件仅限同型号/同 EC 固件**（ACPI `GXFP5120`、SPI1 CS0 10MHz、GpioInt line 279）。其他 Goodix 传感器（MOC、GF3658 等）不兼容。

---

## 1. 与上游项目的关系

- 本项目在研究与实现中**参考**了 [strenica/gxfp5120-linux](https://github.com/strenica/gxfp5120-linux)（LGPL-2.1-or-later）的传输/时序编排与 PSK 提取思路，并针对本机硬件独立实现 C 驱动、匹配与安装包。
- **不是上游的直接 fork，不能与上游互换**：
  - 上游目标：Huawei MateBook D 14 (2020)，Goodix GF3658 "Milan"，EC `GF_ITE_EC_20063_GF3658`，spidev0.0/gpio17，libfprint 1.94.100，SigFM 匹配；
  - 本项目：HUAWEI KLVD-WXX9，GXFP5120，EC `GF_ITE_EC_20066`，spidev1.0/GPIO 279，libfprint 1.94.9，dense NCC + 双帧 best-of-two。
- 上游代码/文档版权归其作者；本项目遵循 **LGPL-2.1-or-later**，详见 `LICENSE` 与 `NOTICE`。

## 2. PSK 政策（重要，请先读）

- 上游 README 明确：**"Never publish or share this file — it is unique to your sensor."**
- PSK 是**每台传感器独有**的 32 字节 TLS 密钥，由 Windows 的 DPAPI 密封缓存生成；**本仓库/Release 不包含 `psk.bin`**。
- 获取方式：在你**自己的 Windows 安装**中提取（可参考上游 `bringup/psk-unseal-windows.ps1`），得到 32 字节文件后：
  - 安装时：`sudo bash install-driver.sh --psk /path/to/psk.bin`
  - 或提前放入 `/etc/gxfp5120/psk.bin`（权限 `0600`）
- **切勿**把 PSK、`/var/lib/fprint`（指纹模板）、日志或本机调试产物提交到仓库/Issue。

## 3. 安装 / 卸载

> 详细步骤见 **[INSTALL.md](INSTALL.md)**（含 PSK 获取、校验、配置、卸载、故障处理）。

```bash
# 1) 校验发布包
sha256sum -c sha256sums.txt

# 2) 预检（不修改系统）
sudo bash install-driver.sh --dry-run --psk /path/to/psk.bin

# 3) 安装
sudo bash install-driver.sh --psk /path/to/psk.bin

# 4) 验证
fprintd-enroll      # 按提示注册（3 次按压）
fprintd-verify

# 5) 卸载（保留 PSK；--purge-psk 可一并删除）
sudo bash uninstall-driver.sh [--purge-psk]
```

安装脚本的行为：预检硬件/系统/文件 → 备份发行版 libfprint → 安装驱动库 → 安装 PSK（0600）→ udev/modules-load/tmpfiles → fprintd drop-in → 重启 fprintd 与 deepin-authenticate；失败自动回滚。

## 4. 主要特性（until v0.30）

- **快速采集**：双发 arm/0x20、覆盖不足重武装、双帧 best-of-two；
- **重放与延迟治理**：入口探测/深排、d4 洪泛救援、取消路径排空、周期结束排空（200ms 安静阈值）；
- **锁屏/登录路径（Identify）**：v0.29 起与 Verify 一样使用双帧 + 60–69 模糊重试；
- **keepalive**：验证/识别开始后 800ms 无触摸 → retry，让 fprintd 在同一动作内重启；次数有限（默认 8 次）；
- **抬手门控**：距上次成功取帧 <2s 时先在 1.5s 内确认手指抬起，避免"未抬手就重试"的坏帧；
- **休眠/唤醒**：BOOTTIME 检测 + `dev_suspend`/`dev_resume`，唤醒后自动重建 EC 会话；
- **失败计数**：`GXFP5120_FAIL_RETRIES=0` 默认保持 deepin 三次机会逻辑；
- **修复**：v0.30 修复 keepalive 清零竞态（清零移到完成回调）。

## 5. 可配置参数

通过 fprintd drop-in 设置（`/etc/systemd/system/fprintd.service.d/gxfp5120.conf`），修改后 `systemctl daemon-reload && systemctl restart fprintd`：

| 环境变量 | 默认 | 说明 |
| --- | --- | --- |
| `GXFP5120_TOUCH_TIMEOUT` | 300 | 等待手指的秒数（登录界面最长触摸窗口） |
| `GXFP5120_KEEPALIVE_MS` | 800 | keepalive 单次窗口毫秒 |
| `GXFP5120_KEEPALIVE_RETRIES` | 8 | keepalive 次数（0=关闭） |
| `GXFP5120_FAIL_RETRIES` | 0 | 失败自动重试次数；0=保持 deepin 三次机会逻辑 |
| `GXFP5120_KEEPALIVE` | 未设置 | 设为 `0` 关闭 keepalive |
| `GXFP5120_FAST` | 未设置 | 设为 `0` 可回退稳定路径 |

## 6. 已知问题与限制

- **客户端限制**：deepin-authenticate 每次 identify 约 3–4s 预算，失败约 3 次后停在提示（如"请清洁手指后验证"），切换认证方式才重置；驱动无法解除该计数；
- **EC 重放积压**：EC 输出缓冲会重放 ACK，积压 10–20 包时入口/结束排空需 1–2s，可能逼近客户端预算；v0.26–v0.30 已做多级缓解；
- **首触窗口**：登录页出现后驱动需 open/握手/武装（约 1–1.5s），此窗口内触摸可能被忽略——建议看到"请把手指"提示后再触摸；
- **覆盖不足**：5/6 覆盖时分数偏低；脏手指/干燥手指易 60–69 或 <60；
- **锁屏"暂停"**：deepin-authenticate 状态机问题，与驱动无关；切换认证方式可恢复；
- **EC 异常**：先 `tools/cprobe ... --recover`，仍异常冷复位（插电、长按电源 40 秒）。

## 7. 安全与法律

- 安装脚本**不修改 PAM/登录管理器/polkit**；设备节点 `0600 root`；fprintd 仅获 `DeviceAllow=/dev/gpiochip0`；
- 本仓库不含 PSK、指纹模板或本机数据；
- 驱动源码 LGPL-2.1-or-later，包含对上游项目的参考/移植；libfprint 1.94.9（LGPL-2.1+）；
- 与 Goodix/Huawei 无关；实验性项目，使用风险自负（EC 异常需冷复位）。

## 8. 仓库结构

```
gxfp5120-fast/
├── README.md
├── LICENSE            # LGPL-2.1-or-later
├── NOTICE             # 上游/先行项目署名
├── CHANGELOG.md
├── install/           # 安装/卸载脚本（公开版，不含 PSK）
├── driver/            # gxfp5120 驱动源码
├── patches/           # libfprint 1.94.9 集成 patch
├── tools/             # cprobe、构建脚本
├── docs/PSK.md        # PSK 提取与安全说明
├── docs/指纹识别处理过程.md  # 处理流程与逻辑关系
└── dist/              # Release 安装包（由 maintainer 生成）
```

## 9. 维护者发布清单

1. 不提交 `psk.bin`、模板、日志、`.research`；
2. `sha256sum -c` 通过后再打 Release；
3. 附 `LICENSE`/`NOTICE`，注明上游与 libfprint 来源；
4. 先私有仓库验证，再公开；
5. Release 附 `sha256sums.txt` 与安装/回滚说明。
