# 安装说明（gxfp5120-fast v0.30 / fast-v30）

> 适用于 **HUAWEI KLVD-WXX9**（Goodix GXFP5120 + ITE EC `GF_ITE_EC_20066`），系统 **Deepin 25 x86_64**。
> 其他型号/固件不适用；实验性项目，风险自负。

---

## 1. 前置条件

| 项目 | 要求 |
| --- | --- |
| 硬件 | HUAWEI KLVD-WXX9；ACPI `GXFP5120`；EC 固件 `GF_ITE_EC_20066` |
| 系统 | Deepin 25（x86_64） |
| 内核 | 6.18.x（要求 ≥6.6） |
| 组件 | fprintd 1.94.x、libfprint 1.94.9、OpenSSL 3.x |
| 权限 | root（安装/卸载/配置服务） |
| 密钥 | **32 字节 PSK**（见第 2 步，仓库不提供） |

检查当前环境：

```bash
uname -r
cat /etc/os-release | grep -E "^(ID|VERSION_ID)="
dpkg -l | grep -E "fprintd|libfprint"
ls /sys/bus/acpi/devices/ | grep -i GXFP5120
```

---

## 2. 获取 PSK（设备密钥）

PSK 是**每台传感器独有**的 32 字节 TLS 预共享密钥，仓库/Release **不包含**它。

1. 保留你本机原 Windows 安装（Goodix 缓存：`C:\ProgramData\Goodix\Goodix_Cache.bin`，DPAPI 密封）；
2. 参考上游项目 `strenica/gxfp5120-linux` 的 `bringup/psk-unseal-windows.ps1`，在 Windows PowerShell 中解封，得到 32 字节文件；
3. 拷到 Linux，例如 `~/psk_raw32.bin`；确认大小：

```bash
stat -c '%s' ~/psk_raw32.bin     # 必须输出 32
```

> **不要**把 PSK 上传到 GitHub、Issue、聊天或任何公开位置。

---

## 3. 下载并校验发布包

从 GitHub Releases 下载 `gxfp5120-fast-v0.30.tar.gz`，或使用仓库内 `dist/` 下的文件：

```bash
sha256sum gxfp5120-fast-v0.30.tar.gz
# 与 Release 页面/ dist/sha256sums.txt 中的值比对

tar xzf gxfp5120-fast-v0.30.tar.gz
cd gxfp5120-fast-v0.30
sha256sum -c sha256sums.txt      # 校验驱动库与 cprobe
```

---

## 4. 安装

### 4.1 预检（不修改系统）

```bash
sudo bash install-driver.sh --dry-run --psk ~/psk_raw32.bin
```

全部通过后再安装。

### 4.2 安装

```bash
sudo bash install-driver.sh --psk ~/psk_raw32.bin
```

脚本会依次：
1. 备份发行版 libfprint（`/var/backups/`）；
2. 安装驱动库（`/usr/lib/x86_64-linux-gnu/libfprint-2.so.2.0.0`）；
3. 安装 PSK 到 `/etc/gxfp5120/psk.bin`（0600）；
4. 配置 udev、modules-load、tmpfiles（spidev/gpiochip）；
5. 写入 fprintd drop-in（`DeviceAllow` + 可调参数）；
6. 重启 fprintd 与 deepin-authenticate，列出设备。

失败会自动回滚。

### 4.3 注册与验证

```bash
fprintd-list "$USER"
fprintd-enroll      # 按提示同一手指按压 3 次
fprintd-verify      # 同指验证
```

---

## 5. 可选：启用指纹登录（PAM）

安装脚本**不会**修改 PAM。如需要指纹登录/解锁：

```bash
sudo pam-auth-update --enable fprintd
# 关闭：sudo pam-auth-update --disable fprintd
```

> 保留密码回退；不建议把指纹作为唯一登录方式。

---

## 6. 可配置参数

编辑 `/etc/systemd/system/fprintd.service.d/gxfp5120.conf`，修改后：

```bash
sudo systemctl daemon-reload
sudo systemctl restart fprintd
```

| 环境变量 | 默认 | 说明 |
| --- | --- | --- |
| `GXFP5120_TOUCH_TIMEOUT` | 300 | 等待手指的秒数（登录界面最长触摸窗口） |
| `GXFP5120_KEEPALIVE_MS` | 800 | keepalive 单次窗口毫秒（建议 600–900） |
| `GXFP5120_KEEPALIVE_RETRIES` | 8 | keepalive 次数（0=关闭） |
| `GXFP5120_FAIL_RETRIES` | 0 | 失败自动重试次数；0=保持 deepin 三次机会逻辑 |
| `GXFP5120_FAST` | 未设置 | 设为 `0` 回退稳定路径 |

---

## 7. 验证与日志

```bash
# 设备与已注册手指
fprintd-list "$USER"

# 分段耗时
sudo journalctl -u fprintd --since '10 min ago' --no-pager | \
  grep -E 'fast timing|capture\(fast|coverage|second frame|verify'

# 驱动加载/中断
sudo journalctl -u fprintd -b --no-pager | grep -E 'spi:|irq:|opened'
```

正常表现：`touch→frame` 约 200–230ms，`second frame captured` 出现，验证结果为 `verify-match`。

---

## 8. 卸载与回滚

```bash
cd gxfp5120-fast-v0.30
sudo bash uninstall-driver.sh              # 恢复发行版库，保留 PSK
sudo bash uninstall-driver.sh --purge-psk  # 同时删除 PSK
```

回滚后重启 `fprintd`（脚本会处理）。原库备份在 `/var/backups/libfprint-2.so.2.0.0.distro-backup`。

---

## 9. 常见问题

| 现象 | 处理 |
| --- | --- |
| 预检报"未找到 32 字节设备密钥" | 用 `--psk` 指定正确文件，或先把 PSK 放到 `/etc/gxfp5120/psk.bin`（0600） |
| `fprintd-list` 无设备 | 检查 udev/节点：`ls -l /dev/spidev1.0 /dev/gpiochip0`；`sudo udevadm trigger`；重跑安装脚本 |
| 验证 no-match / 分数低 | 指腹完整覆盖、贴稳；必要时重新 `fprintd-enroll` |
| 登录界面首触不触发 | 客户端（deepin-authenticate）状态机问题：切密码再切回；或触摸要快 |
| 登录界面第二次无法识别 | 默认保持三次机会逻辑；可试 `GXFP5120_FAIL_RETRIES=1`（会改变提示计数） |
| 锁屏/登录"暂停" | deepin-authenticate 状态机问题，与驱动无关；切换认证方式可恢复 |
| EC 无响应/采集失败 | 先停 fprintd：`sudo systemctl mask --now fprintd deepin-authenticate`；运行 `sudo 工具/cprobe --spi /dev/spidev1.0 --irq-chip /dev/gpiochip0 --irq-line 279 --psk /etc/gxfp5120/psk.bin --recover`；完成后 `sudo systemctl unmask --now fprintd deepin-authenticate` |
| EC 仍异常 | **冷复位**：关机 → 保持充电器连接 → 长按电源键 40 秒 → 重新开机 |

---

## 10. 安全说明

- 仓库与 Release **不含** PSK、指纹模板、日志；
- PSK 安装后权限应为 `0600 root`，不要共享；
- 安装脚本不修改 PAM、登录管理器、polkit；
- 设备节点 `0600 root`，fprintd 仅获 `DeviceAllow=/dev/gpiochip0`；
- 实验性驱动：仅同型号硬件使用；异常时先 `cprobe --recover`，仍异常再冷复位。

---

## 11. 系统升级后

内核/`libfprint`/`fprintd` 升级可能覆盖驱动：

```bash
md5sum /usr/lib/x86_64-linux-gnu/libfprint-2.so.2.0.0
# 期望 v0.30 包内库 md5：129a24b3ac8d5b9d4b5d80698b9623cc
```

不一致则重新执行第 4 步安装（先 `sha256sum -c` 校验发布包）。
