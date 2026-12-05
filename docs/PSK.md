# PSK（设备密钥）获取与使用

## 是什么
传感器与 ITE EC 之间使用 TLS-PSK 会话，需要 32 字节预共享密钥。该密钥由 Windows 在配对该传感器时写入/封装，**每台传感器独有**。

## 为什么仓库不含它
上游项目明确要求：**Never publish or share this file — it is unique to your sensor.**
公开它既无意义（别人机器未必相同），也可能违反厂商/环境的安全约束。

## 如何获取
1. 保留你本机原 Windows 安装（Goodix 缓存 `C:\ProgramData\Goodix\Goodix_Cache.bin` 由 DPAPI 密封）；
2. 参考上游 `strenica/gxfp5120-linux` 的 `bringup/psk-unseal-windows.ps1`，在 Windows PowerShell 中解封，得到 32 字节文件；
3. 将文件拷到 Linux（例如 `~/psk_raw32.bin`），安装时用 `--psk` 指定。

## 使用
```bash
sudo bash install-driver.sh --psk ~/psk_raw32.bin
# 或预先安装：
sudo install -m 0600 ~/psk_raw32.bin /etc/gxfp5120/psk.bin
```

## 安全
- 不要提交到 Git、不要发到 Issue/聊天、不要与其他用户共享；
- 安装后文件权限应为 `0600 root`；
- 卸载脚本默认保留 PSK；`--purge-psk` 可删除。
