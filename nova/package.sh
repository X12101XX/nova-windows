#!/bin/bash
# 在 Windows 测试机上编译并打包 Windows 安装包，验证无误后再取回 Mac：output/archives/Nova-<版本>-installer.exe。
#
# 程序与安装包都在 Windows 测试机（NOVA_WIN_HOST，ssh 登录）上完成，避免 macOS 交叉打包漏过
# Windows 保留文件名、路径编码或解包问题。那台机器的编译环境用 nova/win-setup/setup.bat 从零搭，
# 依赖版本全部写死在 nova/win-setup/versions.bat。Nova 的数据取自 nova-macos 编好的 app。
#
#   NOVA_VERSION=1.0.6 nova/package.sh                     编译 + 在 Windows 打包 + 拉回校验
#   NOVA_SKIP_BUILD=1 NOVA_VERSION=1.0.6 nova/package.sh   跳过 C++ 编译，仅同步数据并在 Windows 重打包
#   NOVA_WIN_INSTALL_TEST=1 NOVA_VERSION=1.0.6 nova/package.sh  打包后在 Windows 测试机执行静默实装烟测
#   NOVA_SIGN=1 NOVA_VERSION=1.0.6 nova/package.sh         强制执行代码签名（读取 Windows 侧 C:\nova\sign-env.bat 或 NOVA_SIGN_*）
#   NOVA_SIGN=0 NOVA_VERSION=1.0.6 nova/package.sh         跳过代码签名（即使测试机已配置 sign-env.bat）
#
# 步骤：
#   1. 把这个仓库里改过的源码拷到 Windows 的 C:\nova\nova-windows，nova-macos 的 nova-ui、nova-lm 拷到 C:\nova\nova-macos，
#      运行 nova/win-setup/build.bat：编 rime.dll（带 nova-lm）、rime_deployer.exe 和小狼毫的 x64、Win32 程序。
#   2. 本地准备 output/nova-data/：取自 nova-macos 的 SharedSupport（方案、Lua、模型、预编译词库、OpenCC），
#      去掉鼠须管的 squirrel.yaml，加上小狼毫的 weasel.yaml 和使用说明 help.html；解开 nova_wx.base.xz；
#      核对全部内置插件（双拼 keys.tsv、辅助码 codes.tsv）。
#   3. 将 nova-data/、LICENSE.txt、output/nova.nsi 与 nova/win-setup/pack.bat 同步到 Windows 测试机
#      （落盘到真实 NTFS 文件系统，非法/保留文件名在此处立即失败），在 Windows 上跑 makensis.exe 打包，
#      可选执行静默安装烟测（NOVA_WIN_INSTALL_TEST=1）。
#   4. 打包校验通过后，自动复制一份到 Windows 桌面，同时通过 scp 拷贝（非移动）一份回本机
#      output/archives/，核对与 Windows 侧 SHA-256 一致并写 SHA256SUMS。
set -euo pipefail
cd "$(dirname "$0")/.."
VERSION="${NOVA_VERSION:-1.0.6.2}"
# 测试版写成 NOVA_VERSION=1.0.6.3-beta.2：安装包文件名、卸载信息里的 DisplayVersion 用完整写法；
# 程序里的 NOVA_APP_VERSION（插件 min_nova 跟它比，必须是纯数字）和文件版本信息只用数字部分。
if ! [[ "$VERSION" =~ ^[0-9]+(\.[0-9]+)*(-(alpha|beta|rc)\.[0-9]+)?$ ]]; then
  echo "NOVA_VERSION 要写成 1.0.6.3 或 1.0.6.3-beta.2：$VERSION" >&2; exit 1
fi
CORE_VERSION="${VERSION%%-*}"
HOST="${NOVA_WIN_HOST:-192.168.1.240}"
WUSER="${NOVA_WIN_USER:-oliver}"
MACOS="${NOVA_MACOS_DIR:-../nova-macos}"

if [ -z "${NOVA_SKIP_BUILD:-}" ]; then
  for f in NovaSkinRenderer/build.cmd "$MACOS/nova-ui/include/nova_skin.h" "$MACOS/nova-ui/src/skin_plan.cc"; do
    [ -s "$f" ] || { echo "缺少静态皮肤构建文件：$f，请检查共享源码版本"; exit 1; }
  done
fi
SCHEMA_JSON="$MACOS/scripts/plugin_schema.json"
[ -f "$SCHEMA_JSON" ] || { echo "缺少插件 schema 文件：$SCHEMA_JSON"; exit 1; }
python3 - "$CORE_VERSION" "$SCHEMA_JSON" <<'PY'
import json, re, sys
ver, schema_path = sys.argv[1], sys.argv[2]
with open(schema_path, encoding="utf-8") as f:
    min_ver = json.load(f).get("nova_version", "")
def parse(s):
    if not isinstance(s, str) or not re.fullmatch(r"\d+(?:\.\d+)*", s.strip()):
        return None
    return [int(x) for x in s.strip().split(".")]
v, m = parse(ver), parse(min_ver)
if v is None or m is None:
    print(f"版本号格式无效：NOVA_VERSION={ver!r}，schema nova_version={min_ver!r}", file=sys.stderr)
    sys.exit(1)
n = max(len(v), len(m))
v += [0] * (n - len(v))
m += [0] * (n - len(m))
if v < m:
    print(f"错误：NOVA_VERSION={ver} 低于 plugin_schema.json 的 nova_version={min_ver}，拒绝打包（否则安装后将拒绝官方插件）", file=sys.stderr)
    sys.exit(1)
PY
# 先确认测试机在线：给定地址不通就扫网段找（地址常被路由器重新分配）。
HOST=$(bash nova/find-win-host.sh "$HOST" "$WUSER") || { echo "找不到 Windows 测试机，停止打包"; exit 1; }
echo "Windows 测试机：$WUSER@$HOST"

SS="$MACOS/build-release/Build/Products/Release/Squirrel.app/Contents/SharedSupport"
UPSTREAM_BASE=f96ed24   # 分叉前的小狼毫提交；之后改过的文件都要拷过去

# 用户名可能带空格，scp 的 user@host 写法不认，所以用临时 ssh 配置给这台机器起个别名。
# 启用 ControlMaster 复用同一条连接，避免连续几十次 ssh/scp 撞 Windows sshd 的 MaxStartups 被掐断。
SSHCFG=$(mktemp -t nova-ssh)
SSHCTL="/tmp/nova-ssh-ctl-$$"
DATA_TGZ="/tmp/nova-data-$$.tgz"
trap 'ssh -F "$SSHCFG" -O exit novawin >/dev/null 2>&1 || true; rm -f "$SSHCFG" "$SSHCTL" "$DATA_TGZ"' EXIT
printf 'Host novawin\n  HostName %s\n  User "%s"\n  BatchMode yes\n  ControlMaster auto\n  ControlPath %s\n  ControlPersist 60\n' "$HOST" "$WUSER" "$SSHCTL" >"$SSHCFG"
if [ -f ~/.ssh/config ]; then printf 'Include ~/.ssh/config\n' >>"$SSHCFG"; fi
W=novawin
wssh() { ssh -F "$SSHCFG" "$W" "$1" 2>&1 | grep -v '^\*\*' || true; }
wput() { scp -O -q -F "$SSHCFG" "$@" || { echo "上传失败：$*"; exit 1; }; }
wget_() { scp -O -q -F "$SSHCFG" "$W:$1" "$2" || { echo "下载失败：$1"; exit 1; }; }

[ -f "$SS/build/nova_wx.table.bin" ] || { echo "没有 nova-macos 编好的数据：$SS。先在 nova-macos 运行 scripts/build-nova.sh。"; exit 1; }

if [ -z "${NOVA_SKIP_BUILD:-}" ]; then
  echo "== 拷源码到 Windows"
  files=$( { git diff --name-only "$UPSTREAM_BASE"; git ls-files --others --exclude-standard; } \
    | grep -E '\.(cpp|h|hpp|rc|vcxproj|filters|ico|bat|cmd|sln|manifest|nsi|template)$' | sort -u)
  existing=()
  while IFS= read -r f; do
    [ -f "$f" ] && existing+=("$f")
  done <<< "$files"
  COPYFILE_DISABLE=1 tar -cf - "${existing[@]}" | ssh -F "$SSHCFG" "$W" 'tar -xf - -C C:/nova/nova-windows'
  for f in "$MACOS"/nova-ui/src/*.cc "$MACOS"/nova-ui/src/*.h; do
    [ -f "$f" ] && wput "$f" "$W:C:/nova/nova-macos/nova-ui/src/"
  done
  wput "$MACOS"/nova-ui/include/*.h "$W:C:/nova/nova-macos/nova-ui/include/"
  wput "$MACOS"/nova-lm/nova_lm.cc "$MACOS"/nova-lm/tree_lm.h "$MACOS"/nova-lm/tree_lm_iface.h "$MACOS"/nova-lm/beam_policy.h "$MACOS"/nova-lm/build-win.cmake "$MACOS"/nova-lm/librime-nova.patch "$MACOS"/nova-lm/librime-lua-gc.patch "$MACOS"/nova-lm/mixed_tokenizer.h "$MACOS"/nova-lm/nova_context_helpers.h "$W:C:/nova/nova-macos/nova-lm/"

  echo "== 编译（rime.dll、x64、Win32）"
  out=$(wssh "set \"NOVA_APP_VERSION=${CORE_VERSION}\"&& C:\\nova\\nova-windows\\nova\\win-setup\\build.bat")
  echo "$out" | grep -E "error|\[build\]" | tail -20
  echo "$out" | grep -q "BUILD_OK" || { echo "编译失败，日志在 Windows 的 C:\\nova\\build-*.log"; exit 1; }

  echo "== 同步 rime_deployer.exe 到 Windows output 并备份关键产物到本地"
  wssh 'if exist C:\nova\src\librime\dist\bin\rime_deployer.exe copy /y C:\nova\src\librime\dist\bin\rime_deployer.exe C:\nova\nova-windows\output\ >nul' >/dev/null
  for f in weasel.dll weaselx64.dll NovaServer.exe WeaselDeployer.exe NovaPlugins.exe NovaSkinRenderer.dll WeaselSetup.exe WeaselLanguageProfile.ps1 \
           start_service.bat stop_service.bat; do
    wget_ "C:/nova/nova-windows/output/$f" output/
    [ -f "output/$f" ] || { echo "没取到 $f"; exit 1; }
  done
  wget_ "C:/nova/src/librime/dist/lib/rime.dll" output/
  wget_ "C:/nova/src/librime/dist/bin/rime_deployer.exe" output/
  rm -f output/ggml*.dll
  wget_ "C:/nova/nova-windows/output/ggml.dll" output/
  wget_ "C:/nova/nova-windows/output/ggml-base.dll" output/
  scp -O -q -F "$SSHCFG" "$W:C:/nova/nova-windows/output/ggml-cpu-*.dll" output/ || { echo "没取到 ggml-cpu-*.dll"; exit 1; }
fi
cp LICENSE.txt output/LICENSE.txt

echo "== 准备数据"
D=output/nova-data
rm -rf "$D"
mkdir -p "$D"
rsync -a --exclude squirrel.yaml --exclude installation.yaml --exclude user.yaml --exclude .DS_Store "$SS/" "$D/"
cp output/data/weasel.yaml nova/help.html "$D/"
xz -dc "$D/nova_aux/nova_wx.base.xz" >"$D/nova_aux/nova_wx.base.txt"
rm "$D/nova_aux/nova_wx.base.xz"
[ -s "$D/nova_aux/nova_wx.base.txt" ] || { echo "缺少辅助码数据 nova_aux/nova_wx.base.txt"; exit 1; }
# 插件：老用户的打法、辅助码都要在（小鹤、微软、搜狗没了会悄悄回到自然码）。
for f in zrm/keys.tsv flypy/keys.tsv mspy/keys.tsv sogou/keys.tsv aux-zrm/codes.tsv aux-flypy/codes.tsv aux-moqi/codes.tsv; do
  [ -s "$D/plugins/$f" ] || { echo "缺少内置插件 plugins/$f（nova-macos 要先用 scripts/build-nova.sh 编出带插件的 app）"; exit 1; }
done
grep -q 'nova_layout' "$D/lua/nova_quanpin.lua" || { echo "nova-macos 的 lua 还不认插件（nova_layout），和这个版本的 Windows 前端对不上"; exit 1; }
# SharedSupport 里的方案比 nova-macos 源码旧时提醒一下（打出来的包用的是 SharedSupport 里的）。
cmp -s "$D/nova.schema.yaml" "$MACOS/nova-schema/nova.schema.yaml" ||
  echo "注意：SharedSupport 的 nova.schema.yaml 和 nova-macos/nova-schema 里的不一样，nova-macos 可能要重新 build-nova.sh"
echo "内置插件 $(ls "$D/plugins" | wc -l | tr -d ' ') 个"
echo "数据 $(du -sh "$D" | cut -f1)"

echo "== 同步打包脚本与数据到 Windows 测试机"
wput nova/win-setup/pack.bat "$W:C:/nova/nova-windows/nova/win-setup/pack.bat"
wput nova/win-setup/sign.bat "$W:C:/nova/nova-windows/nova/win-setup/sign.bat"
if [ -n "${NOVA_SKIP_DATA:-}" ]; then
  wput output/LICENSE.txt "$W:C:/nova/nova-windows/output/LICENSE.txt"
  wput output/nova.nsi "$W:C:/nova/nova-windows/output/nova.nsi"
else
  wssh 'if exist C:\nova\nova-windows\output\nova-data rmdir /s /q C:\nova\nova-windows\output\nova-data' >/dev/null
  # 先本地快速压缩为单文件再 scp 传输（带进度条），避免 Windows OpenSSH 对百 MB 级 stdin 管道死锁/卡慢；
  # 解包仍在 Windows 真实 NTFS 上进行：任何 Windows 保留文件名（如 aux.tsv）都会在此处立刻报错中止。
  COPYFILE_DISABLE=1 tar -cf - -C output nova-data LICENSE.txt nova.nsi | gzip -1 >"$DATA_TGZ"
  scp -O -F "$SSHCFG" "$DATA_TGZ" "$W:C:/nova/nova-windows/output/nova-data.tgz" || { echo "上传数据包失败"; exit 1; }
  rm -f "$DATA_TGZ"
  ssh -F "$SSHCFG" "$W" 'tar -xzf C:/nova/nova-windows/output/nova-data.tgz -C C:/nova/nova-windows/output && del /f /q C:\nova\nova-windows\output\nova-data.tgz'
fi

echo "== 在 Windows 测试机打包（makensis.exe）"
# 版本信息要四段：1.0.5 -> 1.0.5.0，1.0.5.1 不变
VI_VERSION="$(echo "$CORE_VERSION.0.0.0" | cut -d. -f1-4)"
INSTALL_TEST="${NOVA_WIN_INSTALL_TEST:-0}"
PACK_ENV="set \"NOVA_WIN_INSTALL_TEST=$INSTALL_TEST\""
for var in NOVA_SIGN NOVA_SIGN_SHA1 NOVA_SIGN_SUBJECT NOVA_SIGN_AUTO NOVA_SIGN_TIMESTAMP_URL NOVA_SIGN_SKIP_VERIFY; do
  val="${!var:-}"
  if [ -n "$val" ]; then
    case "$val" in
      *[\&\|\<\>\^\%!\"$'\r'$'\n']*)
        echo "错误：$var 包含非法 cmd 特殊字符，请改为写在 Windows 侧 C:\\nova\\sign-env.bat"
        exit 1
        ;;
    esac
    PACK_ENV="$PACK_ENV&& set \"$var=$val\""
  fi
done
pack_out=$(wssh "$PACK_ENV&& C:\nova\nova-windows\nova\win-setup\pack.bat $VERSION $VI_VERSION")
echo "$pack_out"
echo "$pack_out" | grep -q "PACK_OK" || { echo "Windows 打包失败，日志在 Windows 的 C:\\nova\\pack-nsis.log"; exit 1; }
if [ "${NOVA_SIGN:-}" = "1" ]; then
  echo "$pack_out" | grep -q "\[pack\] SIGNED 1" || { echo "错误：NOVA_SIGN=1 但打包产物未完成签名"; exit 1; }
fi
WIN_SHA=$(echo "$pack_out" | tr -d '\r' | awk '/\[pack\] SHA256 / {print tolower($3)}' | tail -1)

echo "== 拷贝一份安装包回 macOS（Windows 侧与桌面均保留）"
mkdir -p output/archives
scp -O -F "$SSHCFG" "$W:C:/nova/nova-windows/output/archives/Nova-${VERSION}-installer.exe" "output/archives/Nova-${VERSION}-installer.exe" || { echo "下载安装包失败"; exit 1; }
ls -la "output/archives/Nova-${VERSION}-installer.exe"
# SHA256SUMS 和安装包一起传到 Release：nova-update 脚本按它校验下载。
(cd output/archives && shasum -a 256 "Nova-${VERSION}-installer.exe" > SHA256SUMS && cat SHA256SUMS)
MAC_SHA=$(awk '{print tolower($1)}' output/archives/SHA256SUMS)
if [ -n "$WIN_SHA" ] && [ "$WIN_SHA" != "$MAC_SHA" ]; then
  echo "拉回安装包 SHA-256 不一致：Windows=${WIN_SHA}，Mac=${MAC_SHA}"
  exit 1
fi
echo "SHA-256 核对一致：$MAC_SHA"
