#!/bin/bash
# 找 Windows 测试机：先试给定地址，不通就扫本机所在网段（/24）上开着 22 端口的机器，
# 逐台用免密 ssh 登录，看有没有 C:\nova\nova-windows\nova\win-setup\pack.bat，认出测试机。
# 找到后只往标准输出打印 IP，提示信息都走标准错误；找不到退出码 1。
#
#   nova/find-win-host.sh [首选地址] [用户名]
#   NOVA_WIN_SUBNET=192.168.1 nova/find-win-host.sh     指定要扫的网段前三段
set -uo pipefail
PREFERRED="${1:-}"
WUSER="${2:-${NOVA_WIN_USER:-oliver}}"
MARK='C:\nova\nova-windows\nova\win-setup\pack.bat'

is_test_machine() {
  out=$(ssh -o BatchMode=yes -o ConnectTimeout=4 -o StrictHostKeyChecking=accept-new \
    -l "$WUSER" "$1" "if exist $MARK echo NOVA_WIN_OK" 2>/dev/null)
  [[ "$out" == *NOVA_WIN_OK* ]]
}

if [ -n "$PREFERRED" ]; then
  if is_test_machine "$PREFERRED"; then echo "$PREFERRED"; exit 0; fi
  if [ "${NOVA_WIN_FIXED_HOST:-0}" = 1 ]; then
    echo "指定测试机不可达，已禁止自动发现其他主机" >&2
    exit 1
  fi
  echo "测试机地址 $PREFERRED 连不上或不是测试机，开始扫描网段……" >&2
fi

SUBNET="${NOVA_WIN_SUBNET:-}"
if [ -z "$SUBNET" ]; then
  IFACE=$(route -n get default 2>/dev/null | awk '/interface:/{print $2}')
  MYIP=$(ipconfig getifaddr "${IFACE:-en0}" 2>/dev/null)
  [ -n "$MYIP" ] || { echo "取不到本机局域网地址，用 NOVA_WIN_SUBNET 指定网段" >&2; exit 1; }
  SUBNET="${MYIP%.*}"
  SELF="$MYIP"
fi

TMP=$(mktemp -t nova-scan)
trap 'rm -f "$TMP"' EXIT
for i in $(seq 1 254); do
  ip="$SUBNET.$i"
  [ "$ip" = "${SELF:-}" ] || [ "$ip" = "$PREFERRED" ] && continue
  (nc -z -G 1 "$ip" 22 2>/dev/null && echo "$ip" >>"$TMP") &
done
wait

CANDS=$(sort -t. -k4 -n "$TMP")
if [ -z "$CANDS" ]; then
  echo "网段 $SUBNET.0/24 上没有开着 ssh 的机器。测试机是否开机、联网、开了 OpenSSH 服务？" >&2
  exit 1
fi
echo "开着 ssh 的机器：$(echo $CANDS)" >&2
for ip in $CANDS; do
  if is_test_machine "$ip"; then
    echo "找到测试机：$ip" >&2
    echo "$ip"; exit 0
  fi
done
echo "这些机器都不是测试机（免密登录 $WUSER 失败或没有 $MARK）" >&2
exit 1
