# gxfp5120-fast — Goodix GXFP5120 指纹驱动（HUAWEI KLVD-WXX9 / ITE EC）

> 版本 **v0.14（fast-v14）** · 2026-12-05 · 状态：**实验性，已实机验证**
> 单次验证 **touch→frame 202–227ms**，同指匹配约 6/8，异指 2/2 正确拒绝。

本仓库提供一套针对 **HUAWEI KLVD-WXX9**（Goodix GXFP5120 指纹传感器，ITE EC 固件 `GF_ITE_EC_20066`）的 libfprint 驱动与安装包，适配 **Deepin 25（x86_64）**：内核 6.18.x、fprintd 1.94.x、libfprint 1.94.9、OpenSSL 3.x。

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

## 4. 可配置参数

通过 fprintd drop-in 设置（`/etc/systemd/system/fprintd.service.d/gxfp5120.conf`），修改后 `systemctl daemon-reload && systemctl restart fprintd`：

| 环境变量 | 默认 | 说明 |
| --- | --- | --- |
| `GXFP5120_TOUCH_TIMEOUT` | 300 | 等待手指的秒数（登录界面最长触摸窗口） |
| `GXFP5120_KEEPALIVE_MS` | 800 | keepalive 单次窗口毫秒 |
| `GXFP5120_KEEPALIVE_RETRIES` | 8 | keepalive 次数（0=关闭） |
| `GXFP5120_FAIL_RETRIES` | 0 | 失败自动重试次数；0=保持 deepin 三次机会逻辑 |
| `GXFP5120_FAST` | 未设置 | 设为 `0` 可回退稳定路径 |

## 5. 已知问题

- 登录/锁屏"首触不触发"：deepin-authenticate 的指纹模块在 ~1s 就绪检查失败时会取消验证（客户端行为，见 doc/PSK 与日志分析）；
- 登录界面三次机会计数：`FAIL_RETRIES=0`（默认）时保持原有提示，不要随意开启；
- 覆盖 5/6 区域时匹配分数偏低，建议指腹完整覆盖、贴稳；
- EC 偶发重放可能导致单次失败；异常时先 `tools/cprobe ... --recover`，仍异常冷复位（插电、长按电源 40 秒）；
- 锁屏/登录"暂停"问题属 deepin-authenticate 状态机，与驱动无关。

## 6. 安全与法律

- 安装脚本**不修改 PAM/登录管理器/polkit**；设备节点 `0600 root`；fprintd 仅获 `DeviceAllow=/dev/gpiochip0`；
- 本仓库不含 PSK、指纹模板或本机数据；
- 驱动源码 LGPL-2.1-or-later，包含对上游项目的参考/移植；libfprint 1.94.9（LGPL-2.1+）；
- 与 Goodix/Huawei 无关；实验性项目，使用风险自负（EC 异常需冷复位）。

## 7. 仓库结构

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
└── dist/              # Release 安装包（由 maintainer 生成）
```

## 8. 维护者发布清单

1. 不提交 `psk.bin`、模板、日志、`.research`；
2. `sha256sum -c` 通过后再打 Release；
3. 附 `LICENSE`/`NOTICE`，注明上游与 libfprint 来源；
4. 先私有仓库验证，再公开；
5. Release 附 `sha256sums.txt` 与安装/回滚说明。
