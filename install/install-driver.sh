#!/bin/bash
# ============================================================================
# 方案二（fast-v14 / v0.14）：Goodix GXFP5120（ITE EC + spidev）libfprint 驱动安装脚本
# 公开版：不内置 PSK，需通过 --psk <路径> 提供，或预先放到 /etc/gxfp5120/psk.bin
#
# 适用系统：Deepin 25（fprintd 1.94.5 / libfprint 1.94.9 / OpenSSL 3.x / x86_64）
#
# 用法（需要 root）：
#     pkexec /bin/bash ./install-driver.sh            # 安装
#     pkexec /bin/bash ./install-driver.sh --dry-run  # 只做环境预检并打印报告，不改动系统
#
# 安装流程：
#   0. 预检（硬性准入）——硬件 / 系统环境 / 安装文件逐项检查，任一项失败则**不修改任何文件**
#   1. 备份发行版 libfprint-2.so.2.0.0 到 /var/backups
#   2. 安装含 gxfp5120 驱动的新 libfprint（其余默认驱动保持不变）
#   3. 安装设备密钥文件（0600 → /etc/gxfp5120/psk.bin；公开版不内置，需 --psk 提供）
#   4. udev 规则：绑定 spidev，并收紧 /dev/spidev1.0 为 0600 root
#   5. /dev/gpiochip0 tmpfiles（驱动用 GpioInt line 279 监听数据就绪中断）
#   6. fprintd systemd drop-in（仅允许访问 /dev/gpiochip0）
#   7. reload udev、绑定 spidev、重启 fprintd 与 deepin-authenticate、列出设备
#
# 本脚本不修改：/etc/pam.d、登录管理器、polkit 配置等任何系统认证策略；
# 预检失败或安装中断时不会改动系统（安装中断会自动恢复备份并清理新增文件）。
#
# 卸载/回滚：
#     pkexec /bin/bash ./uninstall-driver.sh
# ============================================================================
set -e

DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
NEW="$DIR/libfprint-2.so.2.0.0"
PSK="$DIR/psk.bin"
LIB=/usr/lib/x86_64-linux-gnu/libfprint-2.so.2.0.0
BACKUP=/var/backups/libfprint-2.so.2.0.0.distro-backup
PKSDST=/etc/gxfp5120/psk.bin

# 安装包中 libfprint 的固定校验值（防止文件损坏/被替换）
EXPECT_SHA256="4a18622aab25b26b03f9d3ba1b4970525d513d4e208422511a6c528bd25b4717"

DRY_RUN=0
PSK_USER=""
while [ $# -gt 0 ]; do
  case "$1" in
    --dry-run) DRY_RUN=1 ;;
    --psk) shift; PSK_USER="${1:-}"; [ -n "$PSK_USER" ] || { echo "错误：--psk 需要文件路径" >&2; exit 1; } ;;
    --psk=*) PSK_USER="${1#--psk=}" ;;
    *) echo "错误：未知参数 $1（支持 --dry-run / --psk <path>）" >&2; exit 1 ;;
  esac
  shift
done
# 公开仓库不分发 PSK：优先 --psk，其次包内 psk.bin（本地自用），最后系统已有
if [ -n "${PSK_USER:-}" ]; then
  PSK="$PSK_USER"
elif [ ! -s "$PSK" ]; then
  PSK="$PKSDST"
fi

log() { echo "[$(date +%H:%M:%S)] $*"; }
log "方案二（fast-v14 / v0.14）安装程序"
fail() { echo "错误：$*" >&2; exit 1; }

[ "$(id -u)" -eq 0 ] || fail "需要 root：pkexec /bin/bash $0"

# ============================================================================
# 0) 预检（硬性准入）：硬件 / 系统环境 / 安装文件
#    全部只读检查；有失败项时在改动系统前退出。
# ============================================================================
CHECKS_FAILED=0
CHECKS_WARNED=0
ck_ok()   { printf '  [通过] %s\n' "$*"; }
ck_warn() { printf '  [警告] %s\n' "$*"; CHECKS_WARNED=$((CHECKS_WARNED + 1)); }
ck_fail() { printf '  [失败] %s\n' "$*" >&2; CHECKS_FAILED=$((CHECKS_FAILED + 1)); }

log "0) 环境预检（仅检查，不修改系统）"

echo "── 硬件环境 ────────────────────────────────────────────"
# 0.1 ACPI 设备存在
if grep -l "GXFP5120" /sys/bus/acpi/devices/*/modalias >/dev/null 2>&1; then
  ck_ok "ACPI 指纹设备存在（$(grep -h "GXFP5120" /sys/bus/acpi/devices/*/modalias 2>/dev/null | head -1)）"
else
  ck_fail "未检测到 ACPI 设备 GXFP5120（本方案只适用于该指纹模块）"
fi

# 0.2 ACPI 状态 enabled（status=15）
acpi_status=$(cat /sys/bus/acpi/devices/GXFP5120:00/status 2>/dev/null || true)
if [ -n "$acpi_status" ]; then
  if [ "$acpi_status" = "15" ]; then
    ck_ok "ACPI 设备状态 enabled（status=$acpi_status）"
  else
    ck_fail "ACPI 设备未启用（status=$acpi_status，期望 15）"
  fi
else
  ck_warn "未读取到 /sys/bus/acpi/devices/GXFP5120:00/status（跳过该项）"
fi

# 0.3 SPI 设备存在
if ls /sys/bus/spi/devices/ 2>/dev/null | grep -q "GXFP5120"; then
  ck_ok "SPI 设备存在（$(ls /sys/bus/spi/devices/ | grep "GXFP5120" | head -1)）"
else
  ck_fail "未找到 SPI 设备 spi-GXFP5120:*（硬件或内核配置不符）"
fi

# 0.4 GPIO 控制器与 line 279 可用性
gpio_major=$(awk '$2=="gpiochip"{print $1}' /proc/devices | head -1)
if [ -n "${gpio_major:-}" ]; then
  ck_ok "内核已注册 gpiochip（major $gpio_major）"
else
  ck_fail "内核未注册 gpiochip（驱动需要 GpioInt 中断）"
fi
first_ngpio=$(for f in /sys/class/gpio/gpiochip*/ngpio; do cat "$f" 2>/dev/null; break; done)
if [ -n "${first_ngpio:-}" ]; then
  if [ "$first_ngpio" -ge 280 ] 2>/dev/null; then
    ck_ok "首个 GPIO 控制器线数 $first_ngpio（需覆盖 line 279）"
  else
    ck_fail "首个 GPIO 控制器只有 $first_ngpio 条线，line 279 不可用"
  fi
else
  ck_fail "无法读取 GPIO 控制器线数（/sys/class/gpio/）"
fi

# 0.5 spidev 模块可加载
if modprobe -n spidev >/dev/null 2>&1; then
  ck_ok "spidev 模块可用（modprobe -n 通过）"
else
  ck_fail "spidev 模块不可用（内核未提供 spidev）"
fi

echo "── 系统环境 ────────────────────────────────────────────"
# 0.6 架构
if [ "$(uname -m)" = "x86_64" ]; then
  ck_ok "CPU 架构 x86_64"
else
  ck_fail "架构为 $(uname -m)，本安装包仅提供 x86_64 构建"
fi

# 0.7 发行版（Deepin 25）
if [ -r /etc/os-release ]; then
  # shellcheck disable=SC1091
  . /etc/os-release
  if [ "${ID:-}" = "deepin" ]; then
    case "${VERSION_ID:-}" in
      25|25.*) ck_ok "发行版 ${PRETTY_NAME:-Deepin $VERSION_ID}" ;;
      *) ck_fail "需要 Deepin 25，当前 VERSION_ID=${VERSION_ID:-未知}" ;;
    esac
  else
    ck_fail "需要 Deepin 25，当前 ID=${ID:-未知}"
  fi
else
  ck_fail "无法读取 /etc/os-release"
fi

# 0.8 内核版本（>= 6.6，建议 6.18.x）
kver=$(uname -r | cut -d- -f1)
if [ "$(printf '%s\n%s\n' "$kver" "6.6" | sort -V | head -1)" = "6.6" ]; then
  case "$kver" in
    6.18.*) ck_ok "内核 $kver（已验证版本系列）" ;;
    *) ck_warn "内核 $kver 满足 >=6.6，但本方案在 6.18.x 上验证，其他版本可能需调整" ;;
  esac
else
  ck_fail "内核 $kver 过低（需要 >= 6.6）"
fi

# 0.9 systemd 与必要命令
if [ -d /run/systemd/system ]; then
  ck_ok "systemd 运行中"
else
  ck_fail "未检测到运行中的 systemd"
fi
missing=""
for t in systemctl udevadm systemd-tmpfiles modprobe mknod ldconfig sha256sum awk getent; do
  command -v "$t" >/dev/null 2>&1 || missing="$missing $t"
done
if [ -z "$missing" ]; then
  ck_ok "基础命令齐全（systemctl/udevadm/systemd-tmpfiles/modprobe 等）"
else
  ck_fail "缺少命令：$missing"
fi

# 0.10 fprintd 组件与版本（守护进程为 /usr/libexec/fprintd，不在 PATH，用包状态判断）
if dpkg-query -W -f='${Status}' fprintd 2>/dev/null | grep -q "install ok installed" && \
   command -v fprintd-list >/dev/null 2>&1 && \
   command -v fprintd-enroll >/dev/null 2>&1; then
  fpv=$(dpkg-query -W -f='${Version}' fprintd 2>/dev/null || true)
  case "$fpv" in
    1.94.*) ck_ok "fprintd $fpv" ;;
    "")     ck_warn "fprintd 已安装但无法读取版本（跳过版本检查）" ;;
    *)      ck_warn "fprintd 版本 $fpv 未经验证（建议 1.94.x）" ;;
  esac
else
  ck_fail "未安装 fprintd / fprintd-list 组件"
fi

# 0.11 发行版 libfprint 版本与文件（安装时需备份/替换）
lfv=$(dpkg-query -W -f='${Version}' libfprint-2-2 2>/dev/null || true)
case "$lfv" in
  *1.94.9*) ck_ok "发行版 libfprint ${lfv}（ABI 匹配）" ;;
  "")       ck_fail "未安装 libfprint-2-2 包" ;;
  *)        ck_fail "发行版 libfprint 版本 ${lfv} 非 1.94.9，本驱动 ABI 不匹配" ;;
esac
if [ -f "$LIB" ]; then
  ck_ok "目标库文件存在（$LIB）"
else
  ck_fail "目标库文件不存在（$LIB）"
fi

# 0.12 OpenSSL 3.x 运行库（TLS-PSK 需要）
if ldconfig -p 2>/dev/null | grep -q "libcrypto.so.3"; then
  ck_ok "libcrypto.so.3 存在（OpenSSL 3.x）"
else
  ck_fail "缺少 libcrypto.so.3（OpenSSL 3.x）"
fi

# 0.13 备份目录可写（不存在时安装阶段可创建）
if [ -d /var/backups ]; then
  if [ -w /var/backups ]; then
    ck_ok "/var/backups 可写（用于备份发行版库）"
  else
    ck_fail "/var/backups 不可写"
  fi
elif [ -d /var ] && [ -w /var ]; then
  ck_ok "/var/backups 不存在，安装时将自动创建"
else
  ck_fail "/var/backups 不存在且 /var 不可写"
fi

echo "── 安装文件 ────────────────────────────────────────────"
# 0.14 驱动库与设备密钥
if [ -s "$NEW" ]; then
  ck_ok "驱动库存在（$(basename "$NEW")，$(stat -c%s "$NEW") 字节）"
else
  ck_fail "缺少驱动库：$NEW"
fi
if [ -s "$PSK" ] && [ "$(stat -c%s "$PSK")" -eq 32 ]; then
  ck_ok "设备密钥已提供（32 字节）：$PSK"
else
  ck_fail "未找到 32 字节设备密钥（psk.bin）。本仓库不分发 PSK：请从自己的 Windows 安装提取（参考上游 bringup/psk-unseal-windows.ps1），然后用 --psk /path/to/psk.bin 或放到 $PKSDST 后重试"
fi
if [ "${GXFP5120_SKIP_VERIFY:-0}" != "1" ] && command -v sha256sum >/dev/null 2>&1 && [ -s "$NEW" ]; then
  if echo "$EXPECT_SHA256  $NEW" | sha256sum -c - >/dev/null 2>&1; then
    ck_ok "驱动库 SHA256 校验通过"
  else
    ck_fail "驱动库 SHA256 校验失败（文件损坏或被替换；自建产物请设 GXFP5120_SKIP_VERIFY=1）"
  fi
fi

# ---------------------------------------------------------------- 预检结论
echo "────────────────────────────────────────────────────────"
if [ "$CHECKS_FAILED" -gt 0 ]; then
  echo "预检结果：失败 $CHECKS_FAILED 项，警告 $CHECKS_WARNED 项。"
  echo "系统环境不满足运行条件，安装已中止（未修改任何文件）。"
  exit 1
fi
echo "预检结果：全部通过（警告 $CHECKS_WARNED 项）。硬件与系统环境符合运行条件。"

if [ "$DRY_RUN" = "1" ]; then
  echo
  echo "== 试运行（--dry-run）：以下操作不会执行 =="
  echo "  1. 备份 $LIB → $BACKUP"
  echo "  2. 安装 $NEW → $LIB"
  echo "  3. 设备密钥：$PSK（0600 → $PKSDST）"
  echo "  4. 写入 /etc/udev/rules.d/70-gxfp5120-spidev.rules（绑定 spidev，收紧 /dev/spidev1.0 为 0600 root）"
  echo "  5. 写入 /etc/modules-load.d/gxfp5120-spidev.conf"
  echo "  6. 写入 /etc/tmpfiles.d/gxfp5120-gpiochip.conf（创建 /dev/gpiochip0 0600 root）"
  echo "  7. 写入 /etc/systemd/system/fprintd.service.d/gxfp5120.conf（DeviceAllow + 可调参数：TOUCH_TIMEOUT=300 / KEEPALIVE_MS=800 / RETRIES=8 / FAIL_RETRIES=0）"
  echo "  8. reload udev / 绑定 spidev / 重启 fprintd 与 deepin-authenticate"
  echo "  不修改：/etc/pam.d、登录管理器、polkit 等认证策略"
  exit 0
fi

# ============================================================================
# 以下开始修改系统
# ============================================================================
log "1) 备份发行版 libfprint"
mkdir -p /var/backups 2>/dev/null || true
if [ ! -f "$BACKUP" ]; then
  cp -a "$LIB" "$BACKUP"
  log "   已备份到 $BACKUP"
else
  log "   备份已存在，保留：$BACKUP"
fi

# 安装开始后若失败，自动恢复备份并清理本次新增文件
rollback() {
  set +e
  echo
  echo "安装失败，正在自动回滚 ..."
  if [ -f "$BACKUP" ]; then
    install -m 0755 "$BACKUP" "$LIB"
    ldconfig
    echo "  已恢复发行版 libfprint"
  fi
  rm -f /etc/udev/rules.d/70-gxfp5120-spidev.rules \
        /etc/modules-load.d/gxfp5120-spidev.conf \
        /etc/tmpfiles.d/gxfp5120-gpiochip.conf \
        /etc/systemd/system/fprintd.service.d/gxfp5120.conf
  systemctl daemon-reload 2>/dev/null
  udevadm control --reload 2>/dev/null
  systemctl restart fprintd 2>/dev/null
  echo "回滚完成（设备密钥保留在 $PKSDST，如需删除：uninstall-driver.sh --purge-psk）"
  exit 1
}
trap 'rollback' ERR

log "2) 安装新 libfprint（含 gxfp5120 驱动）"
install -m 0644 "$NEW" "$LIB"
ldconfig
ldconfig -p | grep -m1 "libfprint-2.so.2 " || true

log "3) 安装设备密钥文件"
install -d -m 0700 /etc/gxfp5120
if [ "$PSK" != "$PKSDST" ]; then
  install -m 0600 "$PSK" "$PKSDST"
else
  log "使用已存在的设备密钥：$PKSDST"
fi
log "   $PKSDST（$(stat -c%s "$PKSDST") 字节，权限 $(stat -c%a "$PKSDST")）"

log "4) udev 绑定规则（acpi:GXFP5120* -> spidev，收紧节点权限）"
cat > /etc/udev/rules.d/70-gxfp5120-spidev.rules <<'RULE'
# Goodix GXFP5120 behind ITE EC: bind spidev so libfprint can enumerate it.
# Our ACPI modalias is acpi:GXFP5120:GXFP5120:, so use a glob.
ACTION=="add|change", SUBSYSTEM=="spi", ENV{MODALIAS}=="acpi:GXFP5120*", RUN{builtin}+="kmod load spi:spidev", RUN+="/bin/sh -c 'echo spidev > %S%p/driver_override && echo %k > %S%p/subsystem/drivers/spidev/bind'"
# 收紧指纹 SPI 设备节点权限：只允许 root / fprintd 访问
ACTION=="add|change", SUBSYSTEM=="spidev", KERNEL=="spidev1.0", MODE="0600", OWNER="root", GROUP="root"
RULE
echo spidev > /etc/modules-load.d/gxfp5120-spidev.conf

log "5) /dev/gpiochip0 tmpfiles（major 动态取 /proc/devices）"
major=$(awk '$2=="gpiochip"{print $1}' /proc/devices)
[ -n "${major:-}" ] || major=254
# systemd-tmpfiles 设备行语法：type path mode user group age major:minor
echo "c /dev/gpiochip0 0600 root root - $major:0" > /etc/tmpfiles.d/gxfp5120-gpiochip.conf
systemd-tmpfiles --create /etc/tmpfiles.d/gxfp5120-gpiochip.conf 2>/dev/null || true
if [ ! -e /dev/gpiochip0 ]; then
  mknod -m 0600 /dev/gpiochip0 c "$major" 0 2>/dev/null || true
fi
log "   /dev/gpiochip0 -> $(ls -l /dev/gpiochip0 2>/dev/null || echo 未创建)"

log "6) fprintd drop-in（允许 gpiochip）"
mkdir -p /etc/systemd/system/fprintd.service.d
cat > /etc/systemd/system/fprintd.service.d/gxfp5120.conf <<'DROP'
[Service]
# 驱动通过 /dev/gpiochip0 监听数据就绪中断；stock 单元只允许 char-spi。
DeviceAllow=/dev/gpiochip0 rw
# 方案二可调参数（改完执行 systemctl daemon-reload && systemctl restart fprintd）
# 长等待秒数（默认 300）
Environment=GXFP5120_TOUCH_TIMEOUT=300
# keepalive 单次窗口毫秒（建议 600-900）
Environment=GXFP5120_KEEPALIVE_MS=800
# keepalive 重试次数（0=关闭）
Environment=GXFP5120_KEEPALIVE_RETRIES=8
# 失败自动重试次数（默认 0=关闭，保持登录界面三次机会逻辑；设为 1 可自动第二次）
Environment=GXFP5120_FAIL_RETRIES=0
DROP
systemctl daemon-reload 2>/dev/null || true

log "7) reload udev 并绑定 spidev"
udevadm control --reload 2>/dev/null || true
udevadm trigger --subsystem-match=spi --action=add 2>/dev/null || true
modprobe spidev 2>/dev/null || true
SYS_DEV=/sys/bus/spi/devices/spi-GXFP5120:00
if [ -e "$SYS_DEV" ]; then
  case "$(readlink -f "$SYS_DEV/driver" 2>/dev/null)" in
    *spidev*) : ;;
    *) echo spidev > "$SYS_DEV/driver_override" 2>/dev/null || true
       echo spi-GXFP5120:00 > /sys/bus/spi/drivers/spidev/bind 2>/dev/null || true ;;
  esac
fi
sleep 1
if [ -e /dev/spidev1.0 ]; then
  chmod 0600 /dev/spidev1.0 2>/dev/null || true
  chown root:root /dev/spidev1.0 2>/dev/null || true
fi
log "   spidev: $(ls -l /dev/spidev* 2>/dev/null || echo 未出现)"

log "8) 重启 fprintd"
systemctl stop fprintd 2>/dev/null || true
systemctl start fprintd 2>/dev/null || true
sleep 1
systemctl is-active fprintd || true

log "9) 重启 deepin-authenticate（DDE 指纹 UI 走它的 D-Bus）"
systemctl restart deepin-authenticate 2>/dev/null || true
sleep 1
systemctl is-active deepin-authenticate 2>/dev/null || true

log "10) 设备列表（以当前桌面用户身份）"
user=$(getent passwd "${PKEXEC_UID:-1000}" | cut -d: -f1)
[ -n "${user:-}" ] || user=$(getent passwd 1000 | cut -d: -f1)
if [ -n "${user:-}" ] && command -v fprintd-list >/dev/null; then
  fprintd-list "$user" 2>&1 | head -5 || true
else
  echo "   请以普通用户运行：fprintd-list \$USER"
fi

trap - ERR

echo
echo "安装完成。"
echo "下一步：fprintd-enroll（3 次按压）→ fprintd-verify"
echo "回滚：pkexec /bin/bash $DIR/uninstall-driver.sh"
