#!/bin/bash
# ============================================================================
# 方案二（fast-v14 / v0.14）：卸载 gxfp5120 驱动集成并恢复发行版 libfprint
#
# 用法（需要 root）：
#     pkexec /bin/bash ./uninstall-driver.sh            # 保留 /etc/gxfp5120
#     pkexec /bin/bash ./uninstall-driver.sh --purge-psk # 同时删除 PSK
#
# 做的事：
#   1. 从 /var/backups 恢复发行版 libfprint-2.so.2.0.0（若存在备份）
#   2. 移除 udev 规则、spidev modules-load、gpiochip tmpfiles、fprintd drop-in
#   3. 重启 fprintd（恢复后其他指纹设备不受影响）
#   4. 可选：删除 /etc/gxfp5120/psk.bin
# 注意：/dev/gpiochip0 节点保留（无害）；已注册的指纹模板仍在 /var/lib/fprint/
# ============================================================================
set -e

LIB=/usr/lib/x86_64-linux-gnu/libfprint-2.so.2.0.0
BACKUP=/var/backups/libfprint-2.so.2.0.0.distro-backup

[ "$(id -u)" -eq 0 ] || { echo "需要 root：pkexec /bin/bash $0"; exit 1; }
echo "方案二（fast-v14 / v0.14）卸载程序"

if [ -f "$BACKUP" ]; then
  install -m 0755 "$BACKUP" "$LIB"
  ldconfig
  echo "已恢复发行版 libfprint：$BACKUP"
else
  echo "警告：未找到备份 $BACKUP，跳过库恢复"
fi

rm -f /etc/udev/rules.d/70-gxfp5120-spidev.rules \
      /etc/modules-load.d/gxfp5120-spidev.conf \
      /etc/tmpfiles.d/gxfp5120-gpiochip.conf \
      /etc/systemd/system/fprintd.service.d/gxfp5120.conf \
      /etc/systemd/system/fprintd.service.d/20-debug.conf
systemctl daemon-reload 2>/dev/null || true
udevadm control --reload 2>/dev/null || true

systemctl stop fprintd 2>/dev/null || true
systemctl start fprintd 2>/dev/null || true

if [ "${1:-}" = "--purge-psk" ]; then
  rm -rf /etc/gxfp5120
  echo "已删除 /etc/gxfp5120（PSK）"
else
  echo "PSK 保留在 /etc/gxfp5120（如需删除：加 --purge-psk）"
fi

echo "已移除 gxfp5120 集成（udev/modules-load/tmpfiles/fprintd drop-in）。"
echo "已注册的指纹模板仍保留在 /var/lib/fprint/，如需清除可用 fprintd-delete 或手动删除。"
