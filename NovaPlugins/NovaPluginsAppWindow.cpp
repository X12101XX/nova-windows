#include "stdafx.h"
#include "NovaPluginsAppWindow.h"
#include "NovaMarketplace.h"
#include "NovaPluginsResource.h"
#include "NovaPluginStore.h"
#include "StaticSkinComponent.h"
#include "ThemePreview.h"
#include <NovaOptions.h>
#include <NovaThemeChange.h>
#include <WeaselIPC.h>
#include <WeaselUtility.h>
#include <shlobj.h>
#include <windowsx.h>
#include <cmath>
#include <cstdio>
#include <cwchar>

namespace np = nova_plugins;
namespace nm = nova_market;
namespace skin_component = nova_plugins_app::static_skin;
namespace fs = std::filesystem;

namespace {

constexpr wchar_t kWindowClass[] = L"NovaPluginsCenterWindow";
constexpr wchar_t kSourceDlgClass[] = L"NovaPluginSourceDialogWindow";
constexpr wchar_t kMutexName[] = L"NovaPluginsCenterExclusiveMutex";
constexpr ULONG_PTR kCopyImportMagic = 0x4E4F5641;

constexpr UINT WM_NOVA_OPEN_FONTS = WM_APP + 16;
constexpr UINT WM_NOVA_MARKET_FETCHED = WM_APP + 10;    // lParam: nm::FetchRegistryOutcome*
constexpr UINT WM_NOVA_TASK_PROGRESS = WM_APP + 11;     // lParam: std::wstring*
constexpr UINT WM_NOVA_MARKET_INSTALLED = WM_APP + 12;  // lParam: nm::InstallOutcome*
constexpr UINT WM_NOVA_LOCAL_CONFIRM = WM_APP + 13;     // lParam: LocalConfirm*
constexpr UINT WM_NOVA_LOCAL_IMPORTED = WM_APP + 14;    // lParam: nova_store::ImportOutcome*
constexpr UINT WM_NOVA_MARKET_PREVIEW =
    WM_APP + 15;  // lParam: nm::ThemePreview*

enum : int {
  IDC_MODE_INSTALLED = 3001,
  IDC_MODE_MARKET = 3002,
  IDC_CATEGORY = 3003,
  IDC_SEARCH = 3004,
  IDC_REFRESH_MARKET = 3005,
  IDC_SOURCE_SETTINGS = 3006,
  IDC_IMPORT_LOCAL = 3007,
  IDC_UPDATE_ALL = 3008,

  IDC_LIST = 3010,
  IDC_OPEN_PLUGINS_DIR = 3011,
  IDC_SUBMIT_PLUGIN = 3012,

  IDC_BTN_PRIMARY = 3020,
  IDC_BTN_UPDATE = 3021,
  IDC_BTN_OPEN_DIR = 3022,
  IDC_BTN_HOMEPAGE = 3023,
  IDC_BTN_UNINSTALL = 3024,
  IDC_BTN_SKIN = 3025,
  IDC_BTN_PREVIEW = 3026,

  IDC_README = 3030,
  IDC_STATUS = 3031,

  IDC_SETTING_BASE = 3200,

  // 源设置对话框控件 ID
  IDC_SRC_EDIT = 3501,
  IDC_SRC_RESET = 3502,
};

enum class ViewMode {
  kInstalled = 0,
  kMarket = 1,
};

struct CategorySpec {
  const char* type;
  const wchar_t* label;
};

constexpr CategorySpec kCategories[] = {
    {"", L"全部"},
    {"shuangpin", L"双拼方案"},
    {"table", L"码表方案"},
    {"aux", L"辅助码"},
    {"hook", L"功能钩子"},
    {"dict", L"词库"},
    {"phrase", L"短语"},
    {"algebra", L"拼写规则"},
    {"keymap", L"按键映射"},
    {"model", L"语言模型"},
    {"theme", L"外观主题"},
    {"punct", L"符号标点"},
    {"font", L"扩展字体"},
};

struct SettingCtrl {
  np::PluginSetting spec;
  HWND label = NULL;
  HWND control = NULL;
  HWND value_lbl = NULL;
  HWND hint_lbl = NULL;
  int slider_scale = 10;
};

struct LocalConfirm {
  std::wstring path;
  nova_store::ImportPreview preview;
  nova_plugins_app::ThemePicture picture;
};

struct ThemePalette {
  bool dark = false;
  COLORREF header_bg = RGB(0xF6, 0xF8, 0xFA);
  COLORREF sidebar_bg = RGB(0xF3, 0xF5, 0xF8);
  COLORREF content_bg = RGB(0xFF, 0xFF, 0xFF);
  COLORREF card_bg = RGB(0xF8, 0xFA, 0xFC);
  COLORREF divider = RGB(0xE2, 0xE8, 0xF0);
  COLORREF text_primary = RGB(0x0F, 0x17, 0x2A);
  COLORREF text_secondary = RGB(0x47, 0x55, 0x69);
  COLORREF text_muted = RGB(0x64, 0x74, 0x8B);
  COLORREF accent = RGB(0x25, 0x63, 0xEB);
  COLORREF accent_hover = RGB(0x1D, 0x4E, 0xD8);
  COLORREF accent_text = RGB(0xFF, 0xFF, 0xFF);
  COLORREF sel_bg = RGB(0xE6, 0xF0, 0xFE);
  COLORREF sel_border = RGB(0xBF, 0xDB, 0xFE);
  COLORREF hover_bg = RGB(0xE9, 0xEE, 0xF5);
  COLORREF tab_idle_bg = RGB(0xEB, 0xEF, 0xF4);
  COLORREF tab_active_bg = RGB(0xFF, 0xFF, 0xFF);
  COLORREF tab_active_border = RGB(0xCB, 0xD5, 0xE1);
  COLORREF error_text = RGB(0xDC, 0x26, 0x26);
};

struct BadgeSpec {
  std::wstring text;
  COLORREF fg = 0;
  COLORREF bg = 0;
};

struct ListRow {
  enum class Kind {
    kHeader = 0,
    kInstalled = 1,
    kMarket = 2,
  };
  Kind kind = Kind::kHeader;
  size_t index = 0;
  std::wstring header_title;
  int header_count = 0;
};

ThemePalette make_palette(bool dark) {
  ThemePalette p;
  p.dark = dark;
  if (!dark)
    return p;
  p.header_bg = RGB(0x1E, 0x21, 0x26);
  p.sidebar_bg = RGB(0x18, 0x1B, 0x1F);
  p.content_bg = RGB(0x23, 0x27, 0x2E);
  p.card_bg = RGB(0x1C, 0x20, 0x26);
  p.divider = RGB(0x32, 0x38, 0x42);
  p.text_primary = RGB(0xF1, 0xF5, 0xF9);
  p.text_secondary = RGB(0xCB, 0xD5, 0xE1);
  p.text_muted = RGB(0x94, 0xA3, 0xB8);
  p.accent = RGB(0x3B, 0x82, 0xF6);
  p.accent_hover = RGB(0x60, 0xA5, 0xFA);
  p.accent_text = RGB(0xFF, 0xFF, 0xFF);
  p.sel_bg = RGB(0x27, 0x37, 0x52);
  p.sel_border = RGB(0x3B, 0x59, 0x84);
  p.hover_bg = RGB(0x22, 0x26, 0x2D);
  p.tab_idle_bg = RGB(0x26, 0x2B, 0x33);
  p.tab_active_bg = RGB(0x33, 0x3A, 0x45);
  p.tab_active_border = RGB(0x47, 0x55, 0x69);
  p.error_text = RGB(0xF8, 0x71, 0x71);
  return p;
}

BadgeSpec make_status_badge(const ThemePalette& pal,
                            const std::wstring& label,
                            int tone) {
  // tone: 0=neutral, 1=accent(blue), 2=success(green), 3=warn(amber), 4=danger(red)
  if (!pal.dark) {
    switch (tone) {
      case 1: return {label, RGB(0x1D, 0x4E, 0xD8), RGB(0xDB, 0xEA, 0xFE)};
      case 2: return {label, RGB(0x04, 0x78, 0x57), RGB(0xD1, 0xFA, 0xE5)};
      case 3: return {label, RGB(0xB4, 0x53, 0x09), RGB(0xFE, 0xF3, 0xC7)};
      case 4: return {label, RGB(0xB9, 0x1C, 0x1C), RGB(0xFE, 0xE2, 0xE2)};
      default: return {label, RGB(0x47, 0x55, 0x69), RGB(0xE2, 0xE8, 0xF0)};
    }
  }
  switch (tone) {
    case 1: return {label, RGB(0x93, 0xC5, 0xFD), RGB(0x1E, 0x3A, 0x5F)};
    case 2: return {label, RGB(0x6E, 0xE7, 0xB7), RGB(0x13, 0x3A, 0x2C)};
    case 3: return {label, RGB(0xFC, 0xD3, 0x4D), RGB(0x42, 0x2E, 0x12)};
    case 4: return {label, RGB(0xFC, 0xA5, 0xA5), RGB(0x45, 0x1A, 0x1A)};
    default: return {label, RGB(0xCB, 0xD5, 0xE1), RGB(0x2E, 0x34, 0x40)};
  }
}

struct AppWindow {
  HWND hwnd = NULL;
  HFONT font = NULL;
  HFONT bold = NULL;
  HFONT small_font = NULL;
  HFONT small_bold = NULL;
  HFONT title_font = NULL;
  int dpi = 96;
  ViewMode mode = ViewMode::kInstalled;

  ThemePalette pal;
  HBRUSH br_header = NULL;
  HBRUSH br_sidebar = NULL;
  HBRUSH br_content = NULL;
  HBRUSH br_card = NULL;

  // 布局几何（供 WM_PAINT 绘制分区背景、分割线与徽章）
  int header_bottom_y = 0;
  int sidebar_right_x = 0;
  int left_bottom_y = 0;
  RECT badges_rect = {};
  RECT readme_frame_rect = {};
  RECT status_sep_rect = {};

  // 顶部工具栏
  HWND mode_installed_btn = NULL;
  HWND mode_market_btn = NULL;
  HWND category_combo = NULL;
  HWND search_edit = NULL;
  HWND update_all_btn = NULL;
  HWND refresh_btn = NULL;
  HWND source_btn = NULL;
  HWND import_btn = NULL;
  bool update_all_visible = false;
  std::vector<nm::MarketEntry> batch_queue;
  size_t batch_total = 0;
  size_t batch_done = 0;
  size_t batch_ok = 0;
  bool batch_has_skin = false;
  bool batch_has_font = false;
  std::vector<std::wstring> batch_failures;

  // 左侧分组列表 + 底栏
  HWND list_box = NULL;
  HWND open_plugins_dir_btn = NULL;
  HWND submit_plugin_btn = NULL;
  HWND drop_hint_lbl = NULL;
  std::vector<ListRow> rows;
  int hover_row = -1;
  int last_selected_row = -1;

  // 右侧详情区
  HWND title_lbl = NULL;
  std::vector<BadgeSpec> detail_badges;
  HWND desc_lbl = NULL;
  HWND meta_lbl = NULL;
  HWND problems_lbl = NULL;
  HWND status_edit = NULL;
  bool status_visible = false;

  HWND btn_primary = NULL;
  HWND btn_update = NULL;
  HWND btn_skin = NULL;
  HWND btn_preview = NULL;
  HWND btn_open_dir = NULL;
  HWND btn_homepage = NULL;
  HWND btn_uninstall = NULL;

  HWND settings_hdr = NULL;
  std::string settings_plugin_id;
  std::vector<SettingCtrl> setting_ctrls;

  HWND readme_edit = NULL;
  RECT picture_rect{};
  nova_plugins_app::ThemePicture picture;
  nm::ThemePreview market_preview;

  std::wstring desc_text;
  std::wstring meta_text;
  std::wstring problems_text;
  bool status_is_error = false;

  // 数据状态
  std::vector<np::Plugin> plugins;
  DWORD last_plugins_gen = 0;

  nm::MarketRegistry registry;
  std::string succeeded_base;
  bool market_loaded = false;
  bool fetching_market = false;
  bool busy_task = false;

  std::thread fetch_worker;
  std::thread task_worker;

  int px(int dip) const { return MulDiv(dip, dpi, 96); }
};

AppWindow* g = nullptr;

std::wstring w(const std::string& s) {
  return u8tow(s);
}

void sync_installed_fonts() {
  if (!g)
    return;
  wchar_t local_app[MAX_PATH] = {};
  if (FAILED(SHGetFolderPathW(NULL, CSIDL_LOCAL_APPDATA, NULL, 0, local_app)))
    return;
  const std::filesystem::path fonts_dir =
      std::filesystem::path(local_app) / L"Microsoft" / L"Windows" / L"Fonts";
  const std::filesystem::path state_dir = WeaselUserDataPath() / L"plugin_data";
  const std::filesystem::path record_file =
      state_dir / L"nova_installed_fonts.txt";

  std::map<std::string, std::filesystem::path> desired;
  for (const auto& p : g->plugins) {
    if (p.type != "font" || !p.usable() || !nova_store::is_enabled(p))
      continue;
    std::error_code ec;
    for (std::filesystem::directory_iterator it(p.dir, ec), end; !ec && it != end;
         it.increment(ec)) {
      if (!it->is_regular_file(ec))
        continue;
      const std::string name = np::u8name(it->path());
      const std::string ext = np::lower(np::path_extension(name));
      if (np::font_only_extensions().count(ext))
        desired[name] = it->path();
    }
  }

  std::set<std::string> previous;
  {
    std::string raw;
    if (np::read_file(record_file, &raw)) {
      size_t pos = 0;
      while (pos < raw.size()) {
        size_t nl = raw.find('\n', pos);
        if (nl == std::string::npos)
          nl = raw.size();
        std::string line = raw.substr(pos, nl - pos);
        if (!line.empty() && line.back() == '\r')
          line.pop_back();
        if (!line.empty())
          previous.insert(line);
        pos = nl + 1;
      }
    }
  }
  if (desired.empty() && previous.empty())
    return;

  std::error_code ec;
  std::filesystem::create_directories(fonts_dir, ec);
  std::filesystem::create_directories(state_dir, ec);

  HKEY hkey = NULL;
  const bool reg_ok =
      (RegCreateKeyExW(
           HKEY_CURRENT_USER,
           L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\Fonts", 0, NULL,
           0, KEY_SET_VALUE, NULL, &hkey, NULL) == ERROR_SUCCESS);

  bool changed = false;
  for (const auto& old_name : previous) {
    if (desired.count(old_name))
      continue;
    const auto dst = fonts_dir / w(old_name);
    const std::wstring reg_val = L"Nova " + w(old_name);
    if (reg_ok)
      RegDeleteValueW(hkey, reg_val.c_str());
    RemoveFontResourceW(dst.c_str());
    std::filesystem::remove(dst, ec);
    changed = true;
  }

  std::set<std::string> owned;
  for (const auto& kv : desired) {
    const auto dst = fonts_dir / w(kv.first);
    const std::wstring reg_val = L"Nova " + w(kv.first);
    const bool was_owned = previous.count(kv.first) > 0;
    const bool exists = std::filesystem::exists(dst, ec);
    if (was_owned) {
      if (!exists) {
        std::filesystem::copy_file(kv.second, dst, ec);
        if (!ec) {
          AddFontResourceW(dst.c_str());
          if (reg_ok) {
            const std::wstring dst_s = dst.wstring();
            RegSetValueExW(
                hkey, reg_val.c_str(), 0, REG_SZ,
                reinterpret_cast<const BYTE*>(dst_s.c_str()),
                static_cast<DWORD>((dst_s.size() + 1) * sizeof(wchar_t)));
          }
          changed = true;
        }
      }
      owned.insert(kv.first);
    } else if (!exists) {
      std::filesystem::copy_file(kv.second, dst, ec);
      if (!ec) {
        AddFontResourceW(dst.c_str());
        if (reg_ok) {
          const std::wstring dst_s = dst.wstring();
          RegSetValueExW(
              hkey, reg_val.c_str(), 0, REG_SZ,
              reinterpret_cast<const BYTE*>(dst_s.c_str()),
              static_cast<DWORD>((dst_s.size() + 1) * sizeof(wchar_t)));
        }
        owned.insert(kv.first);
        changed = true;
      }
    }
  }
  if (reg_ok)
    RegCloseKey(hkey);

  std::string out;
  for (const auto& name : owned) {
    out += name;
    out += '\n';
  }
  {
    std::ofstream f(record_file, std::ios::binary | std::ios::trunc);
    if (f)
      f.write(out.data(), static_cast<std::streamsize>(out.size()));
  }
  if (changed) {
    SendMessageTimeoutW(HWND_BROADCAST, WM_FONTCHANGE, 0, 0, SMTO_ABORTIFHUNG,
                        500, nullptr);
  }
}

void notify_server() {
  sync_installed_fonts();
  weasel::Client client;
  if (client.Connect())
    client.TrayCommand(ID_NOVA_OPTIONS_CHANGED);
}

bool is_http_url(const std::string& url) {
  const std::string low = np::lower(url);
  return np::starts_with(low, "https://") || np::starts_with(low, "http://");
}

std::wstring format_size(int64_t bytes) {
  if (bytes <= 0)
    return L"未知";
  wchar_t buf[64] = {};
  if (bytes < 1024) {
    swprintf_s(buf, L"%lld B", static_cast<long long>(bytes));
  } else if (bytes < 1024 * 1024) {
    swprintf_s(buf, L"%.1f KB", static_cast<double>(bytes) / 1024.0);
  } else {
    const double mb = static_cast<double>(bytes) / (1024.0 * 1024.0);
    if (mb < 10.0)
      swprintf_s(buf, L"%.2f MB", mb);
    else
      swprintf_s(buf, L"%.1f MB", mb);
  }
  return buf;
}

std::wstring normalize_crlf(const std::string& utf8) {
  std::string out;
  out.reserve(utf8.size() + 64);
  for (size_t i = 0; i < utf8.size(); ++i) {
    if (utf8[i] == '\r') {
      if (i + 1 < utf8.size() && utf8[i + 1] == '\n')
        ++i;
      out += "\r\n";
    } else if (utf8[i] == '\n') {
      out += "\r\n";
    } else {
      out += utf8[i];
    }
  }
  return u8tow(out);
}

std::wstring to_lower_ascii_w(std::wstring s) {
  for (wchar_t& c : s) {
    if (c >= L'A' && c <= L'Z')
      c = wchar_t(c - L'A' + L'a');
  }
  return s;
}

bool contains_ci(const std::string& hay_utf8, const std::wstring& needle_lower) {
  if (needle_lower.empty())
    return true;
  const std::wstring hay = to_lower_ascii_w(w(hay_utf8));
  return hay.find(needle_lower) != std::wstring::npos;
}

std::string installed_type_label(const std::string& type) {
  if (type == "shuangpin")
    return u8"双拼方案";
  if (type == "table")
    return u8"码表方案";
  if (type == "aux")
    return u8"辅助码";
  if (type == "hook")
    return u8"功能钩子";
  if (type == "dict")
    return u8"词库";
  if (type == "phrase")
    return u8"短语";
  if (type == "algebra")
    return u8"拼写规则";
  if (type == "keymap")
    return u8"按键映射";
  if (type == "model")
    return u8"语言模型";
  if (type == "theme")
    return u8"外观主题";
  if (type == "punct")
    return u8"符号标点";
  if (type == "font")
    return u8"扩展字体";
  return type;
}

const nm::MarketEntry* find_market_entry(const std::string& id) {
  if (!g)
    return nullptr;
  for (const auto& e : g->registry.plugins) {
    if (e.id == id)
      return &e;
  }
  return nullptr;
}

const np::Plugin* find_installed_plugin(const std::string& id) {
  if (!g)
    return nullptr;
  for (const auto& p : g->plugins) {
    if (p.id == id && p.usable())
      return &p;
  }
  for (const auto& p : g->plugins) {
    if (p.id == id)
      return &p;
  }
  return nullptr;
}

bool has_market_update(const np::Plugin& p) {
  const nm::MarketEntry* me = find_market_entry(p.id);
  if (!me || me->version.empty())
    return false;
  if (p.version.empty())
    return !p.builtin;
  return nm::version_less(p.version, me->version);
}

std::vector<nm::MarketEntry> collect_updatable_entries() {
  std::vector<nm::MarketEntry> out;
  if (!g)
    return out;
  for (const auto& p : g->plugins) {
    if (p.builtin || !has_market_update(p))
      continue;
    const nm::MarketEntry* me = find_market_entry(p.id);
    if (!me)
      continue;
    if (!me->min_nova_version.empty() &&
        nm::version_less(np::kNovaVersion, me->min_nova_version))
      continue;
    out.push_back(*me);
  }
  return out;
}

HWND create_ctrl(const wchar_t* cls,
                 const wchar_t* text,
                 DWORD style,
                 int id = 0,
                 HFONT font = NULL,
                 DWORD ex_style = 0) {
  HWND c = CreateWindowExW(ex_style, cls, text, WS_CHILD | WS_VISIBLE | style,
                           0, 0, 0, 0, g->hwnd, (HMENU)(INT_PTR)id,
                           GetModuleHandleW(NULL), NULL);
  SendMessageW(c, WM_SETFONT, (WPARAM)(font ? font : g->font), TRUE);
  return c;
}

void move_ctrl(HWND c, int x, int y, int width, int height) {
  if (c)
    SetWindowPos(c, NULL, x, y, width, height, SWP_NOZORDER | SWP_NOACTIVATE);
}

int measure_text_height(HDC dc, HFONT font, const std::wstring& text, int width) {
  if (text.empty() || width <= 0)
    return 0;
  HGDIOBJ old = SelectObject(dc, font);
  RECT rc = {0, 0, width, 0};
  DrawTextW(dc, text.c_str(), -1, &rc,
            DT_LEFT | DT_WORDBREAK | DT_NOPREFIX | DT_CALCRECT);
  SelectObject(dc, old);
  return (rc.bottom - rc.top) + g->px(6);
}

void layout();

void destroy_theme_brushes() {
  if (!g)
    return;
  auto del = [](HBRUSH& b) {
    if (b) {
      DeleteObject(b);
      b = NULL;
    }
  };
  del(g->br_header);
  del(g->br_sidebar);
  del(g->br_content);
  del(g->br_card);
}

void apply_dwm_titlebar_theme(HWND hwnd, bool dark) {
  if (!hwnd)
    return;
  HMODULE dwm = LoadLibraryW(L"dwmapi.dll");
  if (!dwm)
    return;
  using DwmSetAttrFn = HRESULT(WINAPI*)(HWND, DWORD, LPCVOID, DWORD);
  auto fn = reinterpret_cast<DwmSetAttrFn>(
      GetProcAddress(dwm, "DwmSetWindowAttribute"));
  if (fn) {
    const BOOL val = dark ? TRUE : FALSE;
    // 20 = DWMWA_USE_IMMERSIVE_DARK_MODE (Win10 20H1+ / Win11), 19 = older Win10
    if (FAILED(fn(hwnd, 20, &val, sizeof(val))))
      fn(hwnd, 19, &val, sizeof(val));
  }
  FreeLibrary(dwm);
}

void apply_theme() {
  if (!g)
    return;
  destroy_theme_brushes();
  g->pal = make_palette(IsUserDarkMode() != FALSE);
  g->br_header = CreateSolidBrush(g->pal.header_bg);
  g->br_sidebar = CreateSolidBrush(g->pal.sidebar_bg);
  g->br_content = CreateSolidBrush(g->pal.content_bg);
  g->br_card = CreateSolidBrush(g->pal.card_bg);
  if (g->hwnd) {
    apply_dwm_titlebar_theme(g->hwnd, g->pal.dark);
    if (g->list_box)
      SetWindowTheme(g->list_box, g->pal.dark ? L"DarkMode_Explorer" : L"Explorer", NULL);
    if (g->readme_edit)
      SetWindowTheme(g->readme_edit, g->pal.dark ? L"DarkMode_Explorer" : L"Explorer", NULL);
    InvalidateRect(g->hwnd, NULL, TRUE);
    if (g->list_box)
      InvalidateRect(g->list_box, NULL, TRUE);
  }
}

void set_status(const std::wstring& text, bool is_error) {
  if (!g || !g->status_edit)
    return;
  g->status_is_error = is_error;
  const bool show = !text.empty();
  const bool vis_changed = (g->status_visible != show);
  g->status_visible = show;
  SetWindowTextW(g->status_edit, normalize_crlf(wtou8(text)).c_str());
  ShowWindow(g->status_edit, show ? SW_SHOW : SW_HIDE);
  if (vis_changed) {
    layout();
  } else {
    InvalidateRect(g->status_edit, NULL, TRUE);
  }
}

void layout();

void sync_toolbar_busy_state() {
  if (!g)
    return;
  EnableWindow(g->refresh_btn,
               (!g->fetching_market && g->batch_total == 0) ? TRUE : FALSE);
  EnableWindow(g->import_btn, !g->busy_task ? TRUE : FALSE);
  if (g->update_all_btn) {
    const size_t n = collect_updatable_entries().size();
    const bool show = n > 0 || g->batch_total > 0;
    if (show) {
      const std::wstring text =
          g->batch_total > 0
              ? (L"更新中 (" + std::to_wstring(g->batch_done) + L"/" +
                 std::to_wstring(g->batch_total) + L")")
              : (L"全部更新 (" + std::to_wstring(n) + L")");
      SetWindowTextW(g->update_all_btn, text.c_str());
    }
    ShowWindow(g->update_all_btn, show ? SW_SHOW : SW_HIDE);
    EnableWindow(
        g->update_all_btn,
        (!g->busy_task && !g->fetching_market && n > 0) ? TRUE : FALSE);
    if (show != g->update_all_visible) {
      g->update_all_visible = show;
      layout();
    }
  }
}

// MARK: - 布局计算

void layout() {
  if (!g || !g->hwnd || !g->list_box)
    return;
  RECT rc = {};
  GetClientRect(g->hwnd, &rc);
  const int cw = rc.right - rc.left;
  const int ch = rc.bottom - rc.top;
  if (cw <= 0 || ch <= 0)
    return;

  const int m = g->px(14);
  const int gap = g->px(8);
  const int top_pad_y = g->px(11);
  const int top_h = g->px(28);
  g->header_bottom_y = top_pad_y * 2 + top_h;

  // 顶部栏：[已安装 (N)][插件市场 (M)]  [分类筛选]  [搜索框……]  [刷新市场][源设置…][导入本地包…]
  int tx = m;
  const int inst_tab_w = g->px(108);
  const int mkt_tab_w = g->px(116);
  move_ctrl(g->mode_installed_btn, tx, top_pad_y, inst_tab_w, top_h);
  tx += inst_tab_w + g->px(4);
  move_ctrl(g->mode_market_btn, tx, top_pad_y, mkt_tab_w, top_h);
  tx += mkt_tab_w + g->px(10);

  const int cat_w = g->px(106);
  SetWindowPos(g->category_combo, NULL, tx, top_pad_y + g->px(2), cat_w, g->px(300),
               SWP_NOZORDER | SWP_NOACTIVATE);
  tx += cat_w + gap;

  const int refresh_w = g->px(78);
  const int src_w = g->px(74);
  const int update_all_w = g->update_all_visible ? g->px(98) : 0;
  const int update_all_gap = g->update_all_visible ? g->px(6) : 0;
  const int imp_w = g->px(112);
  const int right_btns_w = update_all_w + update_all_gap + refresh_w +
                           g->px(6) + src_w + g->px(6) + imp_w;
  const int right_btns_x = (std::max)(tx + g->px(80) + gap, cw - m - right_btns_w);

  const int search_w = (std::max)(g->px(80), right_btns_x - gap - tx);
  move_ctrl(g->search_edit, tx, top_pad_y + g->px(2), search_w, top_h - g->px(4));

  int bx = right_btns_x;
  if (g->update_all_btn && g->update_all_visible) {
    move_ctrl(g->update_all_btn, bx, top_pad_y, update_all_w, top_h);
    bx += update_all_w + update_all_gap;
  }
  move_ctrl(g->refresh_btn, bx, top_pad_y, refresh_w, top_h);
  bx += refresh_w + g->px(6);
  move_ctrl(g->source_btn, bx, top_pad_y, src_w, top_h);
  bx += src_w + g->px(6);
  move_ctrl(g->import_btn, bx, top_pad_y, imp_w, top_h);

  // 左侧分组列表 + 底栏（对齐 macOS）
  const int body_top = g->header_bottom_y + 1;
  const int left_w = (std::min)(g->px(330), (std::max)(g->px(248), cw * 34 / 100));
  g->sidebar_right_x = left_w;
  const int left_bottom_h = g->px(38);
  g->left_bottom_y = (std::max)(body_top + g->px(80), ch - left_bottom_h);
  const int list_h = (std::max)(g->px(60), g->left_bottom_y - body_top - g->px(4));
  move_ctrl(g->list_box, 0, body_top + g->px(4), left_w, list_h);

  const int dir_btn_w = g->px(108);
  const int dir_btn_h = g->px(24);
  const int lb_y = g->left_bottom_y + (left_bottom_h - dir_btn_h) / 2;
  move_ctrl(g->open_plugins_dir_btn, g->px(10), lb_y, dir_btn_w, dir_btn_h);
  const int submit_btn_w = g->px(76);
  const int submit_x = g->px(10) + dir_btn_w + g->px(6);
  move_ctrl(g->submit_plugin_btn, submit_x, lb_y, submit_btn_w, dir_btn_h);
  const int hint_x = submit_x + submit_btn_w + g->px(8);
  const int hint_w = (std::max)(0, left_w - hint_x - g->px(10));
  move_ctrl(g->drop_hint_lbl, hint_x, lb_y + g->px(4), hint_w, g->px(18));
  ShowWindow(g->drop_hint_lbl, hint_w >= g->px(80) ? SW_SHOW : SW_HIDE);

  // 右侧详情区
  const int right_pad_x = g->px(24);
  const int right_x = g->sidebar_right_x + 1 + right_pad_x;
  const int right_w = (std::max)(g->px(240), cw - right_x - right_pad_x);

  // 底部可折叠状态栏（空闲时隐藏，腾出更多空间给 README）
  int content_bottom = ch - g->px(16);
  if (g->status_visible) {
    const int status_h = g->px(38);
    const int status_y = ch - status_h - g->px(8);
    g->status_sep_rect = {g->sidebar_right_x + 1, status_y - g->px(6), cw, status_y - g->px(5)};
    move_ctrl(g->status_edit, right_x, status_y, right_w, status_h);
    content_bottom = status_y - g->px(14);
  } else {
    g->status_sep_rect = {0, 0, 0, 0};
  }

  HDC dc = GetDC(g->hwnd);
  int y = body_top + g->px(18);

  const int title_h = g->px(30);
  move_ctrl(g->title_lbl, right_x, y, right_w, title_h);
  y += title_h + g->px(4);

  if (!g->detail_badges.empty()) {
    const int badge_h = g->px(22);
    g->badges_rect = {right_x, y, right_x + right_w, y + badge_h};
    y += badge_h + g->px(10);
  } else {
    g->badges_rect = {0, 0, 0, 0};
  }

  if (!g->desc_text.empty()) {
    const int dh = (std::min)(g->px(120), measure_text_height(dc, g->font, g->desc_text, right_w));
    move_ctrl(g->desc_lbl, right_x, y, right_w, dh);
    ShowWindow(g->desc_lbl, SW_SHOW);
    y += dh + g->px(8);
  } else {
    ShowWindow(g->desc_lbl, SW_HIDE);
  }

  if (!g->meta_text.empty()) {
    const int mh = (std::min)(g->px(180), measure_text_height(dc, g->small_font, g->meta_text, right_w));
    move_ctrl(g->meta_lbl, right_x, y, right_w, mh);
    ShowWindow(g->meta_lbl, SW_SHOW);
    y += mh + g->px(8);
  } else {
    ShowWindow(g->meta_lbl, SW_HIDE);
  }

  if (!g->problems_text.empty()) {
    const int ph = (std::min)(g->px(140), measure_text_height(dc, g->small_font, g->problems_text, right_w));
    move_ctrl(g->problems_lbl, right_x, y, right_w, ph);
    ShowWindow(g->problems_lbl, SW_SHOW);
    y += ph + g->px(8);
  } else {
    ShowWindow(g->problems_lbl, SW_HIDE);
  }

  // 操作按钮行（根据可见按钮自适应排布，超出宽度自动折行）
  int ax = right_x;
  const int btn_h = g->px(30);
  const int bgap = g->px(8);
  auto place_if_visible = [&](HWND btn, int w_dip) {
    if (btn && (GetWindowLongPtrW(btn, GWL_STYLE) & WS_VISIBLE)) {
      const int bw = g->px(w_dip);
      if (ax > right_x && ax + bw > right_x + right_w) {
        ax = right_x;
        y += btn_h + g->px(6);
      }
      // 说明换行后，旧按钮位置可能已被上方文字覆盖，移动时不能复制旧像素。
      SetWindowPos(btn, NULL, ax, y, bw, btn_h,
                   SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOCOPYBITS);
      ax += bw + bgap;
    }
  };
  place_if_visible(g->btn_primary, g->mode == ViewMode::kMarket ? 132 : 104);
  place_if_visible(g->btn_update, 118);
  place_if_visible(g->btn_skin, 118);
  place_if_visible(g->btn_preview, 90);
  place_if_visible(g->btn_open_dir, 86);
  place_if_visible(g->btn_homepage, 86);
  place_if_visible(g->btn_uninstall, 66);
  y += btn_h + g->px(12);

  // 动态插件设置项（仅「已安装」模式）
  if (!g->setting_ctrls.empty()) {
    const int hdr_h = g->px(22);
    move_ctrl(g->settings_hdr, right_x, y, right_w, hdr_h);
    ShowWindow(g->settings_hdr, SW_SHOW);
    y += hdr_h + g->px(6);
    auto measure_lbl_w = [&](HWND lbl, int min_dip) {
      int w_px = g->px(min_dip);
      if (lbl) {
        const int len = GetWindowTextLengthW(lbl);
        if (len > 0) {
          std::wstring txt(static_cast<size_t>(len) + 1, L'\0');
          GetWindowTextW(lbl, txt.data(), len + 1);
          HGDIOBJ old_f = SelectObject(dc, g->font);
          SIZE sz = {};
          GetTextExtentPoint32W(dc, txt.c_str(), len, &sz);
          SelectObject(dc, old_f);
          w_px = (std::max)(w_px, static_cast<int>(sz.cx) + g->px(8));
        }
      }
      return (std::min)(w_px, (std::max)(g->px(min_dip), right_w / 2));
    };
    for (auto& sc : g->setting_ctrls) {
      if (sc.spec.type == "bool") {
        const int cb_h = g->px(24);
        move_ctrl(sc.control, right_x, y, right_w, cb_h);
        y += cb_h + g->px(4);
      } else if (sc.spec.type == "slider") {
        const int row_h = g->px(26);
        const int lbl_w = measure_lbl_w(sc.label, 112);
        const int val_w = g->px(68);
        const int tb_w = (std::max)(g->px(80), right_w - lbl_w - val_w - g->px(12));
        move_ctrl(sc.label, right_x, y + g->px(3), lbl_w, g->px(22));
        move_ctrl(sc.control, right_x + lbl_w + g->px(6), y, tb_w, row_h);
        move_ctrl(sc.value_lbl, right_x + lbl_w + g->px(6) + tb_w + g->px(6), y + g->px(3), val_w, g->px(22));
        y += row_h + g->px(4);
      } else if (sc.spec.type == "select") {
        const int row_h = g->px(26);
        const int lbl_w = measure_lbl_w(sc.label, 120);
        const int cb_w = (std::min)(g->px(240), (std::max)(g->px(100), right_w - lbl_w - g->px(8)));
        move_ctrl(sc.label, right_x, y + g->px(3), lbl_w, g->px(22));
        SetWindowPos(sc.control, NULL, right_x + right_w - cb_w, y, cb_w, g->px(180),
                     SWP_NOZORDER | SWP_NOACTIVATE);
        y += row_h + g->px(5);
      }
      if (sc.hint_lbl) {
        const std::wstring htxt = w(sc.spec.hint);
        const int hh = (std::min)(g->px(84), measure_text_height(dc, g->small_font, htxt, right_w - g->px(16)));
        move_ctrl(sc.hint_lbl, right_x + g->px(16), y, right_w - g->px(16), hh);
        y += hh + g->px(4);
      }
    }
    y += g->px(8);
  } else if (g->settings_hdr) {
    ShowWindow(g->settings_hdr, SW_HIDE);
  }

  ReleaseDC(g->hwnd, dc);

  const int readme_h = (std::max)(g->px(80), content_bottom - y);
  g->readme_frame_rect = {right_x, y, right_x + right_w, y + readme_h};
  const int pad = g->px(8);
  const int picture_h = g->picture ? (std::min)(g->px(200), readme_h / 2) : 0;
  g->picture_rect = {right_x + pad, y + pad, right_x + right_w - pad,
                     y + picture_h};
  move_ctrl(g->readme_edit, right_x + pad, y + pad + picture_h,
            (std::max)(g->px(40), right_w - pad * 2),
            (std::max)(g->px(20), readme_h - pad * 2 - picture_h));

  InvalidateRect(g->hwnd, NULL, TRUE);
}

// MARK: - 动态插件设置控件

void clear_setting_ctrls() {
  if (!g)
    return;
  for (auto& sc : g->setting_ctrls) {
    if (sc.label)
      DestroyWindow(sc.label);
    if (sc.control)
      DestroyWindow(sc.control);
    if (sc.value_lbl)
      DestroyWindow(sc.value_lbl);
    if (sc.hint_lbl)
      DestroyWindow(sc.hint_lbl);
  }
  g->setting_ctrls.clear();
  g->settings_plugin_id.clear();
  if (g->settings_hdr)
    ShowWindow(g->settings_hdr, SW_HIDE);
}

std::string format_slider_val(const np::PluginSetting& spec, double val) {
  const double step = spec.step > 0 ? spec.step : 0.0;
  double v = step > 0
                 ? (std::round((val - spec.min_value) / step) * step + spec.min_value)
                 : val;
  if (v < spec.min_value)
    v = spec.min_value;
  if (v > spec.max_value)
    v = spec.max_value;
  char buf[64] = {};
  if (step >= 1.0 && std::fabs(step - std::round(step)) < 1e-6) {
    std::snprintf(buf, sizeof(buf), "%d", static_cast<int>(std::llround(v)));
  } else {
    std::snprintf(buf, sizeof(buf), "%.1f", v);
  }
  return buf;
}

void save_single_setting(const std::string& plugin_id,
                         const std::string& key,
                         const std::string& val,
                         bool notify) {
  const auto user_root = WeaselUserDataPath();
  auto vals = np::load_plugin_settings(user_root, plugin_id);
  vals[key] = val;
  np::save_plugin_settings(user_root, plugin_id, vals);
  nova::bump_plugins_gen();
  if (notify)
    notify_server();
}

void rebuild_setting_ctrls(const np::Plugin* p) {
  if (!p || !p->usable() || p->settings.empty() || g->mode != ViewMode::kInstalled) {
    clear_setting_ctrls();
    return;
  }
  if (p->id == g->settings_plugin_id && !g->setting_ctrls.empty())
    return;
  clear_setting_ctrls();
  g->settings_plugin_id = p->id;
  const auto saved = np::load_plugin_settings(WeaselUserDataPath(), p->id);
  const size_t limit = (std::min<size_t>)(p->settings.size(), 64);
  for (size_t i = 0; i < limit; ++i) {
    const auto& spec = p->settings[i];
    auto it = saved.find(spec.key);
    const std::string cur = (it != saved.end()) ? it->second : spec.default_value;
    SettingCtrl sc;
    sc.spec = spec;
    const int cid = IDC_SETTING_BASE + static_cast<int>(i);
    if (spec.type == "bool") {
      sc.control = create_ctrl(L"BUTTON", w(spec.label).c_str(),
                               BS_AUTOCHECKBOX | WS_TABSTOP, cid);
      Button_SetCheck(sc.control, (cur == "true" || cur == "1") ? BST_CHECKED : BST_UNCHECKED);
    } else if (spec.type == "slider") {
      sc.label = create_ctrl(L"STATIC", w(spec.label).c_str(), SS_LEFT | SS_NOPREFIX);
      sc.control = create_ctrl(TRACKBAR_CLASSW, L"", TBS_HORZ | TBS_AUTOTICKS | WS_TABSTOP, cid);
      sc.slider_scale = (spec.step > 0 && spec.step < 1.0) ? 10 : 1;
      if (spec.step > 0 && spec.step < 0.1)
        sc.slider_scale = 100;
      const int rmin = static_cast<int>(std::llround(spec.min_value * sc.slider_scale));
      const int rmax = static_cast<int>(std::llround(spec.max_value * sc.slider_scale));
      double num = spec.min_value;
      try {
        num = std::stod(cur);
      } catch (...) {
        num = np::detail::parse_finite_number(spec.default_value).value_or(spec.min_value);
      }
      if (num < spec.min_value)
        num = spec.min_value;
      if (num > spec.max_value)
        num = spec.max_value;
      const int rpos = static_cast<int>(std::llround(num * sc.slider_scale));
      SendMessageW(sc.control, TBM_SETRANGE, TRUE, MAKELPARAM(rmin, rmax));
      if (spec.step > 0) {
        const int freq = (std::max)(1, static_cast<int>(std::llround(spec.step * sc.slider_scale)));
        SendMessageW(sc.control, TBM_SETTICFREQ, freq, 0);
        SendMessageW(sc.control, TBM_SETPAGESIZE, 0, freq);
      }
      SendMessageW(sc.control, TBM_SETPOS, TRUE, rpos);
      const std::string formatted = format_slider_val(spec, num);
      std::wstring vtext = w(formatted);
      if (!spec.unit.empty())
        vtext += L" " + w(spec.unit);
      sc.value_lbl = create_ctrl(L"STATIC", vtext.c_str(), SS_RIGHT | SS_NOPREFIX);
    } else if (spec.type == "select") {
      sc.label = create_ctrl(L"STATIC", w(spec.label).c_str(), SS_LEFT | SS_NOPREFIX);
      sc.control = create_ctrl(WC_COMBOBOXW, L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, cid);
      int sel = 0;
      for (size_t oi = 0; oi < spec.options.size(); ++oi) {
        SendMessageW(sc.control, CB_ADDSTRING, 0, (LPARAM)w(spec.options[oi].title).c_str());
        if (spec.options[oi].value == cur)
          sel = static_cast<int>(oi);
      }
      if (!spec.options.empty())
        SendMessageW(sc.control, CB_SETCURSEL, sel, 0);
    }
    if (!spec.hint.empty()) {
      sc.hint_lbl = create_ctrl(L"STATIC", w(spec.hint).c_str(), SS_LEFT | SS_NOPREFIX);
    }
    g->setting_ctrls.push_back(sc);
  }
}

// MARK: - 筛选、列表与右侧详情刷新

std::string current_category_filter() {
  const int sel = ComboBox_GetCurSel(g->category_combo);
  if (sel >= 0 && sel < static_cast<int>(std::size(kCategories)))
    return kCategories[sel].type;
  return "";
}

std::wstring current_query_lower() {
  const int len = GetWindowTextLengthW(g->search_edit);
  if (len <= 0)
    return L"";
  std::wstring buf(len + 1, L'\0');
  GetWindowTextW(g->search_edit, buf.data(), len + 1);
  buf.resize(wcsnlen(buf.c_str(), buf.size()));
  size_t a = 0, b = buf.size();
  while (a < b && (buf[a] == L' ' || buf[a] == L'\t'))
    ++a;
  while (b > a && (buf[b - 1] == L' ' || buf[b - 1] == L'\t'))
    --b;
  return to_lower_ascii_w(buf.substr(a, b - a));
}

bool matches_installed_filter(const np::Plugin& p,
                              const std::string& cat,
                              const std::wstring& q) {
  if (!cat.empty() && p.type != cat)
    return false;
  if (q.empty())
    return true;
  return contains_ci(p.name, q) ||
         contains_ci(p.id, q) ||
         contains_ci(p.description, q) ||
         contains_ci(installed_type_label(p.type), q) ||
         contains_ci(p.author, q);
}

bool matches_market_filter(const nm::MarketEntry& e,
                           const std::string& cat,
                           const std::wstring& q) {
  if (!cat.empty() && e.type != cat)
    return false;
  if (q.empty())
    return true;
  if (contains_ci(e.name, q) ||
      contains_ci(e.id, q) ||
      contains_ci(e.description, q) ||
      contains_ci(e.type_name(), q) ||
      contains_ci(e.author, q)) {
    return true;
  }
  for (const auto& t : e.tags) {
    if (contains_ci(t, q))
      return true;
  }
  return false;
}

const np::Plugin* selected_installed() {
  if (!g || g->mode != ViewMode::kInstalled)
    return nullptr;
  const int sel = static_cast<int>(SendMessageW(g->list_box, LB_GETCURSEL, 0, 0));
  if (sel == LB_ERR || sel < 0 || static_cast<size_t>(sel) >= g->rows.size())
    return nullptr;
  const auto& row = g->rows[static_cast<size_t>(sel)];
  if (row.kind != ListRow::Kind::kInstalled || row.index >= g->plugins.size())
    return nullptr;
  return &g->plugins[row.index];
}

const nm::MarketEntry* selected_market() {
  if (!g || g->mode != ViewMode::kMarket)
    return nullptr;
  const int sel = static_cast<int>(SendMessageW(g->list_box, LB_GETCURSEL, 0, 0));
  if (sel == LB_ERR || sel < 0 || static_cast<size_t>(sel) >= g->rows.size())
    return nullptr;
  const auto& row = g->rows[static_cast<size_t>(sel)];
  if (row.kind != ListRow::Kind::kMarket || row.index >= g->registry.plugins.size())
    return nullptr;
  return &g->registry.plugins[row.index];
}

BadgeSpec installed_status_badge(const np::Plugin& p) {
  if (!p.usable())
    return make_status_badge(g->pal, L"不可用", 4);
  if (p.type == "theme") {
    const bool active = nova_store::in_use(p, g->plugins, "");
    const bool enabled = active || nova_store::is_enabled(p);
    std::wstring status = active    ? L"正在生效"
                          : enabled ? L"已启用"
                                    : L"已停用";
    if (has_market_update(p))
      status += L" · 可更新";
    return make_status_badge(g->pal, status, active ? 1 : enabled ? 2 : 0);
  }
  if (has_market_update(p))
    return make_status_badge(g->pal, L"可更新", 3);
  // 升级时已换成内置模糊音开关的插件：保持开着（退回 1.0.6.2 时继续生效），这个版本不加载。
  if (p.type == "algebra" && nova::fuzzy_superseded(p.id))
    return make_status_badge(g->pal, L"已内置", 0);
  if (nova_store::in_use(p, g->plugins, ""))
    return make_status_badge(g->pal, L"使用中", 1);
  if (nova_store::is_enabled(p))
    return make_status_badge(g->pal, L"已启用", 2);
  return make_status_badge(g->pal, L"已停用", 0);
}

std::optional<BadgeSpec> market_status_badge(const nm::MarketEntry& e) {
  const np::Plugin* inst = find_installed_plugin(e.id);
  if (!inst)
    return std::nullopt;
  if (e.type == "theme" && inst->type == "theme")
    return installed_status_badge(*inst);
  if (!e.version.empty() &&
      (inst->version.empty() ? !inst->builtin : nm::version_less(inst->version, e.version))) {
    return make_status_badge(g->pal, L"可更新", 3);
  }
  if (nova_store::in_use(*inst, g->plugins, ""))
    return make_status_badge(g->pal, L"使用中", 1);
  return make_status_badge(g->pal, L"已安装", 1);
}

void update_tab_labels() {
  if (!g)
    return;
  int upd_count = 0;
  for (const auto& p : g->plugins) {
    if (!p.builtin && has_market_update(p))
      ++upd_count;
  }
  std::wstring inst_lbl = L"已安装 (" + std::to_wstring(g->plugins.size()) + L")";
  std::wstring mkt_lbl = L"插件市场";
  if (!g->registry.plugins.empty()) {
    mkt_lbl += L" (" + std::to_wstring(g->registry.plugins.size()) + L")";
  } else if (upd_count > 0) {
    mkt_lbl += L" (" + std::to_wstring(upd_count) + L" 可更新)";
  }
  if (g->mode_installed_btn) {
    SetWindowTextW(g->mode_installed_btn, inst_lbl.c_str());
    InvalidateRect(g->mode_installed_btn, NULL, FALSE);
  }
  if (g->mode_market_btn) {
    SetWindowTextW(g->mode_market_btn, mkt_lbl.c_str());
    InvalidateRect(g->mode_market_btn, NULL, FALSE);
  }
}

void update_details() {
  if (!g)
    return;

  g->detail_badges.clear();
  ShowWindow(g->btn_skin, SW_HIDE);
  ShowWindow(g->btn_preview, SW_HIDE);
  g->picture.clear();

  if (g->mode == ViewMode::kInstalled) {
    const np::Plugin* p = selected_installed();
    if (!p) {
      clear_setting_ctrls();
      SetWindowTextW(g->title_lbl, L"已安装插件");
      g->desc_text = L"在左侧选择一个已安装插件查看详情、开关与插件设置；也可切换到「插件市场」在线一键安装新插件。";
      g->meta_text.clear();
      g->problems_text.clear();
      SetWindowTextW(g->desc_lbl, g->desc_text.c_str());
      SetWindowTextW(g->meta_lbl, L"");
      SetWindowTextW(g->problems_lbl, L"");

      SetWindowTextW(g->btn_primary, L"启用插件");
      ShowWindow(g->btn_primary, SW_SHOW);
      EnableWindow(g->btn_primary, FALSE);
      ShowWindow(g->btn_update, SW_HIDE);
      ShowWindow(g->btn_open_dir, SW_SHOW);
      EnableWindow(g->btn_open_dir, FALSE);
      ShowWindow(g->btn_homepage, SW_SHOW);
      EnableWindow(g->btn_homepage, FALSE);
      ShowWindow(g->btn_uninstall, SW_SHOW);
      EnableWindow(g->btn_uninstall, FALSE);
      SetWindowTextW(g->readme_edit, L"请在左侧列表选择一个插件。");
      layout();
      return;
    }

    const nm::MarketEntry* me = find_market_entry(p->id);
    SetWindowTextW(g->title_lbl, w(p->name).c_str());
    if (p->type == "theme")
      g->detail_badges.push_back(installed_status_badge(*p));
    g->detail_badges.push_back(
        make_status_badge(g->pal, w(installed_type_label(p->type)), 0));
    if (!p->version.empty()) {
      g->detail_badges.push_back(
          make_status_badge(g->pal, L"v" + w(p->version), 0));
    }
    if (p->builtin) {
      g->detail_badges.push_back(make_status_badge(g->pal, L"核心内置", 0));
    } else if (p->overrides) {
      g->detail_badges.push_back(make_status_badge(g->pal, L"覆盖内置", 1));
    } else {
      g->detail_badges.push_back(make_status_badge(g->pal, L"用户安装", 1));
    }
    if (p->type != "theme")
      g->detail_badges.push_back(installed_status_badge(*p));

    g->desc_text = w(p->description);
    SetWindowTextW(g->desc_lbl, g->desc_text.c_str());

    std::wstring meta = L"作者：" + (p->author.empty() ? L"未知" : w(p->author)) +
                        L"  ·  许可：" + (p->license.empty() ? L"未注明" : w(p->license)) +
                        L"  ·  ID：" + w(p->id);
    if (!p->source.empty())
      meta += L"  ·  来源：" + w(p->source);
    if (p->usable() && p->has_static_skin) {
      meta += L"\n图片仅在 x64 Direct2D 候选窗显示，32 位应用和 GDI 使用基础样式。";
      const auto state = skin_component::inspect(nova_theme::renderer_path());
      if (state == skin_component::State::Installed) {
        meta += L"\n静态皮肤组件已安装。";
      } else if (state == skin_component::State::Available) {
        meta += L"\n未安装静态皮肤组件，当前仅使用基础样式。";
        ShowWindow(g->btn_skin, SW_SHOW);
        EnableWindow(g->btn_skin, !g->busy_task);
      } else if (state == skin_component::State::Unavailable) {
        meta +=
            L"\n此处无法补装组件。可继续用基础样式，或在 Nova "
            L"安装包中选装静态皮肤组件。";
      }
    }
    if (p->type == "model") {
      meta += L"\n体积：" + format_size(p->model_size_bytes);
      if (!p->model_eval.empty())
        meta += L"  ·  评测：" + w(p->model_eval);
    }
    const bool in_use = p->usable() && nova_store::in_use(*p, g->plugins, "");
    if (p->type == "theme" && p->usable())
      meta += in_use ? L"\n正在生效。停用后将恢复默认选择。"
                     : L"\n启用后可在「Nova 星语 设置 → 外观」中预览和应用。";
    else if (in_use)
      meta += L"\n当前正在使用该方案，如需停用请先在「Nova 星语 设置 → 输入方式」中切换到其他方案。";
    const bool superseded = p->type == "algebra" && nova::fuzzy_superseded(p->id);
    if (superseded)
      meta += L"\n这个版本已内置模糊音，这些规则已换成「Nova 星语 设置 → 选项 → 模糊音」里的开关，在那里开关。"
              L"插件留着不再起作用，退回旧版本时继续生效；不需要可以删除。";
    g->meta_text = meta;
    SetWindowTextW(g->meta_lbl, g->meta_text.c_str());

    g->problems_text = w(np::join(p->problems, "\n"));
    SetWindowTextW(g->problems_lbl, g->problems_text.c_str());

    ShowWindow(g->btn_primary, SW_SHOW);
    if (!p->usable()) {
      SetWindowTextW(g->btn_primary, L"不可用");
      EnableWindow(g->btn_primary, FALSE);
    } else if (in_use && p->type != "theme") {
      SetWindowTextW(g->btn_primary, L"使用中");
      EnableWindow(g->btn_primary, FALSE);
    } else if (superseded) {
      SetWindowTextW(g->btn_primary, L"已内置");
      EnableWindow(g->btn_primary, FALSE);
    } else if (nova_store::is_enabled(*p)) {
      SetWindowTextW(g->btn_primary, L"停用插件");
      EnableWindow(g->btn_primary, !g->busy_task ? TRUE : FALSE);
    } else {
      SetWindowTextW(g->btn_primary, L"启用插件");
      EnableWindow(g->btn_primary, !g->busy_task ? TRUE : FALSE);
    }
    InvalidateRect(g->btn_primary, NULL, FALSE);

    if (me && has_market_update(*p)) {
      const bool ver_incompatible =
          !me->min_nova_version.empty() && nm::version_less(np::kNovaVersion, me->min_nova_version);
      if (ver_incompatible) {
        SetWindowTextW(g->btn_update, (L"需 Nova " + w(me->min_nova_version)).c_str());
        EnableWindow(g->btn_update, FALSE);
      } else {
        SetWindowTextW(g->btn_update, (L"更新到 v" + w(me->version)).c_str());
        EnableWindow(g->btn_update, !g->busy_task ? TRUE : FALSE);
      }
      ShowWindow(g->btn_update, SW_SHOW);
    } else {
      ShowWindow(g->btn_update, SW_HIDE);
    }

    ShowWindow(g->btn_open_dir, SW_SHOW);
    EnableWindow(g->btn_open_dir, !p->dir.empty() ? TRUE : FALSE);

    const std::string hp = !p->homepage.empty() ? p->homepage : (me ? me->homepage : "");
    ShowWindow(g->btn_homepage, SW_SHOW);
    EnableWindow(g->btn_homepage, is_http_url(hp) ? TRUE : FALSE);

    if (!p->builtin) {
      ShowWindow(g->btn_uninstall, SW_SHOW);
      EnableWindow(g->btn_uninstall, !g->busy_task ? TRUE : FALSE);
    } else {
      ShowWindow(g->btn_uninstall, SW_HIDE);
    }

    rebuild_setting_ctrls(p);

    std::string rdoc = !p->readme.empty() ? p->readme : (me ? me->readme : "");
    if (p->type == "theme") {
      auto png = nova_store::read_theme_preview(*p);
      rdoc = nova_plugins_app::theme_readme(rdoc, g->picture.load(png));
    }
    if (rdoc.empty()) {
      SetWindowTextW(g->readme_edit, L"该插件未提供说明文档（README.md）。");
    } else {
      SetWindowTextW(g->readme_edit, normalize_crlf(rdoc).c_str());
    }
    layout();
    return;
  }

  // 「插件市场」模式
  clear_setting_ctrls();
  const nm::MarketEntry* e = selected_market();
  if (!e) {
    SetWindowTextW(g->title_lbl, L"Nova 插件市场");
    if (g->fetching_market) {
      g->desc_text = L"正在连接插件市场同步最新插件列表，请稍候…";
    } else if (!g->market_loaded) {
      g->desc_text = L"尚未加载市场索引，请点击右上角「刷新市场」或检查「源设置…」。";
    } else {
      g->desc_text = L"没有匹配的插件，请尝试调整分类或搜索关键词。";
    }
    g->meta_text.clear();
    g->problems_text.clear();
    SetWindowTextW(g->desc_lbl, g->desc_text.c_str());
    SetWindowTextW(g->meta_lbl, L"");
    SetWindowTextW(g->problems_lbl, L"");

    SetWindowTextW(g->btn_primary, L"一键安装");
    ShowWindow(g->btn_primary, SW_SHOW);
    EnableWindow(g->btn_primary, FALSE);
    InvalidateRect(g->btn_primary, NULL, FALSE);
    ShowWindow(g->btn_update, SW_HIDE);
    ShowWindow(g->btn_open_dir, SW_HIDE);
    ShowWindow(g->btn_homepage, SW_SHOW);
    EnableWindow(g->btn_homepage, FALSE);
    ShowWindow(g->btn_uninstall, SW_HIDE);
    SetWindowTextW(g->readme_edit, L"在左侧选择一个市场插件以查看详细介绍与安装信息。");
    layout();
    return;
  }

  const np::Plugin* inst = find_installed_plugin(e->id);
  SetWindowTextW(g->title_lbl, w(e->name).c_str());
  if (e->type == "theme") {
    if (auto b = market_status_badge(*e))
      g->detail_badges.push_back(*b);
  }
  g->detail_badges.push_back(make_status_badge(g->pal, w(e->type_name()), 0));
  if (!e->version.empty())
    g->detail_badges.push_back(make_status_badge(g->pal, L"v" + w(e->version), 0));
  if (e->size > 0)
    g->detail_badges.push_back(make_status_badge(g->pal, format_size(e->size), 0));
  if (e->type != "theme") {
    if (auto b = market_status_badge(*e))
      g->detail_badges.push_back(*b);
  }

  g->desc_text = w(e->description);
  SetWindowTextW(g->desc_lbl, g->desc_text.c_str());

  std::wstring meta = L"作者：" + (e->author.empty() ? L"未知" : w(e->author)) +
                      L"  ·  许可：" + (e->license.empty() ? L"未注明" : w(e->license)) +
                      L"  ·  ID：" + w(e->id);
  if (!e->min_nova_version.empty())
    meta += L"  ·  最低要求：Nova " + w(e->min_nova_version);
  if (inst && !inst->version.empty())
    meta += L"  ·  本地已装：v" + w(inst->version);
  g->meta_text = meta;
  SetWindowTextW(g->meta_lbl, g->meta_text.c_str());

  g->problems_text.clear();
  SetWindowTextW(g->problems_lbl, L"");

  ShowWindow(g->btn_primary, SW_SHOW);
  const bool incompatible =
      !e->min_nova_version.empty() && nm::version_less(np::kNovaVersion, e->min_nova_version);
  if (incompatible) {
    SetWindowTextW(g->btn_primary, (L"需 Nova " + w(e->min_nova_version)).c_str());
    EnableWindow(g->btn_primary, FALSE);
  } else if (inst) {
    const bool can_update =
        !e->version.empty() && (inst->version.empty() ? !inst->builtin : nm::version_less(inst->version, e->version));
    if (can_update) {
      SetWindowTextW(g->btn_primary, (L"更新到 v" + w(e->version)).c_str());
      EnableWindow(g->btn_primary, !g->busy_task ? TRUE : FALSE);
    } else {
      SetWindowTextW(g->btn_primary, L"已安装 · 查看设置");
      EnableWindow(g->btn_primary, TRUE);
    }
  } else {
    SetWindowTextW(g->btn_primary, L"一键安装");
    EnableWindow(g->btn_primary, !g->busy_task ? TRUE : FALSE);
  }
  InvalidateRect(g->btn_primary, NULL, FALSE);

  ShowWindow(g->btn_update, SW_HIDE);
  ShowWindow(g->btn_open_dir, SW_HIDE);
  ShowWindow(g->btn_uninstall, SW_HIDE);
  ShowWindow(g->btn_homepage, SW_SHOW);
  EnableWindow(g->btn_homepage, is_http_url(e->homepage) ? TRUE : FALSE);

  std::string rdoc = e->readme.empty() ? e->description : e->readme;
  if (e->type == "theme") {
    auto& preview = g->market_preview;
    if (!preview.id.empty() && preview.id == e->id &&
        preview.sha256 == e->sha256) {
      if (!preview.readme.empty())
        rdoc = preview.readme;
      rdoc = nova_plugins_app::theme_readme(rdoc, g->picture.load(preview.png));
    } else {
      ShowWindow(g->btn_preview, SW_SHOW);
      EnableWindow(g->btn_preview, !g->busy_task);
      rdoc = u8"点击「下载预览」可查看包内效果图，不会安装主题。\n\n" +
             nova_plugins_app::theme_readme(rdoc, true);
    }
  }
  SetWindowTextW(g->readme_edit, normalize_crlf(rdoc).c_str());
  layout();
}

void populate_list(const std::string& preferred_id = "") {
  if (!g || !g->list_box)
    return;

  std::string keep_id = preferred_id;
  if (keep_id.empty()) {
    if (g->mode == ViewMode::kInstalled) {
      if (const np::Plugin* p = selected_installed())
        keep_id = p->id;
    } else {
      if (const nm::MarketEntry* e = selected_market())
        keep_id = e->id;
    }
  }

  update_tab_labels();

  const std::string cat = current_category_filter();
  const std::wstring q = current_query_lower();

  g->rows.clear();
  g->hover_row = -1;

  auto is_known_type = [](const std::string& t) {
    for (size_t c = 1; c < std::size(kCategories); ++c) {
      if (t == kCategories[c].type)
        return true;
    }
    return false;
  };

  if (g->mode == ViewMode::kInstalled) {
    std::vector<size_t> matched;
    for (size_t i = 0; i < g->plugins.size(); ++i) {
      if (matches_installed_filter(g->plugins[i], cat, q))
        matched.push_back(i);
    }
    if (!cat.empty()) {
      for (size_t idx : matched)
        g->rows.push_back({ListRow::Kind::kInstalled, idx, L"", 0});
    } else {
      for (size_t c = 1; c < std::size(kCategories); ++c) {
        std::vector<size_t> grp;
        for (size_t idx : matched) {
          if (g->plugins[idx].type == kCategories[c].type)
            grp.push_back(idx);
        }
        if (!grp.empty()) {
          g->rows.push_back({ListRow::Kind::kHeader, 0, kCategories[c].label,
                             static_cast<int>(grp.size())});
          for (size_t idx : grp)
            g->rows.push_back({ListRow::Kind::kInstalled, idx, L"", 0});
        }
      }
      std::vector<size_t> others;
      for (size_t idx : matched) {
        if (!is_known_type(g->plugins[idx].type))
          others.push_back(idx);
      }
      if (!others.empty()) {
        g->rows.push_back({ListRow::Kind::kHeader, 0, L"其他",
                           static_cast<int>(others.size())});
        for (size_t idx : others)
          g->rows.push_back({ListRow::Kind::kInstalled, idx, L"", 0});
      }
    }
  } else {
    std::vector<size_t> matched;
    for (size_t i = 0; i < g->registry.plugins.size(); ++i) {
      if (matches_market_filter(g->registry.plugins[i], cat, q))
        matched.push_back(i);
    }
    if (!cat.empty()) {
      for (size_t idx : matched)
        g->rows.push_back({ListRow::Kind::kMarket, idx, L"", 0});
    } else {
      for (size_t c = 1; c < std::size(kCategories); ++c) {
        std::vector<size_t> grp;
        for (size_t idx : matched) {
          if (g->registry.plugins[idx].type == kCategories[c].type)
            grp.push_back(idx);
        }
        if (!grp.empty()) {
          g->rows.push_back({ListRow::Kind::kHeader, 0, kCategories[c].label,
                             static_cast<int>(grp.size())});
          for (size_t idx : grp)
            g->rows.push_back({ListRow::Kind::kMarket, idx, L"", 0});
        }
      }
      std::vector<size_t> others;
      for (size_t idx : matched) {
        if (!is_known_type(g->registry.plugins[idx].type))
          others.push_back(idx);
      }
      if (!others.empty()) {
        g->rows.push_back({ListRow::Kind::kHeader, 0, L"其他",
                           static_cast<int>(others.size())});
        for (size_t idx : others)
          g->rows.push_back({ListRow::Kind::kMarket, idx, L"", 0});
      }
    }
  }

  SendMessageW(g->list_box, WM_SETREDRAW, FALSE, 0);
  SendMessageW(g->list_box, LB_RESETCONTENT, 0, 0);

  int select_row = -1;
  int first_item_row = -1;
  for (size_t r = 0; r < g->rows.size(); ++r) {
    const int added = static_cast<int>(
        SendMessageW(g->list_box, LB_ADDSTRING, 0, static_cast<LPARAM>(r)));
    if (added < 0)
      continue;
    const auto& row = g->rows[r];
    if (row.kind != ListRow::Kind::kHeader) {
      if (first_item_row < 0)
        first_item_row = added;
      const std::string& row_id = (row.kind == ListRow::Kind::kInstalled)
                                      ? g->plugins[row.index].id
                                      : g->registry.plugins[row.index].id;
      if (!keep_id.empty() && row_id == keep_id && select_row < 0)
        select_row = added;
    }
  }

  if (select_row < 0)
    select_row = first_item_row;
  g->last_selected_row = select_row;
  if (select_row >= 0)
    SendMessageW(g->list_box, LB_SETCURSEL, select_row, 0);

  SendMessageW(g->list_box, WM_SETREDRAW, TRUE, 0);
  InvalidateRect(g->list_box, NULL, TRUE);
  update_details();
}

void refresh_installed_data(const std::string& preferred_id = "") {
  g->last_plugins_gen = nova::plugins_gen();
  g->plugins = nova_store::scan();
  populate_list(preferred_id);
  sync_toolbar_busy_state();
}

void switch_mode(ViewMode target, const std::string& preferred_id = "") {
  g->mode = target;
  if (g->mode_installed_btn)
    InvalidateRect(g->mode_installed_btn, NULL, FALSE);
  if (g->mode_market_btn)
    InvalidateRect(g->mode_market_btn, NULL, FALSE);
  populate_list(preferred_id);
}

// MARK: - 异步市场拉取、下载安装与本地包导入

void start_fetch_registry() {
  if (!g || g->fetching_market)
    return;
  g->fetching_market = true;
  sync_toolbar_busy_state();
  set_status(L"正在从插件市场同步索引…", false);
  if (g->mode == ViewMode::kMarket && !g->market_loaded)
    update_details();

  if (g->fetch_worker.joinable())
    g->fetch_worker.join();
  HWND hwnd = g->hwnd;
  g->fetch_worker = std::thread([hwnd] {
    auto* outcome = new nm::FetchRegistryOutcome(nm::FetchRegistry());
    if (!PostMessageW(hwnd, WM_NOVA_MARKET_FETCHED, 0, reinterpret_cast<LPARAM>(outcome)))
      delete outcome;
  });
}

void finish_fetch_registry(nm::FetchRegistryOutcome* raw) {
  std::unique_ptr<nm::FetchRegistryOutcome> r(raw);
  if (g->fetch_worker.joinable())
    g->fetch_worker.join();
  g->fetching_market = false;
  sync_toolbar_busy_state();

  if (!r->ok) {
    set_status(r->error, true);
    update_details();
    return;
  }

  g->registry = std::move(r->registry);
  g->succeeded_base = r->succeeded_base;
  g->market_loaded = true;

  std::wstring msg = L"已同步插件市场（共 " + std::to_wstring(g->registry.plugins.size()) + L" 款插件";
  if (!g->registry.updated_at.empty())
    msg += L"，更新于 " + w(g->registry.updated_at);
  msg += L"）。";
  if (!g->busy_task)
    set_status(msg, false);

  populate_list();
  sync_toolbar_busy_state();
}

bool confirm_model_risk(const std::string& name,
                        const std::string& author,
                        const std::string& license,
                        int64_t size_bytes) {
  const std::wstring text =
      L"这个语言模型将由输入法引擎直接加载运行，请确认它来自你信任的来源。\n\n"
      L"· 来源不明的模型文件可能存在安全风险。\n"
      L"· 模型体积越大，占用内存越多，推理耗时也可能增加。\n"
      L"· 安装后默认处于停用状态，可在「已安装」页面随时启用或停用。\n\n"
      L"名称：" + (name.empty() ? L"未命名" : w(name)) +
      L"　作者：" + (author.empty() ? L"未知" : w(author)) +
      L"　许可：" + (license.empty() ? L"未注明" : w(license)) +
      L"　大小：" + format_size(size_bytes) +
      L"\n\n是否继续下载/导入该模型插件？";
  return MessageBoxW(g->hwnd, text.c_str(), L"确认语言模型插件",
                     MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) == IDYES;
}

enum class MarketAction { Install, BatchUpdate, Preview };

void start_market_task(const nm::MarketEntry& entry, MarketAction action) {
  if (!g)
    return;
  if (g->busy_task) {
    set_status(L"当前有安装或导入任务正在进行，请稍候。", true);
    return;
  }
  if (action == MarketAction::Install && entry.type == "model") {
    if (!confirm_model_risk(entry.name, entry.author, entry.license, entry.size))
      return;
  }

  g->busy_task = true;
  sync_toolbar_busy_state();
  update_details();
  if (g->batch_total > 0) {
    set_status(L"正在全部更新 (" + std::to_wstring(g->batch_done + 1) + L"/" +
                   std::to_wstring(g->batch_total) + L")：「" + w(entry.name) +
                   L"」…",
               false);
  } else {
    set_status(L"准备下载「" + w(entry.name) + L"」…", false);
  }

  if (g->task_worker.joinable())
    g->task_worker.join();
  HWND hwnd = g->hwnd;
  const nm::MarketEntry copy = entry;
  const std::string base = g->succeeded_base;
  g->task_worker = std::thread([hwnd, copy, base, action] {
    auto progress = [hwnd](uint64_t, uint64_t, const std::wstring& txt) {
      auto* heap_txt = new std::wstring(txt);
      if (!PostMessageW(hwnd, WM_NOVA_TASK_PROGRESS, 0,
                        reinterpret_cast<LPARAM>(heap_txt)))
        delete heap_txt;
    };
    if (action == MarketAction::Preview) {
      auto* preview =
          new nm::ThemePreview(nm::DownloadThemePreview(copy, base, progress));
      if (!PostMessageW(hwnd, WM_NOVA_MARKET_PREVIEW, 0,
                        reinterpret_cast<LPARAM>(preview)))
        delete preview;
      return;
    }
    auto* outcome =
        new nm::InstallOutcome(nm::DownloadAndInstall(copy, base, progress));
    if (!PostMessageW(hwnd, WM_NOVA_MARKET_INSTALLED, 0, reinterpret_cast<LPARAM>(outcome)))
      delete outcome;
  });
}

void start_market_install(const nm::MarketEntry& entry) {
  start_market_task(entry, MarketAction::Install);
}

void finish_market_preview(nm::ThemePreview* raw) {
  std::unique_ptr<nm::ThemePreview> result(raw);
  if (g->task_worker.joinable())
    g->task_worker.join();
  g->busy_task = false;
  sync_toolbar_busy_state();
  if (!result->error.empty()) {
    set_status(result->error, true);
  } else {
    // 用户可能已切换条目或刷新索引。只保留最近一包，显示时匹配 ID 和包摘要。
    g->market_preview = std::move(*result);
    set_status(g->market_preview.png.empty() ? L"主题未附可用效果图，未安装。"
                                             : L"已下载主题预览，未安装。",
               false);
  }
  update_details();
}

void start_update_all() {
  if (!g || g->busy_task || g->fetching_market)
    return;
  auto list = collect_updatable_entries();
  if (list.empty())
    return;
  g->batch_queue = std::move(list);
  g->batch_total = g->batch_queue.size();
  g->batch_has_skin = false;
  g->batch_has_font = false;
  g->batch_done = 0;
  g->batch_ok = 0;
  g->batch_failures.clear();
  const nm::MarketEntry next = g->batch_queue.front();
  g->batch_queue.erase(g->batch_queue.begin());
  start_market_task(next, MarketAction::BatchUpdate);
}

void offer_skin_component() {
  if (g->busy_task)
    return;
  const auto state = skin_component::inspect(nova_theme::renderer_path());
  if (state == skin_component::State::Installed)
    return;
  g->busy_task = true;
  if (state == skin_component::State::Unavailable) {
    MessageBoxW(g->hwnd,
                L"当前安装目录无法补装静态皮肤组件，主题仍可使用基础样式。\n"
                L"如需显示图片，请使用带该组件的 Nova 安装包并勾选安装。",
                L"Nova 静态皮肤", MB_OK | MB_ICONINFORMATION);
  } else if (MessageBoxW(g->hwnd,
                         L"此主题需要静态皮肤组件才能显示图片。现在从本机 Nova "
                         L"安装目录补装吗？\n\n"
                         L"无需联网，Windows "
                         L"可能会请求管理员权限。选择「否」可继续用基础样式，"
                         L"稍后可在「已安装」的主题详情中补装。",
                         L"Nova 静态皮肤",
                         MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) == IDYES) {
    if (skin_component::install(g->hwnd)) {
      nova_theme::notify_change(g->hwnd);
      notify_server();
    } else {
      MessageBoxW(g->hwnd,
                  L"未完成补装，主题仍可使用基础样式。可在主题详情中重试。",
                  L"Nova 静态皮肤", MB_OK | MB_ICONINFORMATION);
    }
  }
  g->busy_task = false;
  update_details();
}

void finish_market_install(nm::InstallOutcome* raw) {
  std::unique_ptr<nm::InstallOutcome> r(raw);
  if (g->task_worker.joinable())
    g->task_worker.join();
  g->busy_task = false;

  if (g->batch_total > 0) {
    ++g->batch_done;
    if (r->ok) {
      ++g->batch_ok;
      g->batch_has_font |= r->plugin.type == "font";
      g->batch_has_skin |= r->plugin.usable() && r->plugin.has_static_skin;
    } else {
      g->batch_failures.push_back(r->message);
    }
    if (!g->batch_queue.empty()) {
      const nm::MarketEntry next = g->batch_queue.front();
      g->batch_queue.erase(g->batch_queue.begin());
      start_market_task(next, MarketAction::BatchUpdate);
      return;
    }
    const size_t ok_cnt = g->batch_ok;
    const size_t fail_cnt = g->batch_failures.size();
    g->batch_total = 0;
    g->batch_done = 0;
    g->batch_ok = 0;
    g->batch_failures.clear();
    refresh_installed_data();
    if (g->batch_has_font)
      notify_server();
    if (fail_cnt == 0) {
      set_status(L"全部更新完成：已更新 " + std::to_wstring(ok_cnt) +
                     L" 个插件。",
                 false);
    } else {
      set_status(L"批量更新完成：成功 " + std::to_wstring(ok_cnt) +
                     L" 个，失败 " + std::to_wstring(fail_cnt) + L" 个。",
                 true);
    }
    if (g->batch_has_skin)
      offer_skin_component();
    return;
  }

  sync_toolbar_busy_state();
  set_status(r->message, !r->ok);
  if (!r->ok) {
    update_details();
    return;
  }
  const std::string keep = (g->mode == ViewMode::kInstalled) ? r->installed_id : "";
  refresh_installed_data(keep);
  if (r->plugin.type == "font")
    notify_server();
  if (r->plugin.usable() && r->plugin.has_static_skin)
    offer_skin_component();
}

INT_PTR CALLBACK theme_import_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  if (msg == WM_INITDIALOG) {
    auto& req = *reinterpret_cast<LocalConfirm*>(lp);
    SetWindowLongPtrW(hwnd, DWLP_USER, lp);
    auto& preview = req.preview;
    std::wstring summary = L"「" + w(preview.name) + L"」  ·  " + w(preview.id);
    if (const auto* old = find_installed_plugin(preview.id);
        old && !old->builtin)
      summary += L"\n导入时会替换已安装的同 ID 主题。";
    else if (!preview.author.empty())
      summary += L"\n" + w(preview.author);
    SetDlgItemTextW(hwnd, IDC_THEME_SUMMARY, summary.c_str());
    const auto doc = nova_plugins_app::theme_readme(
        preview.readme, req.picture.load(preview.preview_png));
    SetDlgItemTextW(
        hwnd, IDC_THEME_README,
        doc.empty() ? L"该主题未提供说明文档。" : normalize_crlf(doc).c_str());
    return TRUE;
  }
  if (msg == WM_DRAWITEM && wp == IDC_THEME_PICTURE) {
    const auto* req =
        reinterpret_cast<LocalConfirm*>(GetWindowLongPtrW(hwnd, DWLP_USER));
    auto& item = *reinterpret_cast<DRAWITEMSTRUCT*>(lp);
    FillRect(item.hDC, &item.rcItem, GetSysColorBrush(COLOR_WINDOW));
    if (req && req->picture) {
      req->picture.draw(item.hDC, item.rcItem);
    } else {
      DrawTextW(item.hDC, L"该主题未附可用的预览图。", -1, &item.rcItem,
                DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }
    return TRUE;
  }
  if (msg == WM_COMMAND && (LOWORD(wp) == IDOK || LOWORD(wp) == IDCANCEL)) {
    EndDialog(hwnd, LOWORD(wp));
    return TRUE;
  }
  return FALSE;
}

void run_local_import_worker(const std::wstring& path,
                             const std::string& manifest_sha256) {
  if (g->task_worker.joinable())
    g->task_worker.join();
  HWND hwnd = g->hwnd;
  g->task_worker = std::thread([hwnd, path, manifest_sha256] {
    auto* outcome = new nova_store::ImportOutcome(
        nova_store::import_plugin(fs::path(path), manifest_sha256));
    if (!PostMessageW(hwnd, WM_NOVA_LOCAL_IMPORTED, 0, reinterpret_cast<LPARAM>(outcome)))
      delete outcome;
  });
}

void start_local_import(const std::wstring& path) {
  if (!g || path.empty())
    return;
  if (g->busy_task) {
    set_status(L"当前有下载或导入任务正在进行，请稍候。", true);
    return;
  }
  g->busy_task = true;
  sync_toolbar_busy_state();
  update_details();
  set_status(L"正在校验本地插件包…", false);

  if (g->task_worker.joinable())
    g->task_worker.join();
  HWND hwnd = g->hwnd;
  g->task_worker = std::thread([hwnd, path] {
    auto preview = nova_store::inspect_plugin(fs::path(path));
    if (preview.is_model || preview.is_theme) {
      auto* req = new LocalConfirm{path, std::move(preview)};
      if (!PostMessageW(hwnd, WM_NOVA_LOCAL_CONFIRM, 0,
                        reinterpret_cast<LPARAM>(req)))
        delete req;
      return;
    }
    auto* outcome = new nova_store::ImportOutcome();
    if (!preview.is_raw_dict && preview.manifest_sha256.empty()) {
      outcome->message =
          L"无法预检插件清单，请检查文件或解压后选择 manifest.yaml。";
    } else {
      *outcome =
          nova_store::import_plugin(fs::path(path), preview.manifest_sha256);
    }
    if (!PostMessageW(hwnd, WM_NOVA_LOCAL_IMPORTED, 0, reinterpret_cast<LPARAM>(outcome)))
      delete outcome;
  });
}

void handle_local_confirm(LocalConfirm* raw) {
  std::unique_ptr<LocalConfirm> req(raw);
  if (g->task_worker.joinable())
    g->task_worker.join();

  const auto& p = req->preview;
  const auto result =
      p.is_theme
          ? DialogBoxParamW(
                GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDD_THEME_IMPORT),
                g->hwnd, theme_import_proc, reinterpret_cast<LPARAM>(req.get()))
          : (confirm_model_risk(p.name, p.author, p.license, p.model_size_bytes)
                 ? IDOK
                 : IDCANCEL);
  if (result != IDOK) {
    g->busy_task = false;
    sync_toolbar_busy_state();
    update_details();
    set_status(result == -1 ? L"无法打开预览，未导入主题。" : L"已取消导入。",
               result == -1);
    return;
  }
  set_status(L"正在校验并导入插件…", false);
  run_local_import_worker(req->path, p.manifest_sha256);
}

void finish_local_import(nova_store::ImportOutcome* raw) {
  std::unique_ptr<nova_store::ImportOutcome> r(raw);
  if (g->task_worker.joinable())
    g->task_worker.join();
  g->busy_task = false;
  sync_toolbar_busy_state();

  std::wstring msg = r->message;
  if (r->ok && r->plugin.type == "aux" && u8tow(r->plugin.id) == nova::aux() &&
      u8tow(r->plugin.id) != nova::kNativeAux) {
    msg += L"\n当前正在使用该辅助码，请在「Nova 星语 设置 → 高级 → 重新加载设置」更新词库。";
  }
  set_status(msg, !r->ok);
  if (!r->ok) {
    update_details();
    return;
  }
  // 确保过滤条件不会把刚导入的插件筛掉
  ComboBox_SetCurSel(g->category_combo, 0);
  SetWindowTextW(g->search_edit, L"");
  g->last_plugins_gen = nova::plugins_gen();
  g->plugins = nova_store::scan();
  notify_server();
  switch_mode(ViewMode::kInstalled, r->plugin.id);
  if (r->plugin.usable() && r->plugin.has_static_skin)
    offer_skin_component();
}

void choose_local_file() {
  wchar_t file[MAX_PATH * 4] = {};
  OPENFILENAMEW ofn = {sizeof(ofn)};
  ofn.hwndOwner = g->hwnd;
  ofn.lpstrFilter =
      L"Nova 插件包与词库（*.novaplugin;*.zip;*.scel;*.dict.yaml;*.tsv;*.txt;manifest.yaml）\0"
      L"*.novaplugin;*.zip;*.scel;*.dict.yaml;*.yaml;*.tsv;*.txt;manifest.yaml\0所有文件（*.*）\0*.*\0";
  ofn.lpstrFile = file;
  ofn.nMaxFile = static_cast<DWORD>(std::size(file));
  ofn.lpstrTitle = L"导入本地插件包或词库";
  ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_EXPLORER;
  if (GetOpenFileNameW(&ofn))
    start_local_import(file);
}

// MARK: - 已安装插件开关与卸载动作

void toggle_selected_installed() {
  const np::Plugin* sel = selected_installed();
  if (!sel || !sel->usable() || g->busy_task)
    return;
  const np::Plugin p = *sel;
  if (p.type == "algebra" && nova::fuzzy_superseded(p.id))
    return;
  if (p.type != "theme" && nova_store::in_use(p, g->plugins, "")) {
    set_status(L"「" + w(p.name) + L"」当前正在使用，请先在设置页切换其他方案后再停用。", true);
    return;
  }
  const bool next_on = !nova_store::is_enabled(p);
  if (!nova_store::set_enabled(p, next_on, g->plugins)) {
    set_status(L"切换插件状态失败。", true);
    return;
  }
  g->last_plugins_gen = nova::plugins_gen();
  notify_server();
  populate_list(p.id);

  if (p.type == "model") {
    set_status(next_on ? (L"已启用语言模型「" + w(p.name) + L"」，立即生效。")
                       : (L"已停用语言模型「" + w(p.name) + L"」，已切回默认模型。"),
               false);
  } else if (p.type == "theme") {
    set_status(next_on ? L"已启用「" + w(p.name) +
                             L"」，可在「设置 → 外观」中预览和应用。"
                       : L"已停用「" + w(p.name) + L"」。",
               false);
  } else if (p.type == "shuangpin" || p.type == "table" || p.type == "aux") {
    set_status((next_on ? L"已启用「" : L"已停用「") + w(p.name) + L"」" +
                   (next_on ? L"，可在「Nova 星语 设置 → 输入方式」中选用。"
                            : L"，已从「输入方式」候选中隐藏。"),
               false);
  } else {
    set_status((next_on ? L"已启用「" : L"已停用「") + w(p.name) + L"」，立即生效。", false);
  }
}

void uninstall_selected() {
  const np::Plugin* sel = selected_installed();
  if (!sel || sel->builtin || g->busy_task)
    return;
  const np::Plugin p = *sel;
  const std::wstring hint =
      p.overrides ? L"卸载后将自动恢复同名的内置方案。"
      : p.type == "theme"
          ? L"使用这套主题的位置将恢复默认选择，其他主题不受影响。"
          : (p.type == "model"
                 ? L"若该语言模型正在启用，卸载后将自动切回默认语言模型。"
                 : L"若当前正在使用该方案，卸载后将切回自然码双拼。");
  const std::wstring ask = L"确定卸载插件「" + w(p.name) + L"」吗？\n\n" + hint;
  if (MessageBoxW(g->hwnd, ask.c_str(), L"卸载插件",
                  MB_OKCANCEL | MB_ICONWARNING | MB_DEFBUTTON2) != IDOK) {
    return;
  }

  const std::string layout_before = wtou8(nova::layout());
  std::wstring msg;
  const bool ok = nova_store::delete_plugin(p, &msg);
  set_status(msg, !ok);
  if (!ok)
    return;

  refresh_installed_data();
  if ((p.type == "shuangpin" || p.type == "table") && layout_before == p.id &&
      !nova_store::find(g->plugins, p.id, p.type)) {
    nova::set_layout(L"zrm");
  }
  notify_server();
}

void jump_to_installed_plugin(const std::string& plugin_id) {
  ComboBox_SetCurSel(g->category_combo, 0);
  SetWindowTextW(g->search_edit, L"");
  switch_mode(ViewMode::kInstalled, plugin_id);
}

// MARK: - 模态「源设置…」对话框

struct SourceDlgState {
  HWND hwnd = NULL;
  HWND edit = NULL;
  bool accepted = false;
  std::wstring result_url;
};

LRESULT CALLBACK source_dlg_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  auto* st = reinterpret_cast<SourceDlgState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  switch (msg) {
    case WM_NCCREATE: {
      const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lp);
      SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
      return TRUE;
    }
    case WM_COMMAND: {
      if (!st)
        break;
      const int id = LOWORD(wp);
      if (HIWORD(wp) != BN_CLICKED)
        break;
      if (id == IDC_SRC_RESET) {
        SetWindowTextW(st->edit, L"");
        SetFocus(st->edit);
        return 0;
      }
      if (id == IDOK) {
        const int len = GetWindowTextLengthW(st->edit);
        std::wstring val;
        if (len > 0) {
          val.resize(len + 1, L'\0');
          GetWindowTextW(st->edit, val.data(), len + 1);
          val.resize(wcsnlen(val.c_str(), val.size()));
        }
        const std::string u8 = np::trim(wtou8(val));
        if (!u8.empty() && !is_http_url(u8)) {
          MessageBoxW(hwnd, L"自定义源地址须以 https:// 或 http:// 开头，或留空使用默认官方源。",
                      L"源设置", MB_OK | MB_ICONWARNING);
          return 0;
        }
        st->result_url = u8tow(u8);
        st->accepted = true;
        SendMessageW(hwnd, WM_CLOSE, 0, 0);
        return 0;
      }
      if (id == IDCANCEL) {
        SendMessageW(hwnd, WM_CLOSE, 0, 0);
        return 0;
      }
      break;
    }
    case WM_CLOSE: {
      HWND owner = GetWindow(hwnd, GW_OWNER);
      if (owner)
        EnableWindow(owner, TRUE);
      DestroyWindow(hwnd);
      return 0;
    }
  }
  return DefWindowProcW(hwnd, msg, wp, lp);
}

void show_source_settings_dialog() {
  if (!g || !g->hwnd)
    return;

  HINSTANCE inst = GetModuleHandleW(NULL);
  static bool registered = false;
  if (!registered) {
    WNDCLASSEXW wc = {sizeof(wc)};
    wc.lpfnWndProc = source_dlg_proc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
    wc.hbrBackground = GetSysColorBrush(COLOR_BTNFACE);
    wc.lpszClassName = kSourceDlgClass;
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(IDI_NOVA_PLUGINS));
    RegisterClassExW(&wc);
    registered = true;
  }

  SourceDlgState st;
  const std::wstring before = nm::custom_registry_url();

  const int w_px = g->px(480);
  const int h_px = g->px(210);
  RECT r = {0, 0, w_px, h_px};
  const DWORD style = WS_POPUP | WS_CAPTION | WS_SYSMENU;
  AdjustWindowRectEx(&r, style, FALSE, WS_EX_DLGMODALFRAME);
  const int win_w = r.right - r.left;
  const int win_h = r.bottom - r.top;

  RECT owner_rc = {};
  GetWindowRect(g->hwnd, &owner_rc);
  const int x = owner_rc.left + ((owner_rc.right - owner_rc.left) - win_w) / 2;
  const int y = owner_rc.top + ((owner_rc.bottom - owner_rc.top) - win_h) / 2;

  HWND dlg = CreateWindowExW(WS_EX_DLGMODALFRAME, kSourceDlgClass, L"插件市场源设置",
                             style, x, y, win_w, win_h, g->hwnd, NULL, inst, &st);
  if (!dlg)
    return;
  st.hwnd = dlg;

  auto add_c = [&](const wchar_t* cls, const wchar_t* txt, DWORD cstyle,
                   int cx, int cy, int cw, int ch, int id, HFONT f) {
    HWND c = CreateWindowExW(0, cls, txt, WS_CHILD | WS_VISIBLE | cstyle,
                             g->px(cx), g->px(cy), g->px(cw), g->px(ch),
                             dlg, (HMENU)(INT_PTR)id, inst, NULL);
    SendMessageW(c, WM_SETFONT, (WPARAM)f, TRUE);
    return c;
  };

  add_c(L"STATIC", L"自定义市场源地址（可选）：", SS_LEFT, 16, 14, 448, 20, 0, g->bold);
  add_c(L"STATIC",
        L"留空时默认依次自动尝试官方源（GitHub Raw → jsDelivr CDN → Fastly CDN）。\n"
        L"也可填写镜像仓库根地址或完整的 registry.json 地址：",
        SS_LEFT, 16, 38, 448, 38, 0, g->font);

  st.edit = add_c(L"EDIT", before.c_str(), ES_AUTOHSCROLL | WS_BORDER | WS_TABSTOP,
                  16, 84, 448, 26, IDC_SRC_EDIT, g->font);
  SendMessageW(st.edit, EM_SETCUEBANNER, TRUE,
               (LPARAM)L"https://raw.githubusercontent.com/nova-ime/nova-plugins/main");

  add_c(L"STATIC", L"注册表位置：HKCU\\Software\\Nova\\NovaPluginRegistryUrl",
        SS_LEFT, 16, 118, 448, 18, 0, g->font);

  add_c(L"BUTTON", L"恢复默认官方源", BS_PUSHBUTTON | WS_TABSTOP,
        16, 162, 128, 30, IDC_SRC_RESET, g->font);
  add_c(L"BUTTON", L"保存", BS_DEFPUSHBUTTON | WS_TABSTOP,
        284, 162, 86, 30, IDOK, g->font);
  add_c(L"BUTTON", L"取消", BS_PUSHBUTTON | WS_TABSTOP,
        378, 162, 86, 30, IDCANCEL, g->font);

  EnableWindow(g->hwnd, FALSE);
  ShowWindow(dlg, SW_SHOW);
  SetFocus(st.edit);

  MSG msg;
  while (IsWindow(dlg) && GetMessageW(&msg, NULL, 0, 0) > 0) {
    if (IsDialogMessageW(dlg, &msg))
      continue;
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }
  if (!IsWindow(dlg) && !IsWindowEnabled(g->hwnd))
    EnableWindow(g->hwnd, TRUE);
  SetForegroundWindow(g->hwnd);

  if (st.accepted && st.result_url != before) {
    nm::set_custom_registry_url(st.result_url);
    g->succeeded_base.clear();
    start_fetch_registry();
  }
}

// MARK: - 自绘控件与主题绘制

void fill_round_rect(HDC dc,
                     const RECT& rc,
                     int radius,
                     COLORREF fill,
                     COLORREF border,
                     bool draw_border) {
  HBRUSH br = CreateSolidBrush(fill);
  HPEN pen = draw_border ? CreatePen(PS_SOLID, 1, border)
                         : static_cast<HPEN>(GetStockObject(NULL_PEN));
  HGDIOBJ old_br = SelectObject(dc, br);
  HGDIOBJ old_pen = SelectObject(dc, pen);
  RoundRect(dc, rc.left, rc.top, rc.right, rc.bottom, radius, radius);
  SelectObject(dc, old_br);
  SelectObject(dc, old_pen);
  DeleteObject(br);
  if (draw_border)
    DeleteObject(pen);
}

int measure_pill_width(HDC dc, HFONT font, const std::wstring& text) {
  HGDIOBJ old = SelectObject(dc, font);
  SIZE sz = {};
  GetTextExtentPoint32W(dc, text.c_str(), static_cast<int>(text.size()), &sz);
  SelectObject(dc, old);
  return sz.cx + g->px(14);
}

int draw_pill(HDC dc, int x, int y, int h, const BadgeSpec& badge, HFONT font) {
  const int pw = measure_pill_width(dc, font, badge.text);
  RECT rc = {x, y, x + pw, y + h};
  fill_round_rect(dc, rc, h, badge.bg, badge.bg, false);
  HGDIOBJ old = SelectObject(dc, font);
  SetBkMode(dc, TRANSPARENT);
  SetTextColor(dc, badge.fg);
  DrawTextW(dc, badge.text.c_str(), -1, &rc,
            DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
  SelectObject(dc, old);
  return pw;
}

void draw_list_item(const DRAWITEMSTRUCT* dis) {
  if (!g || !dis || dis->itemID == static_cast<UINT>(-1))
    return;
  const size_t idx = static_cast<size_t>(dis->itemID);
  if (idx >= g->rows.size())
    return;

  const RECT& r = dis->rcItem;
  const int rw = r.right - r.left;
  const int rh = r.bottom - r.top;
  if (rw <= 0 || rh <= 0)
    return;

  // 双缓冲绘制，避免滚动或悬停闪烁
  HDC mem = CreateCompatibleDC(dis->hDC);
  HBITMAP bmp = CreateCompatibleBitmap(dis->hDC, rw, rh);
  HGDIOBJ old_bmp = SelectObject(mem, bmp);

  RECT local = {0, 0, rw, rh};
  FillRect(mem, &local, g->br_sidebar);
  SetBkMode(mem, TRANSPARENT);

  const ListRow& row = g->rows[idx];
  if (row.kind == ListRow::Kind::kHeader) {
    HGDIOBJ old_f = SelectObject(mem, g->small_bold);
    SetTextColor(mem, g->pal.text_muted);
    RECT tr = {g->px(14), g->px(6), rw - g->px(44), rh - g->px(2)};
    DrawTextW(mem, row.header_title.c_str(), -1, &tr,
              DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);

    const std::wstring cnt = std::to_wstring(row.header_count);
    RECT cr = {rw - g->px(42), g->px(6), rw - g->px(14), rh - g->px(2)};
    DrawTextW(mem, cnt.c_str(), -1, &cr,
              DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);

    HPEN pen = CreatePen(PS_SOLID, 1, g->pal.divider);
    HGDIOBJ old_p = SelectObject(mem, pen);
    MoveToEx(mem, g->px(12), rh - 1, NULL);
    LineTo(mem, rw - g->px(12), rh - 1);
    SelectObject(mem, old_p);
    DeleteObject(pen);
    SelectObject(mem, old_f);
  } else {
    const bool selected = (dis->itemState & ODS_SELECTED) != 0;
    const bool hovered = !selected && static_cast<int>(idx) == g->hover_row;

    RECT card = {g->px(8), g->px(2), rw - g->px(8), rh - g->px(2)};
    if (selected) {
      fill_round_rect(mem, card, g->px(8), g->pal.sel_bg, g->pal.sel_border, true);
      RECT bar = {card.left + g->px(2), card.top + g->px(9),
                  card.left + g->px(5), card.bottom - g->px(9)};
      fill_round_rect(mem, bar, g->px(3), g->pal.accent, g->pal.accent, false);
    } else if (hovered) {
      fill_round_rect(mem, card, g->px(8), g->pal.hover_bg, g->pal.hover_bg, false);
    }

    std::wstring title;
    std::wstring subtitle;
    std::optional<BadgeSpec> badge;

    if (row.kind == ListRow::Kind::kInstalled && row.index < g->plugins.size()) {
      const auto& p = g->plugins[row.index];
      title = w(p.name);
      badge = installed_status_badge(p);
      std::wstring ver = p.version.empty() ? L"" : (L"v" + w(p.version));
      std::wstring src = p.builtin ? L"内置" : (p.overrides ? L"覆盖内置" : L"用户安装");
      subtitle = ver.empty() ? src : (ver + L" · " + src);
      if (p.type == "theme")
        subtitle =
            (p.has_static_skin ? L"静态皮肤 · " : L"基础主题 · ") + w(p.id);
      if (!p.description.empty())
        subtitle += L" · " + w(p.description);
    } else if (row.kind == ListRow::Kind::kMarket && row.index < g->registry.plugins.size()) {
      const auto& e = g->registry.plugins[row.index];
      title = w(e.name);
      badge = market_status_badge(e);
      if (!e.version.empty())
        subtitle = L"v" + w(e.version);
      if (!e.description.empty()) {
        if (!subtitle.empty())
          subtitle += L" · ";
        subtitle += w(e.description);
      } else if (!e.author.empty()) {
        if (!subtitle.empty())
          subtitle += L" · ";
        subtitle += w(e.author);
      }
    }

    int badge_w = 0;
    const int pill_h = g->px(18);
    if (badge) {
      badge_w = measure_pill_width(mem, g->small_bold, badge->text);
      draw_pill(mem, card.right - g->px(10) - badge_w, card.top + g->px(7),
                pill_h, *badge, g->small_bold);
    }

    const int text_left = card.left + g->px(12);
    const int title_right = badge ? (card.right - g->px(16) - badge_w)
                                  : (card.right - g->px(10));
    HGDIOBJ old_f = SelectObject(mem, g->bold);
    SetTextColor(mem, g->pal.text_primary);
    RECT tr = {text_left, card.top + g->px(6), (std::max)(text_left, title_right),
               card.top + g->px(26)};
    DrawTextW(mem, title.c_str(), -1, &tr,
              DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);

    SelectObject(mem, g->small_font);
    SetTextColor(mem, g->pal.text_muted);
    RECT sr = {text_left, card.top + g->px(26), card.right - g->px(10),
               card.bottom - g->px(5)};
    DrawTextW(mem, subtitle.c_str(), -1, &sr,
              DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX | DT_END_ELLIPSIS);
    SelectObject(mem, old_f);
  }

  BitBlt(dis->hDC, r.left, r.top, rw, rh, mem, 0, 0, SRCCOPY);
  SelectObject(mem, old_bmp);
  DeleteObject(bmp);
  DeleteDC(mem);
}

void draw_owner_button(const DRAWITEMSTRUCT* dis) {
  if (!g || !dis)
    return;
  const RECT& rc = dis->rcItem;
  const int id = static_cast<int>(dis->CtlID);
  const bool disabled = (dis->itemState & ODS_DISABLED) != 0;
  const bool pressed = (dis->itemState & ODS_SELECTED) != 0;

  wchar_t buf[128] = {};
  GetWindowTextW(dis->hwndItem, buf, static_cast<int>(std::size(buf)));

  const bool is_tab = (id == IDC_MODE_INSTALLED || id == IDC_MODE_MARKET);
  FillRect(dis->hDC, &rc, is_tab ? g->br_header : g->br_content);
  SetBkMode(dis->hDC, TRANSPARENT);

  if (is_tab) {
    const bool active =
        (id == IDC_MODE_INSTALLED && g->mode == ViewMode::kInstalled) ||
        (id == IDC_MODE_MARKET && g->mode == ViewMode::kMarket);
    const COLORREF bg = active ? g->pal.tab_active_bg : g->pal.tab_idle_bg;
    fill_round_rect(dis->hDC, rc, g->px(7), bg, g->pal.tab_active_border, active);
    if (active) {
      RECT ind = {rc.left + g->px(16), rc.bottom - g->px(3),
                  rc.right - g->px(16), rc.bottom - 1};
      fill_round_rect(dis->hDC, ind, g->px(2), g->pal.accent, g->pal.accent, false);
    }
    HGDIOBJ old_f = SelectObject(dis->hDC, active ? g->bold : g->font);
    SetTextColor(dis->hDC, active ? g->pal.text_primary : g->pal.text_secondary);
    RECT tr = rc;
    DrawTextW(dis->hDC, buf, -1, &tr,
              DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    SelectObject(dis->hDC, old_f);
    return;
  }

  // 主操作按钮（IDC_BTN_PRIMARY）：蓝色强调圆角按钮
  COLORREF bg = disabled ? g->pal.tab_idle_bg
                         : (pressed ? g->pal.accent_hover : g->pal.accent);
  COLORREF fg = disabled ? g->pal.text_muted : g->pal.accent_text;
  fill_round_rect(dis->hDC, rc, g->px(7), bg, bg, false);
  HGDIOBJ old_f = SelectObject(dis->hDC, g->bold);
  SetTextColor(dis->hDC, fg);
  RECT tr = rc;
  DrawTextW(dis->hDC, buf, -1, &tr,
            DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
  SelectObject(dis->hDC, old_f);
}

void paint_main_window(HWND hwnd) {
  PAINTSTRUCT ps;
  HDC dc = BeginPaint(hwnd, &ps);
  if (!g) {
    EndPaint(hwnd, &ps);
    return;
  }
  RECT cr = {};
  GetClientRect(hwnd, &cr);
  const int cw = cr.right - cr.left;
  const int ch = cr.bottom - cr.top;

  // 1. 三分区浅色/深色层级背景
  RECT top_rc = {0, 0, cw, g->header_bottom_y};
  FillRect(dc, &top_rc, g->br_header);

  RECT left_rc = {0, g->header_bottom_y + 1, g->sidebar_right_x, ch};
  FillRect(dc, &left_rc, g->br_sidebar);

  RECT right_rc = {g->sidebar_right_x + 1, g->header_bottom_y + 1, cw, ch};
  FillRect(dc, &right_rc, g->br_content);

  // 2. 细腻 1px 分割线
  HPEN div_pen = CreatePen(PS_SOLID, 1, g->pal.divider);
  HGDIOBJ old_pen = SelectObject(dc, div_pen);
  MoveToEx(dc, 0, g->header_bottom_y, NULL);
  LineTo(dc, cw, g->header_bottom_y);
  MoveToEx(dc, g->sidebar_right_x, g->header_bottom_y, NULL);
  LineTo(dc, g->sidebar_right_x, ch);
  MoveToEx(dc, 0, g->left_bottom_y, NULL);
  LineTo(dc, g->sidebar_right_x, g->left_bottom_y);
  if (g->status_visible && g->status_sep_rect.right > g->status_sep_rect.left) {
    MoveToEx(dc, g->status_sep_rect.left, g->status_sep_rect.top, NULL);
    LineTo(dc, g->status_sep_rect.right, g->status_sep_rect.top);
  }
  SelectObject(dc, old_pen);
  DeleteObject(div_pen);

  // 3. 右侧详情药丸徽章条
  if (!g->detail_badges.empty() && g->badges_rect.right > g->badges_rect.left) {
    int bx = g->badges_rect.left;
    const int by = g->badges_rect.top;
    const int bh = g->px(20);
    for (const auto& b : g->detail_badges) {
      const int pw = measure_pill_width(dc, g->small_bold, b.text);
      if (bx + pw > g->badges_rect.right)
        break;
      draw_pill(dc, bx, by, bh, b, g->small_bold);
      bx += pw + g->px(6);
    }
  }

  // 4. README 柔和圆角卡片底框
  if (g->readme_frame_rect.right > g->readme_frame_rect.left &&
      g->readme_frame_rect.bottom > g->readme_frame_rect.top) {
    fill_round_rect(dc, g->readme_frame_rect, g->px(8), g->pal.card_bg,
                    g->pal.divider, true);
    g->picture.draw(dc, g->picture_rect);
  }

  EndPaint(hwnd, &ps);
}

LRESULT CALLBACK list_hover_subclass_proc(HWND hwnd,
                                          UINT msg,
                                          WPARAM wp,
                                          LPARAM lp,
                                          UINT_PTR,
                                          DWORD_PTR) {
  if (g && msg == WM_MOUSEMOVE) {
    const int x = GET_X_LPARAM(lp);
    const int y = GET_Y_LPARAM(lp);
    const DWORD hit = static_cast<DWORD>(
        SendMessageW(hwnd, LB_ITEMFROMPOINT, 0, MAKELPARAM(x, y)));
    int next_hover = (HIWORD(hit) == 0) ? static_cast<int>(LOWORD(hit)) : -1;
    if (next_hover >= 0 &&
        (static_cast<size_t>(next_hover) >= g->rows.size() ||
         g->rows[static_cast<size_t>(next_hover)].kind == ListRow::Kind::kHeader)) {
      next_hover = -1;
    }
    if (next_hover != g->hover_row) {
      const int prev = g->hover_row;
      g->hover_row = next_hover;
      RECT rc = {};
      if (prev >= 0 && SendMessageW(hwnd, LB_GETITEMRECT, prev, (LPARAM)&rc) != LB_ERR)
        InvalidateRect(hwnd, &rc, FALSE);
      if (next_hover >= 0 &&
          SendMessageW(hwnd, LB_GETITEMRECT, next_hover, (LPARAM)&rc) != LB_ERR)
        InvalidateRect(hwnd, &rc, FALSE);
      TRACKMOUSEEVENT tme = {sizeof(tme), TME_LEAVE, hwnd, 0};
      TrackMouseEvent(&tme);
    }
  } else if (g && msg == WM_MOUSELEAVE) {
    if (g->hover_row >= 0) {
      const int prev = g->hover_row;
      g->hover_row = -1;
      RECT rc = {};
      if (SendMessageW(hwnd, LB_GETITEMRECT, prev, (LPARAM)&rc) != LB_ERR)
        InvalidateRect(hwnd, &rc, FALSE);
    }
  }
  return DefSubclassProc(hwnd, msg, wp, lp);
}

void handle_list_selchange() {
  if (!g || !g->list_box)
    return;
  int sel = static_cast<int>(SendMessageW(g->list_box, LB_GETCURSEL, 0, 0));
  if (sel < 0 || static_cast<size_t>(sel) >= g->rows.size())
    return;
  if (g->rows[static_cast<size_t>(sel)].kind == ListRow::Kind::kHeader) {
    // 跳过分类标题行：向上移动时找前一项，向下或首次点击时找后一项
    const int dir = (g->last_selected_row >= 0 && sel < g->last_selected_row) ? -1 : 1;
    int target = sel + dir;
    while (target >= 0 && static_cast<size_t>(target) < g->rows.size() &&
           g->rows[static_cast<size_t>(target)].kind == ListRow::Kind::kHeader) {
      target += dir;
    }
    if (target < 0 || static_cast<size_t>(target) >= g->rows.size()) {
      target = g->last_selected_row;
    }
    if (target >= 0 && static_cast<size_t>(target) < g->rows.size() &&
        g->rows[static_cast<size_t>(target)].kind != ListRow::Kind::kHeader) {
      g->last_selected_row = target;
      SendMessageW(g->list_box, LB_SETCURSEL, target, 0);
      update_details();
    }
    return;
  }
  g->last_selected_row = sel;
  update_details();
}

// MARK: - 字体与主窗口创建

void recreate_fonts(int dpi) {
  auto del = [](HFONT& f) {
    if (f) {
      DeleteObject(f);
      f = NULL;
    }
  };
  del(g->font);
  del(g->bold);
  del(g->small_font);
  del(g->small_bold);
  del(g->title_font);

  LOGFONTW lf = {};
  lf.lfHeight = -MulDiv(9, dpi, 72);
  lf.lfQuality = CLEARTYPE_QUALITY;
  wcscpy_s(lf.lfFaceName, L"Microsoft YaHei UI");
  g->font = CreateFontIndirectW(&lf);

  lf.lfWeight = FW_SEMIBOLD;
  g->bold = CreateFontIndirectW(&lf);

  lf.lfWeight = FW_NORMAL;
  lf.lfHeight = -MulDiv(8, dpi, 72);
  g->small_font = CreateFontIndirectW(&lf);

  lf.lfWeight = FW_SEMIBOLD;
  g->small_bold = CreateFontIndirectW(&lf);

  lf.lfHeight = -MulDiv(14, dpi, 72);
  g->title_font = CreateFontIndirectW(&lf);
}

void apply_fonts_to_all() {
  if (!g)
    return;
  const HWND normal_ctrls[] = {
      g->mode_installed_btn, g->mode_market_btn, g->category_combo,
      g->search_edit,        g->update_all_btn,  g->refresh_btn,
      g->source_btn,         g->import_btn,      g->list_box,
      g->desc_lbl,           g->btn_primary,     g->btn_update,
      g->btn_open_dir,       g->btn_homepage,    g->btn_uninstall,
      g->btn_skin,           g->btn_preview,     g->readme_edit};
  for (HWND c : normal_ctrls) {
    if (c)
      SendMessageW(c, WM_SETFONT, (WPARAM)g->font, TRUE);
  }
  const HWND small_ctrls[] = {
      g->meta_lbl, g->problems_lbl, g->status_edit,
      g->open_plugins_dir_btn, g->submit_plugin_btn, g->drop_hint_lbl};
  for (HWND c : small_ctrls) {
    if (c)
      SendMessageW(c, WM_SETFONT, (WPARAM)g->small_font, TRUE);
  }
  if (g->title_lbl)
    SendMessageW(g->title_lbl, WM_SETFONT, (WPARAM)g->title_font, TRUE);
  if (g->settings_hdr)
    SendMessageW(g->settings_hdr, WM_SETFONT, (WPARAM)g->bold, TRUE);
  for (auto& sc : g->setting_ctrls) {
    if (sc.label)
      SendMessageW(sc.label, WM_SETFONT, (WPARAM)g->font, TRUE);
    if (sc.control)
      SendMessageW(sc.control, WM_SETFONT, (WPARAM)g->font, TRUE);
    if (sc.value_lbl)
      SendMessageW(sc.value_lbl, WM_SETFONT, (WPARAM)g->font, TRUE);
    if (sc.hint_lbl)
      SendMessageW(sc.hint_lbl, WM_SETFONT, (WPARAM)g->small_font, TRUE);
  }
}

void build_controls() {
  g->mode_installed_btn = create_ctrl(
      L"BUTTON", L"已安装",
      BS_OWNERDRAW | WS_TABSTOP | WS_GROUP,
      IDC_MODE_INSTALLED);
  g->mode_market_btn = create_ctrl(
      L"BUTTON", L"插件市场",
      BS_OWNERDRAW | WS_TABSTOP,
      IDC_MODE_MARKET);

  g->category_combo = create_ctrl(
      WC_COMBOBOXW, L"",
      CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP | WS_GROUP,
      IDC_CATEGORY);
  for (const auto& cat : kCategories)
    ComboBox_AddString(g->category_combo, cat.label);
  ComboBox_SetCurSel(g->category_combo, 0);

  g->search_edit = create_ctrl(
      L"EDIT", L"",
      ES_AUTOHSCROLL | WS_TABSTOP,
      IDC_SEARCH, NULL, WS_EX_CLIENTEDGE);
  SendMessageW(g->search_edit, EM_SETCUEBANNER, TRUE,
               (LPARAM)L"搜索插件名称、ID、说明或作者…");

  g->update_all_btn = create_ctrl(L"BUTTON", L"全部更新",
                                  BS_PUSHBUTTON | WS_TABSTOP, IDC_UPDATE_ALL);
  ShowWindow(g->update_all_btn, SW_HIDE);
  g->refresh_btn = create_ctrl(L"BUTTON", L"刷新市场",
                               BS_PUSHBUTTON | WS_TABSTOP, IDC_REFRESH_MARKET);
  g->source_btn = create_ctrl(L"BUTTON", L"源设置…",
                              BS_PUSHBUTTON | WS_TABSTOP, IDC_SOURCE_SETTINGS);
  g->import_btn = create_ctrl(L"BUTTON", L"导入插件/词库…",
                              BS_PUSHBUTTON | WS_TABSTOP, IDC_IMPORT_LOCAL);

  g->list_box = create_ctrl(
      L"LISTBOX", L"",
      LBS_OWNERDRAWVARIABLE | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT | WS_VSCROLL | WS_TABSTOP,
      IDC_LIST);
  SetWindowSubclass(g->list_box, list_hover_subclass_proc, 1, 0);

  g->open_plugins_dir_btn = create_ctrl(
      L"BUTTON", L"打开插件文件夹",
      BS_PUSHBUTTON | WS_TABSTOP, IDC_OPEN_PLUGINS_DIR, g->small_font);
  g->submit_plugin_btn = create_ctrl(
      L"BUTTON", L"提交插件…",
      BS_PUSHBUTTON | WS_TABSTOP, IDC_SUBMIT_PLUGIN, g->small_font);
  g->drop_hint_lbl = create_ctrl(
      L"STATIC", L"支持拖入 .novaplugin",
      SS_RIGHT | SS_NOPREFIX | SS_ENDELLIPSIS, 0, g->small_font);

  g->title_lbl = create_ctrl(L"STATIC", L"Nova 插件中心",
                             SS_LEFT | SS_NOPREFIX | SS_ENDELLIPSIS, 0, g->title_font);
  g->desc_lbl = create_ctrl(L"STATIC", L"", SS_LEFT | SS_NOPREFIX);
  g->meta_lbl = create_ctrl(L"STATIC", L"", SS_LEFT | SS_NOPREFIX, 0, g->small_font);
  g->problems_lbl = create_ctrl(L"STATIC", L"", SS_LEFT | SS_NOPREFIX, 0, g->small_font);

  g->btn_primary = create_ctrl(L"BUTTON", L"启用插件",
                               BS_OWNERDRAW | WS_TABSTOP, IDC_BTN_PRIMARY);
  g->btn_update = create_ctrl(L"BUTTON", L"更新",
                              BS_PUSHBUTTON | WS_TABSTOP, IDC_BTN_UPDATE);
  ShowWindow(g->btn_update, SW_HIDE);
  g->btn_skin = create_ctrl(L"BUTTON", L"补装皮肤组件",
                            BS_PUSHBUTTON | WS_TABSTOP, IDC_BTN_SKIN);
  ShowWindow(g->btn_skin, SW_HIDE);
  g->btn_preview = create_ctrl(L"BUTTON", L"下载预览",
                               BS_PUSHBUTTON | WS_TABSTOP, IDC_BTN_PREVIEW);
  ShowWindow(g->btn_preview, SW_HIDE);
  g->btn_open_dir = create_ctrl(L"BUTTON", L"打开目录",
                                BS_PUSHBUTTON | WS_TABSTOP, IDC_BTN_OPEN_DIR);
  g->btn_homepage = create_ctrl(L"BUTTON", L"项目主页",
                                BS_PUSHBUTTON | WS_TABSTOP, IDC_BTN_HOMEPAGE);
  g->btn_uninstall = create_ctrl(L"BUTTON", L"卸载",
                                 BS_PUSHBUTTON | WS_TABSTOP, IDC_BTN_UNINSTALL);

  g->status_edit = create_ctrl(
      L"EDIT", L"",
      ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL,
      IDC_STATUS, g->small_font);
  ShowWindow(g->status_edit, SW_HIDE);

  g->settings_hdr = create_ctrl(L"STATIC", L"插件设置",
                                SS_LEFT | SS_NOPREFIX, 0, g->bold);
  ShowWindow(g->settings_hdr, SW_HIDE);

  g->readme_edit = create_ctrl(
      L"EDIT", L"",
      ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | WS_VSCROLL | WS_TABSTOP,
      IDC_README);
  SendMessageW(g->readme_edit, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN,
               MAKELPARAM(g->px(6), g->px(6)));

  apply_theme();
  DragAcceptFiles(g->hwnd, TRUE);
  refresh_installed_data();
}

LRESULT CALLBACK main_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  switch (msg) {
    case WM_NOVA_OPEN_FONTS:
      if (g && g->category_combo && g->search_edit) {
        for (size_t i = 0; i < std::size(kCategories); ++i) {
          if (std::string("font") == kCategories[i].type) {
            SetWindowTextW(g->search_edit, L"");
            ComboBox_SetCurSel(g->category_combo, static_cast<int>(i));
            switch_mode(ViewMode::kMarket);
            break;
          }
        }
      }
      return 0;
    case WM_ERASEBKGND:
      return 1;
    case WM_PAINT:
      paint_main_window(hwnd);
      return 0;
    case WM_MEASUREITEM: {
      auto* mis = reinterpret_cast<MEASUREITEMSTRUCT*>(lp);
      if (g && mis && mis->CtlID == IDC_LIST) {
        const size_t idx = static_cast<size_t>(mis->itemID);
        if (idx < g->rows.size() && g->rows[idx].kind == ListRow::Kind::kHeader) {
          mis->itemHeight = g->px(30);
        } else {
          mis->itemHeight = g->px(58);
        }
        return TRUE;
      }
      break;
    }
    case WM_DRAWITEM: {
      auto* dis = reinterpret_cast<DRAWITEMSTRUCT*>(lp);
      if (g && dis) {
        if (dis->CtlID == IDC_LIST) {
          draw_list_item(dis);
          return TRUE;
        }
        if (dis->CtlID == IDC_MODE_INSTALLED || dis->CtlID == IDC_MODE_MARKET ||
            dis->CtlID == IDC_BTN_PRIMARY) {
          draw_owner_button(dis);
          return TRUE;
        }
      }
      break;
    }
    case nova_theme::kThemeChanged:
      if (g && g->list_box) {
        InvalidateRect(g->list_box, NULL, FALSE);
        const auto* p = selected_installed();
        const auto* e = selected_market();
        if ((p && p->type == "theme") || (e && e->type == "theme"))
          update_details();
      }
      return 0;
    case WM_SETTINGCHANGE: {
      if (g && lp && wcscmp(reinterpret_cast<const wchar_t*>(lp), L"ImmersiveColorSet") == 0) {
        apply_theme();
        InvalidateRect(g->list_box, NULL, FALSE);
        update_details();
      }
      break;
    }
    case WM_GETMINMAXINFO: {
      if (g) {
        auto* mmi = reinterpret_cast<MINMAXINFO*>(lp);
        RECT r = {0, 0, g->px(920), g->px(580)};
        AdjustWindowRectEx(&r, WS_OVERLAPPEDWINDOW, FALSE, 0);
        mmi->ptMinTrackSize.x = r.right - r.left;
        mmi->ptMinTrackSize.y = r.bottom - r.top;
      }
      return 0;
    }
    case WM_DPICHANGED: {
      if (g) {
        g->dpi = HIWORD(wp);
        recreate_fonts(g->dpi);
        apply_fonts_to_all();
        const RECT* suggested = reinterpret_cast<const RECT*>(lp);
        if (suggested) {
          SetWindowPos(hwnd, NULL, suggested->left, suggested->top,
                       suggested->right - suggested->left,
                       suggested->bottom - suggested->top,
                       SWP_NOZORDER | SWP_NOACTIVATE);
        }
        populate_list();
        layout();
      }
      return 0;
    }
    case WM_ACTIVATE: {
      if (LOWORD(wp) != WA_INACTIVE && g && !g->busy_task &&
          nova::plugins_gen() != g->last_plugins_gen) {
        refresh_installed_data();
      }
      break;
    }
    case WM_SIZE:
      layout();
      return 0;
    case WM_DROPFILES: {
      HDROP drop = reinterpret_cast<HDROP>(wp);
      wchar_t file[MAX_PATH * 4] = {};
      if (DragQueryFileW(drop, 0, file, static_cast<UINT>(std::size(file))) > 0)
        start_local_import(file);
      DragFinish(drop);
      return 0;
    }
    case WM_HSCROLL: {
      if (g && lp && !g->settings_plugin_id.empty()) {
        HWND src = reinterpret_cast<HWND>(lp);
        for (auto& sc : g->setting_ctrls) {
          if (sc.control == src && sc.spec.type == "slider") {
            const int pos = static_cast<int>(SendMessageW(src, TBM_GETPOS, 0, 0));
            const double val = static_cast<double>(pos) / sc.slider_scale;
            const std::string formatted = format_slider_val(sc.spec, val);
            std::wstring vtext = w(formatted);
            if (!sc.spec.unit.empty())
              vtext += L" " + w(sc.spec.unit);
            if (sc.value_lbl)
              SetWindowTextW(sc.value_lbl, vtext.c_str());
            const bool done = LOWORD(wp) != TB_THUMBTRACK;
            save_single_setting(g->settings_plugin_id, sc.spec.key, formatted, done);
            return 0;
          }
        }
      }
      break;
    }
    case WM_COMMAND: {
      if (!g)
        break;
      const int id = LOWORD(wp);
      const int code = HIWORD(wp);

      if (id == IDC_SEARCH && code == EN_CHANGE) {
        populate_list();
        return 0;
      }
      if (id == IDC_CATEGORY && code == CBN_SELCHANGE) {
        populate_list();
        return 0;
      }
      if (id == IDC_LIST && code == LBN_SELCHANGE) {
        handle_list_selchange();
        return 0;
      }
      if (id >= IDC_SETTING_BASE &&
          id < IDC_SETTING_BASE + static_cast<int>(g->setting_ctrls.size()) &&
          !g->settings_plugin_id.empty()) {
        auto& sc = g->setting_ctrls[id - IDC_SETTING_BASE];
        if (sc.spec.type == "bool" && code == BN_CLICKED) {
          const bool on = Button_GetCheck(sc.control) == BST_CHECKED;
          save_single_setting(g->settings_plugin_id, sc.spec.key, on ? "true" : "false", true);
          return 0;
        }
        if (sc.spec.type == "select" && code == CBN_SELCHANGE) {
          const int sel = static_cast<int>(SendMessageW(sc.control, CB_GETCURSEL, 0, 0));
          if (sel >= 0 && static_cast<size_t>(sel) < sc.spec.options.size()) {
            save_single_setting(g->settings_plugin_id, sc.spec.key,
                                sc.spec.options[sel].value, true);
          }
          return 0;
        }
      }

      if (code != BN_CLICKED)
        break;

      if (id == IDC_MODE_INSTALLED) {
        if (g->mode != ViewMode::kInstalled)
          switch_mode(ViewMode::kInstalled);
      } else if (id == IDC_MODE_MARKET) {
        if (g->mode != ViewMode::kMarket) {
          switch_mode(ViewMode::kMarket);
          if (!g->market_loaded && !g->fetching_market)
            start_fetch_registry();
        }
      } else if (id == IDC_UPDATE_ALL) {
        start_update_all();
      } else if (id == IDC_REFRESH_MARKET) {
        start_fetch_registry();
      } else if (id == IDC_SOURCE_SETTINGS) {
        show_source_settings_dialog();
      } else if (id == IDC_IMPORT_LOCAL) {
        choose_local_file();
      } else if (id == IDC_OPEN_PLUGINS_DIR) {
        const auto dir = WeaselUserDataPath() / L"plugins";
        std::error_code ec;
        fs::create_directories(dir, ec);
        ShellExecuteW(NULL, L"open", dir.c_str(), NULL, NULL, SW_SHOWNORMAL);
      } else if (id == IDC_SUBMIT_PLUGIN) {
        // 投稿走 nova-plugins 的「提交插件」Issue 表单，由 GitHub Action 自动校验并开 PR；交给系统浏览器打开。
        ShellExecuteW(NULL, L"open", L"https://github.com/nova-ime/nova-plugins/issues/new?template=submit-plugin.yml", NULL, NULL, SW_SHOWNORMAL);
      } else if (id == IDC_BTN_PRIMARY) {
        if (g->mode == ViewMode::kInstalled) {
          toggle_selected_installed();
        } else if (const nm::MarketEntry* e = selected_market()) {
          const np::Plugin* inst = find_installed_plugin(e->id);
          const bool can_update =
              inst && !e->version.empty() &&
              (inst->version.empty() ? !inst->builtin : nm::version_less(inst->version, e->version));
          if (inst && !can_update) {
            jump_to_installed_plugin(e->id);
          } else {
            start_market_install(*e);
          }
        }
      } else if (id == IDC_BTN_UPDATE) {
        if (const np::Plugin* p = selected_installed()) {
          if (const nm::MarketEntry* me = find_market_entry(p->id))
            start_market_install(*me);
        }
      } else if (id == IDC_BTN_SKIN) {
        const auto* p = selected_installed();
        if (p && p->usable() && p->has_static_skin)
          offer_skin_component();
      } else if (id == IDC_BTN_PREVIEW) {
        const auto* entry = selected_market();
        if (entry && entry->type == "theme")
          start_market_task(*entry, MarketAction::Preview);
      } else if (id == IDC_BTN_OPEN_DIR) {
        if (const np::Plugin* p = selected_installed()) {
          if (!p->dir.empty()) {
            ShellExecuteW(NULL, L"open", p->dir.c_str(), NULL, NULL, SW_SHOWNORMAL);
          }
        }
      } else if (id == IDC_BTN_HOMEPAGE) {
        std::string hp;
        if (g->mode == ViewMode::kInstalled) {
          if (const np::Plugin* p = selected_installed()) {
            hp = p->homepage;
            if (hp.empty()) {
              if (const nm::MarketEntry* me = find_market_entry(p->id))
                hp = me->homepage;
            }
          }
        } else if (const nm::MarketEntry* e = selected_market()) {
          hp = e->homepage;
        }
        if (is_http_url(hp))
          ShellExecuteW(NULL, L"open", w(hp).c_str(), NULL, NULL, SW_SHOWNORMAL);
      } else if (id == IDC_BTN_UNINSTALL) {
        uninstall_selected();
      }
      return 0;
    }
    case WM_COPYDATA: {
      const auto* cds = reinterpret_cast<const COPYDATASTRUCT*>(lp);
      if (cds && cds->dwData == kCopyImportMagic && cds->lpData &&
          cds->cbData >= sizeof(wchar_t)) {
        const size_t max_chars = cds->cbData / sizeof(wchar_t);
        const auto* raw = static_cast<const wchar_t*>(cds->lpData);
        const std::wstring path(raw, wcsnlen(raw, max_chars));
        if (!path.empty())
          start_local_import(path);
        return TRUE;
      }
      break;
    }
    case WM_NOVA_MARKET_FETCHED:
      finish_fetch_registry(reinterpret_cast<nm::FetchRegistryOutcome*>(lp));
      return 0;
    case WM_NOVA_TASK_PROGRESS: {
      std::unique_ptr<std::wstring> txt(reinterpret_cast<std::wstring*>(lp));
      if (txt)
        set_status(*txt, false);
      return 0;
    }
    case WM_NOVA_MARKET_INSTALLED:
      finish_market_install(reinterpret_cast<nm::InstallOutcome*>(lp));
      return 0;
    case WM_NOVA_MARKET_PREVIEW:
      finish_market_preview(reinterpret_cast<nm::ThemePreview*>(lp));
      return 0;
    case WM_NOVA_LOCAL_CONFIRM:
      handle_local_confirm(reinterpret_cast<LocalConfirm*>(lp));
      return 0;
    case WM_NOVA_LOCAL_IMPORTED:
      finish_local_import(reinterpret_cast<nova_store::ImportOutcome*>(lp));
      return 0;
    case WM_CTLCOLORLISTBOX: {
      if (g && reinterpret_cast<HWND>(lp) == g->list_box && g->br_sidebar) {
        HDC dc = reinterpret_cast<HDC>(wp);
        SetBkColor(dc, g->pal.sidebar_bg);
        SetTextColor(dc, g->pal.text_primary);
        return reinterpret_cast<LRESULT>(g->br_sidebar);
      }
      break;
    }
    case WM_CTLCOLOREDIT: {
      if (g && reinterpret_cast<HWND>(lp) == g->search_edit && g->br_content) {
        HDC dc = reinterpret_cast<HDC>(wp);
        SetBkColor(dc, g->pal.content_bg);
        SetTextColor(dc, g->pal.text_primary);
        return reinterpret_cast<LRESULT>(g->br_content);
      }
      break;
    }
    case WM_CTLCOLORBTN: {
      if (g && g->br_content) {
        HDC dc = reinterpret_cast<HDC>(wp);
        HWND ctrl = reinterpret_cast<HWND>(lp);
        if (ctrl == g->open_plugins_dir_btn || ctrl == g->submit_plugin_btn) {
          SetBkColor(dc, g->pal.sidebar_bg);
          return reinterpret_cast<LRESULT>(g->br_sidebar);
        }
        SetBkColor(dc, g->pal.content_bg);
        SetTextColor(dc, g->pal.text_primary);
        return reinterpret_cast<LRESULT>(g->br_content);
      }
      break;
    }
    case WM_CTLCOLORSTATIC: {
      HDC dc = reinterpret_cast<HDC>(wp);
      HWND ctrl = reinterpret_cast<HWND>(lp);
      if (g && ctrl == g->readme_edit && g->br_card) {
        SetBkColor(dc, g->pal.card_bg);
        SetTextColor(dc, g->pal.text_primary);
        return reinterpret_cast<LRESULT>(g->br_card);
      }
      if (g && ctrl == g->status_edit && g->br_content) {
        SetBkColor(dc, g->pal.content_bg);
        SetTextColor(dc, g->status_is_error ? g->pal.error_text
                                            : g->pal.text_secondary);
        return reinterpret_cast<LRESULT>(g->br_content);
      }
      if (g && ctrl == g->drop_hint_lbl && g->br_sidebar) {
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, g->pal.text_muted);
        return reinterpret_cast<LRESULT>(g->br_sidebar);
      }
      SetBkMode(dc, TRANSPARENT);
      if (g && ctrl == g->problems_lbl)
        SetTextColor(dc, g->pal.error_text);
      else if (g && (ctrl == g->meta_lbl))
        SetTextColor(dc, g->pal.text_muted);
      else if (g && g->br_content)
        SetTextColor(dc, g->pal.text_primary);
      else
        SetTextColor(dc, GetSysColor(COLOR_WINDOWTEXT));
      return reinterpret_cast<LRESULT>(
          (g && g->br_content) ? g->br_content : GetSysColorBrush(COLOR_BTNFACE));
    }
    case WM_CLOSE: {
      if (g && g->busy_task) {
        MessageBoxW(hwnd, L"正在下载或安装校验插件，请等待完成后再关闭窗口。",
                    L"Nova 插件中心", MB_OK | MB_ICONINFORMATION);
        return 0;
      }
      DestroyWindow(hwnd);
      return 0;
    }
    case WM_DESTROY:
      PostQuitMessage(0);
      return 0;
  }
  return DefWindowProcW(hwnd, msg, wp, lp);
}

HWND find_running_window() {
  for (int i = 0; i < 12; ++i) {
    HWND wnd = FindWindowW(kWindowClass, NULL);
    if (wnd)
      return wnd;
    Sleep(50);
  }
  return NULL;
}

void activate_window(HWND wnd) {
  if (!wnd)
    return;
  if (IsIconic(wnd))
    ShowWindow(wnd, SW_RESTORE);
  SetForegroundWindow(wnd);
}

bool forward_import_to_existing(const std::wstring& path) {
  HWND wnd = find_running_window();
  if (!wnd)
    return false;
  DWORD pid = 0;
  GetWindowThreadProcessId(wnd, &pid);
  AllowSetForegroundWindow(pid);
  COPYDATASTRUCT cds = {
      kCopyImportMagic,
      static_cast<DWORD>((path.size() + 1) * sizeof(wchar_t)),
      const_cast<wchar_t*>(path.c_str()),
  };
  DWORD_PTR res = 0;
  SendMessageTimeoutW(wnd, WM_COPYDATA, 0, reinterpret_cast<LPARAM>(&cds),
                      SMTO_ABORTIFHUNG, 5000, &res);
  activate_window(wnd);
  return res != 0;
}

}  // namespace

namespace nova_plugins_app {

int RunApp(const std::wstring& initial_import_path,
           const std::string& initial_tab,
           const std::string& initial_category) {
  HANDLE mutex = CreateMutexW(NULL, TRUE, kMutexName);
  if (!mutex)
    return 1;
  if (GetLastError() == ERROR_ALREADY_EXISTS) {
    if (!initial_import_path.empty()) {
      forward_import_to_existing(initial_import_path);
    } else {
      HWND existing = find_running_window();
      if (existing && initial_tab == "market" && initial_category == "font")
        PostMessageW(existing, WM_NOVA_OPEN_FONTS, 0, 0);
      activate_window(existing);
    }
    CloseHandle(mutex);
    return 0;
  }

  INITCOMMONCONTROLSEX icc = {
      sizeof(icc),
      ICC_STANDARD_CLASSES | ICC_BAR_CLASSES | ICC_TAB_CLASSES | ICC_LISTVIEW_CLASSES,
  };
  InitCommonControlsEx(&icc);

  HINSTANCE inst = GetModuleHandleW(NULL);
  WNDCLASSEXW wc = {sizeof(wc)};
  wc.lpfnWndProc = main_wnd_proc;
  wc.hInstance = inst;
  wc.hCursor = LoadCursorW(NULL, IDC_ARROW);
  wc.hbrBackground = GetSysColorBrush(COLOR_BTNFACE);
  wc.lpszClassName = kWindowClass;
  wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(IDI_NOVA_PLUGINS));
  wc.hIconSm = LoadIconW(inst, MAKEINTRESOURCEW(IDI_NOVA_PLUGINS));
  RegisterClassExW(&wc);

  auto app = std::make_unique<AppWindow>();
  g = app.get();
  {
    HDC sdc = GetDC(NULL);
    g->dpi = GetDeviceCaps(sdc, LOGPIXELSY);
    ReleaseDC(NULL, sdc);
  }
  recreate_fonts(g->dpi);

  RECT r = {0, 0, g->px(1020), g->px(680)};
  const DWORD style = WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN;
  AdjustWindowRectEx(&r, style, FALSE, 0);
  g->hwnd = CreateWindowExW(0, kWindowClass, L"Nova 插件中心", style,
                            CW_USEDEFAULT, CW_USEDEFAULT,
                            r.right - r.left, r.bottom - r.top,
                            NULL, NULL, inst, NULL);
  if (g->hwnd) {
    using GetDpiForWindowFn = UINT(WINAPI*)(HWND);
    auto getDpi = reinterpret_cast<GetDpiForWindowFn>(
        GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForWindow"));
    const int win_dpi = getDpi ? static_cast<int>(getDpi(g->hwnd)) : g->dpi;
    if (win_dpi > 0 && win_dpi != g->dpi) {
      g->dpi = win_dpi;
      recreate_fonts(g->dpi);
      RECT r2 = {0, 0, g->px(1020), g->px(680)};
      AdjustWindowRectEx(&r2, style, FALSE, 0);
      SetWindowPos(g->hwnd, NULL, 0, 0, r2.right - r2.left, r2.bottom - r2.top,
                   SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    }
  }
  if (!g->hwnd) {
    if (g->font)
      DeleteObject(g->font);
    if (g->bold)
      DeleteObject(g->bold);
    if (g->small_font)
      DeleteObject(g->small_font);
    if (g->small_bold)
      DeleteObject(g->small_bold);
    if (g->title_font)
      DeleteObject(g->title_font);
    destroy_theme_brushes();
    g = nullptr;
    CloseHandle(mutex);
    return 1;
  }

  build_controls();
  if (!initial_category.empty()) {
    for (size_t i = 0; i < std::size(kCategories); ++i) {
      if (initial_category == kCategories[i].type) {
        ComboBox_SetCurSel(g->category_combo, static_cast<int>(i));
        break;
      }
    }
  }
  if (initial_tab == "market")
    switch_mode(ViewMode::kMarket);
  else if (!initial_category.empty())
    populate_list();
  ShowWindow(g->hwnd, SW_SHOW);
  SetForegroundWindow(g->hwnd);

  // 启动后自动后台拉取一次插件市场索引，方便检查更新与快速浏览市场
  start_fetch_registry();

  if (!initial_import_path.empty())
    start_local_import(initial_import_path);

  MSG msg;
  while (GetMessageW(&msg, NULL, 0, 0) > 0) {
    if (IsDialogMessageW(g->hwnd, &msg))
      continue;
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }

  if (g->fetch_worker.joinable())
    g->fetch_worker.join();
  if (g->task_worker.joinable())
    g->task_worker.join();
  if (g->font)
    DeleteObject(g->font);
  if (g->bold)
    DeleteObject(g->bold);
  if (g->small_font)
    DeleteObject(g->small_font);
  if (g->small_bold)
    DeleteObject(g->small_bold);
  if (g->title_font)
    DeleteObject(g->title_font);
  destroy_theme_brushes();
  g = nullptr;
  CloseHandle(mutex);
  return 0;
}

}  // namespace nova_plugins_app
