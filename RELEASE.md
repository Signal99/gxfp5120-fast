## v0.30 (fast-v30) — experimental

Goodix GXFP5120 driver for **HUAWEI KLVD-WXX9** (ITE EC 20066) on **Deepin 25 x86_64**.

### 主要内容
- 快速采集（双发 0x20/arm、双帧 best-of-two、覆盖重武装）
- 锁屏 Identify 使用双帧 + 60–69 模糊重试（与 Verify 对齐）
- EC 重放治理：入口/结束排空、d4 洪泛救援、取消路径排空、抬手门控
- 休眠/唤醒：BOOTTIME 检测 + dev_suspend/dev_resume，自动重建 EC 会话
- keepalive（有限次，默认 8×800ms；可用 GXFP5120_KEEPALIVE=0 关闭）
- 修复：v0.30 keepalive 清零竞态；v0.29 identify keepalive 无限重试

### 内容
- libfprint-2.so.2.0.0（fast-v30 构建）
- 安装/卸载脚本（公开版不包含 PSK，需 `--psk` 提供）
- cprobe 诊断工具、LICENSE、NOTICE、INSTALL.md、docs/

### 校验值
- `gxfp5120-fast-v0.30.tar.gz` sha256: `d30e25d42067ebb32b035a8a53fc2abc54d3fecc1710a5d6f3b0256b88673c1c`
- 包内库 md5: `129a24b3ac8d5b9d4b5d80698b9623cc`

### 安装
```bash
sha256sum -c sha256sums.txt
sudo bash install-driver.sh --psk /path/to/psk.bin
```

### 说明
- 仅限同型号硬件；实验性，风险自负；
- PSK 需从自己的 Windows 安装提取，**本包不含 PSK**；
- 锁屏 3–4s 客户端预算与约 3 次机会限制属 deepin-authenticate 行为，驱动无法解除；
- 详见仓库 README、INSTALL.md 与 docs/。
