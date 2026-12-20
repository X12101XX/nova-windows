// Exercise a real hidden popup without changing the user's theme or focus.
#include <NovaTheme.h>
#include <NovaThemeChange.h>
#include <WeaselUI.h>
#include <windowsx.h>

#include <cstdio>
#include <stdexcept>

namespace fs = std::filesystem;
#define REQUIRE(x)                  \
  do {                              \
    if (!(x))                       \
      throw std::runtime_error(#x); \
  } while (0)

namespace {
const auto kPanelDpi = DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2;

struct PanelDpiScope {
  DPI_AWARENESS_CONTEXT previous = nullptr;

  PanelDpiScope() {
    // The process default may already be fixed before wmain. Only the
    // thread that creates and probes the popup needs to use PMv2.
    if (AreDpiAwarenessContextsEqual(GetThreadDpiAwarenessContext(), kPanelDpi))
      return;
    previous = SetThreadDpiAwarenessContext(kPanelDpi);
    if (!previous) {
      const DWORD error = GetLastError();
      fprintf(stderr, "SetThreadDpiAwarenessContext failed: %lu\n", error);
      throw std::runtime_error("cannot enter PMv2");
    }
  }

  ~PanelDpiScope() {
    if (previous)
      SetThreadDpiAwarenessContext(previous);
  }
};

RECT Bounds(HWND window) {
  RECT rect{};
  REQUIRE(GetWindowRect(window, &rect));
  return rect;
}

void CheckPanel(bool server, bool upward, const fs::path& theme) {
  weasel::UI ui;
  ui.InServer() = server;
  ui.status().composing = true;
  auto& ctx = ui.ctx();
  ctx.nova.on = true;
  ctx.nova.input = ctx.preedit.str = L"deng";
  ctx.cinfo.candies = {weasel::Text(L"灯"), weasel::Text(L"等")};
  REQUIRE(ui.Create(nullptr));
  const HWND window = ui.hwnd();
  REQUIRE(AreDpiAwarenessContextsEqual(GetWindowDpiAwarenessContext(window),
                                       kPanelDpi));
  auto layered = [&] {
    return (GetWindowLongPtrW(window, GWL_EXSTYLE) & WS_EX_LAYERED) != 0;
  };
  RECT work{};
  REQUIRE(SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0));
  const LONG x = work.left + 100, y = upward ? work.bottom - 70 : work.top + 50;
  ui.UpdateInputPosition({x, y, x + 1, y + 16});
  nova_theme::panel_skin.clear();
  ui.Refresh();
  const RECT initial = Bounds(window);
  REQUIRE(initial.right > initial.left && initial.bottom > initial.top);
  REQUIRE(!layered() && !IsWindowVisible(window));
  nova_theme::refresh_requested = false;
  SendMessageW(window, nova_theme::kThemeChanged, 0, 0);
  REQUIRE(nova_theme::refresh_requested && !IsWindowVisible(window));
  for (int i = 0; i < 2; i++) {
    auto job = std::make_shared<nova_theme::Request>(nova_theme::component);
    nova_theme::next = job;
    nova_theme::panel_skin = theme;
    ui.Refresh();
    REQUIRE(WaitForSingleObject(job->entered, nova_theme::kTimeout) ==
            WAIT_OBJECT_0);
    REQUIRE(!layered());
    REQUIRE(SetEvent(job->proceed));
    REQUIRE(WaitForSingleObject(job->finished, nova_theme::kTimeout) ==
            WAIT_OBJECT_0);
    REQUIRE(!job->timed_out);
    // A hidden panel consumes a ready image on its next layout.
    ui.Refresh();
    const RECT expanded = Bounds(window);
    REQUIRE(layered() && expanded.left < initial.left &&
            expanded.top < initial.top);
    for (int j = 0; j < 6; ++j) {
      ctx.cinfo.candies[0].str = j % 2 ? L"灯" : L"测试较长的候选文字";
      ui.Refresh();
      const RECT outer = Bounds(window);
      REQUIRE(layered() && !IsWindowVisible(window));
      REQUIRE(j % 2 ? EqualRect(&expanded, &outer)
                    : outer.right > expanded.right);
      auto hit = [&](LONG px, LONG py) {
        return SendMessageW(window, WM_NCHITTEST, 0, MAKELPARAM(px, py));
      };
      REQUIRE(hit(outer.left + 1, outer.top + 1) == HTTRANSPARENT);
      REQUIRE(hit(initial.left + 2, initial.top + 2) == HTCLIENT);
    }
    const auto populated = ctx;
    ctx.preedit.str.clear();
    ctx.cinfo.candies.clear();
    ui.Refresh();
    REQUIRE(!layered());
    const unsigned jobs = nova_theme::submissions;
    if (i == 0) {
      ctx = populated;
      ui.Refresh();
      REQUIRE(layered() && nova_theme::submissions == jobs);
      ui.status().composing = false;
      ui.Hide();
      ui.status().composing = true;
      ui.Refresh();
      REQUIRE(layered() && nova_theme::submissions == jobs);
    } else if (server && upward) {
      // Pump the actual timer on the hidden panel, without another layout.
      REQUIRE(GetModuleHandleW(L"NovaSkinRenderer.dll"));
      MSG message{};
      const auto end = GetTickCount64() + nova_theme::kTimeout;
      while (!PeekMessageW(&message, window, WM_TIMER, WM_TIMER, PM_REMOVE)) {
        REQUIRE(GetTickCount64() < end);
        Sleep(10);
      }
      DispatchMessageW(&message);
      REQUIRE(!GetModuleHandleW(L"NovaSkinRenderer.dll"));
      ctx = populated;
      ui.Refresh();
      REQUIRE(!layered() && nova_theme::submissions == jobs + 1);
    } else {
      if (server) {
        SendMessageW(window, nova_theme::kThemeChanged, 0, 0);
        REQUIRE(!GetModuleHandleW(L"NovaSkinRenderer.dll"));
      }
      ctx = populated;
    }
    nova_theme::panel_skin.clear();
    ui.Refresh();
    const RECT plain = Bounds(window);
    REQUIRE(!layered() && EqualRect(&initial, &plain));
  }
  ui.Destroy(true);
}
}  // namespace

int wmain(int argc, wchar_t** argv) try {
  REQUIRE(argc == 3);
  PanelDpiScope dpi;
  REQUIRE(
      AreDpiAwarenessContextsEqual(GetThreadDpiAwarenessContext(), kPanelDpi));
  REQUIRE(SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)));
  nova_theme::component = fs::absolute(argv[1]);
  const auto theme = fs::absolute(argv[2]) / L"theme.yaml";
  nova_theme::panel_theme.reset(nova_ui_theme_load(theme.u8string().c_str()),
                                nova_ui_theme_free);
  REQUIRE(nova_theme::panel_theme);
  for (bool server : {false, true})
    for (bool upward : {false, true})
      CheckPanel(server, upward, theme);
  REQUIRE(nova_theme::submissions == 9 && nova_theme::lookups == 8);
  nova_theme::panel_theme.reset();
  CoUninitialize();
  puts("Hidden panel input mask tests passed.");
  return 0;
} catch (const std::exception& e) {
  fprintf(stderr, "Panel test failed: %s\n", e.what());
  return 1;
}
