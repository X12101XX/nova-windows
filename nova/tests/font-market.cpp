// Run on a dedicated Windows test desktop. Refuse to reuse a user's window.
// The caller supplies the full path to the built NovaPlugins.exe.
#include <windows.h>
#include <cstdio>
#include <string>

namespace {
constexpr wchar_t kClass[] = L"NovaPluginsCenterWindow";
constexpr wchar_t kFlags[] = L" --tab market --category font";

HANDLE Start(const wchar_t* exe, bool fonts, DWORD* pid) {
  STARTUPINFOW si = {};
  si.cb = sizeof(si);
  PROCESS_INFORMATION pi = {};
  std::wstring cmd = L"\"" + std::wstring(exe) + L"\"";
  if (fonts)
    cmd += kFlags;
  if (!CreateProcessW(exe, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr,
                      nullptr, &si, &pi))
    return nullptr;
  CloseHandle(pi.hThread);
  *pid = pi.dwProcessId;
  return pi.hProcess;
}

bool Check(const wchar_t* exe, bool cold) {
  if (FindWindowW(kClass, nullptr)) {
    puts("SKIP: existing plugin center is not owned by test");
    return false;
  }
  DWORD pid = 0;
  HANDLE process = Start(exe, cold, &pid);
  if (!process) {
    printf("launch error: %lu\n", GetLastError());
    return false;
  }
  HWND wnd = nullptr;
  bool ok = false;
  for (int n = 0; n < 160; ++n) {
    Sleep(100);
    if (WaitForSingleObject(process, 0) == WAIT_OBJECT_0) {
      DWORD code = 0;
      GetExitCodeProcess(process, &code);
      printf("early exit %lu\n", code);
      break;
    }
    HWND candidate = FindWindowW(kClass, nullptr);
    DWORD owner = 0;
    if (candidate)
      GetWindowThreadProcessId(candidate, &owner);
    if (owner != pid)
      continue;
    wnd = candidate;
    HWND combo = GetDlgItem(wnd, 3003);
    if (!combo || !IsWindowVisible(wnd))
      continue;
    DWORD_PTR index = 0;
    if (!SendMessageTimeoutW(combo, CB_GETCURSEL, 0, 0, SMTO_ABORTIFHUNG,
                             1000, &index))
      continue;
    if (n % 10 == 0 || index == 12)
      printf("category: %llu\n", static_cast<unsigned long long>(index));
    if (!cold) {
      if (index != 0)
        break;
      DWORD second = 0;
      HANDLE other = Start(exe, true, &second);
      if (!other)
        break;
      DWORD status = WaitForSingleObject(other, 10000);
      CloseHandle(other);
      if (status != WAIT_OBJECT_0)
        break;
      cold = true;
      continue;
    }
    if (index == 12) {  // kCategories: 扩展字体
      ok = true;
      break;
    }
  }
  if (wnd)
    PostMessageW(wnd, WM_CLOSE, 0, 0);
  if (!wnd)
    puts("no test window");
  if (WaitForSingleObject(process, 60000) != WAIT_OBJECT_0) {
    puts("plugin center still running after close");
    ok = false;
  }
  CloseHandle(process);
  return ok;
}
}  // namespace

int wmain(int argc, wchar_t** argv) {
  if (argc != 2 || !Check(argv[1], true))
    return 1;
  puts("PASS font category on cold launch");
  if (!Check(argv[1], false))
    return 2;
  puts("PASS font category in existing window");
  return 0;
}
