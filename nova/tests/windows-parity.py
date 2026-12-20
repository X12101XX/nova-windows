"""Run isolated native Windows librime checks with the shared learning harness.

From nova-windows: python3 nova/tests/windows-parity.py user@host 1.0.6.3-beta.8
Requires the dedicated Windows build machine with a signed-in test user.
Never alters the installed IME, system input sources, registry, or user profile.
"""
import argparse
import os
import re
import secrets
import subprocess
import tempfile
from pathlib import Path

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("host")
parser.add_argument("version")
args = parser.parse_args()
if not re.fullmatch(r"[\w.-]+@[\w.-]+", args.host) or args.host.startswith("-"):
    parser.error("explicit user@host required")
if not re.fullmatch(r"\d+(?:\.\d+)+(?:-beta\.\d+)?", args.version):
    parser.error("invalid version")
src = (Path(__file__).resolve().parents[3] / "nova-macos/scripts/test-learning-replay.sh").read_text()
driver = src.split('cat > "$TMP/replay.cc" << \'EOF\'\n', 1)[1].split("\nEOF\n", 1)[0]
driver = driver.replace('"librime/src/rime_api.h"', '"rime_api.h"')
# Check a physical digit against the current tree, rather than hard-coding
# the order of rare characters in any particular dictionary build.
anchor = '    } else if (cmd == "show") {'
if driver.count(anchor) != 1:
    raise RuntimeError("shared learning replay driver changed")
driver = driver.replace(anchor, r'''    } else if (cmd == "digit") {
      int n = std::stoi(arg);
      const auto b = tree();
      // Single-block overview: four alternatives, labeled 2..5.
      bool valid = prop("nova_alt_label_start") == "2" && b.size() == 1 &&
                   b[0].size() == 6 && n >= 2 && n <= 9;
      if (n > 5) {
        keys(arg);
        check("unlisted_" + arg, valid && last_commit.empty() &&
              prop("nova_raw_str") == "ui" + arg, "raw=" + prop("nova_raw_str"));
        continue;
      }
      std::string expected = valid ? b[0][n] : "";
      keys(arg);
      check("digit_" + arg, valid && !expected.empty() && last_commit == expected,
            "expected=" + expected + " commit=" + last_commit + " " + tree_text());
''' + anchor)
name = "parity-" + secrets.token_hex(8)
remote = "C:/nova/" + name
opts = ["-o", "BatchMode=yes", "-o", "StrictHostKeyChecking=yes", "-o", "ConnectTimeout=8"]

def ssh(command):
    subprocess.run(["ssh", *opts, args.host, command], check=True, timeout=240)

def case(label):
    return src.split("run_case " + label + " ", 1)[1].split("\n", 1)[1].split("\nEOF", 1)[0]

with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    def write(path, data):
        f = root / path
        f.parent.mkdir(parents=True, exist_ok=True)
        f.write_text(data + "\n", encoding="utf-8")
    write("driver.cpp", driver)
    write("map/keys.yaml", "number_one_commits: true")
    write("dictplug/words.tsv", "切词器\tqie ci qi")
    commands = [r"""@echo off
setlocal
cd /d "%~dp0" || exit /b 1
set "vswhere=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
for /f "usebackq delims=" %%v in (`"%vswhere%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "vs=%%v"
call "%vs%\VC\Auxiliary\Build\vcvarsall.bat" x64 >nul || exit /b 1
set "lr=C:\nova\src\librime\dist"
cl /nologo /utf-8 /EHsc /std:c++17 /DNOMINMAX /I"%lr%\include" driver.cpp "%lr%\lib\rime.lib" /Fe:probe.exe || exit /b 1
set "app=%ProgramFiles%\Nova\nova-VERSION"
copy /y "%app%\*.dll" . >nul || exit /b 1
xcopy "%app%\data" shared\ /E /I /Q /Y >nul || exit /b 1
mkdir log
set "rc=0"
""".replace("VERSION", args.version)]
    def run(label, user, body):
        write(user + "/nova.custom.yaml", "patch:\n  translator/enable_user_dict: false")
        (root / user / "nova_lm").mkdir(exist_ok=True)
        write(label + ".txt", body)
        commands.append(f'probe.exe {remote}/shared {remote}/{user} {remote}/log {label} <{label}.txt 2>{label}.err || set rc=1')
    for label in ("H2", "H2-restart", "L", "L-restart"):
        run(label, "u" + label.split("-")[0], case(label).replace("com.example.notes", "notes.exe").replace("com.example.vault", "vault.exe"))
    for label, setting, want in [("fallback", "", "切瓷器"), ("boost", "boost\ttrue", "切词器"),
                                 ("legacy", "priority\tboost", "切词器"), ("disabled", "priority\tboost\nboost\tfalse", "切瓷器")]:
        write(label + "/plugin_settings/dictplug.tsv", setting)
        run(label, label, f"reset\nset nova_dicts {remote}/dictplug/\nkeys qxciqi\ntop {label} {want}\nhas visible 切词器")
    run("default1", "u1", "reset\nkeys like1\ncommit alt 李克")
    run("keys1", "u2", f"set nova_keymap_dirs {remote}/map/\nset nova_plugins_gen 9\nreset\nkeys like1\ncommit first 立刻\nreset\nkeys like2\ncommit alt 李克")
    run("digits", "digits", f"set nova_keymap_dirs {remote}/map/\nset nova_plugins_gen 7\n" +
        "".join(f"reset\nkeys ui\ndigit {n}\n" for n in range(2, 10)))
    run("other_app", "uH2", r"""set nova_lm_app editor.exe
reset
keys gvdhannq{space}
commit editor_lexicon 归档按钮""")
    run("app_restart", "uH2", r"""line_match notes_retained nova_lm/personal_memory_apps.tsv ^notes\.exe\t归档\t1\t[0-9]+$
line_match editor_separate nova_lm/personal_memory_apps.tsv ^editor\.exe\t归档\t1\t[0-9]+$
file_lacks no_pick_leak nova_learned_apps.txt editor.exe\tlqrs\t刘荣""")
    commands.append("exit /b %rc%")
    write("run.cmd", "\n".join(commands).replace("\n", "\r\n"))
    ssh("cmd /c mkdir C:\\nova\\" + name)
    try:
        archive = subprocess.check_output(["tar", "-cf", "-", "-C", tmp, "."],
                                          env={**os.environ, "COPYFILE_DISABLE": "1"})
        subprocess.run(["ssh", *opts, args.host, "tar -xf - -C " + remote], input=archive, check=True)
        ssh("cmd /c C:\\nova\\" + name + "\\run.cmd")
    finally:
        ssh("cmd /c rmdir /s /q C:\\nova\\" + name)
