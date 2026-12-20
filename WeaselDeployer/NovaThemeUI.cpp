#include "stdafx.h"
#include "NovaThemeUI.h"
#include "NovaThemeChoice.h"

#include <NovaDpiCompat.h>
#include <NovaOptions.h>
#include <NovaPlugins.h>
#include <NovaTheme.h>
#include <NovaThemeChange.h>
#include <WeaselUtility.h>
#include <commctrl.h>
#include <commdlg.h>
#include <d2d1.h>
#include <dwrite.h>
#include <windowsx.h>
#include <wrl.h>

#include <algorithm>
#include <cmath>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "../WeaselUI/NovaRenderer.h"

using Microsoft::WRL::ComPtr;
namespace fs = std::filesystem;

namespace nova_theme_ui {
namespace {

constexpr wchar_t kPreviewClass[] = L"NovaThemePreview";
constexpr wchar_t kEditorClass[] = L"NovaThemeEditor";
constexpr wchar_t kFieldsClass[] = L"NovaThemeFields";
// 编辑器存了主题以后通知「外观」页重新读列表。
constexpr UINT WM_NOVA_THEMES_CHANGED = WM_APP + 21;

enum : int {
  IDC_THEME = 300,
  IDC_LIGHT = 301,
  IDC_DARK = 302,
  IDC_APPLY = 303,
  IDC_REVERT = 304,
  IDC_PREVIEW_UP = 329,
  IDC_EDIT = 310,
  IDC_DUPLICATE = 311,
  IDC_REMOVE = 312,
  IDC_IMPORT = 313,
  IDC_EXPORT = 314,
  // 编辑器
  IDC_SAVE = 320,
  IDC_CANCEL = 321,
  IDC_FIELD = 400,  // 400 + 字段序号 * 2（控件）、+1（「选…」按钮）
};

HINSTANCE g_inst = NULL;

// ---- 共用：D2D / DWrite 工厂 ----

ID2D1Factory* d2d() {
  static ComPtr<ID2D1Factory> f;
  if (!f)
    D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, f.GetAddressOf());
  return f.Get();
}

IDWriteFactory* dwrite() {
  static ComPtr<IDWriteFactory> f;
  if (!f)
    DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                        reinterpret_cast<IUnknown**>(f.GetAddressOf()));
  return f.Get();
}

std::wstring get(NovaUITheme* theme, const char* key) {
  return nova_theme::wide(nova_ui_theme_get(theme, key));
}

bool is_dark(NovaUITheme* theme) {
  return get(theme, "appearance") != L"light";
}

std::vector<std::wstring> lines(const char* text) {
  std::vector<std::wstring> out;
  std::wstring all = nova_theme::wide(text);
  size_t start = 0;
  while (start < all.size()) {
    size_t end = all.find(L'\n', start);
    if (end == std::wstring::npos)
      end = all.size();
    if (end > start)
      out.push_back(all.substr(start, end - start));
    start = end + 1;
  }
  return out;
}

// ---- 主题列表 ----

struct Entry {
  std::wstring id, name, label;
  fs::path path;
  std::wstring plugin_path;
  bool static_skin = false;
  bool dark = true;
  bool user = false;
  bool overrides_builtin = false;
  Choice choice() const { return {id, plugin_path}; }
};

std::vector<Entry> scan(bool with_user) {
  std::vector<Entry> out;
  const fs::path shared = nova_theme::shared_dir();
  const fs::path user = nova_theme::user_dir();
  const std::string shared8 = nova_theme::utf8(shared);
  const std::string user8 = nova_theme::utf8(user);
  NovaUIThemeList* list =
      nova_ui_theme_list(shared8.c_str(), with_user ? user8.c_str() : nullptr);
  if (list) {
    int count = 0;
    const NovaUIThemeEntry* entries = nova_ui_theme_list_entries(list, &count);
    for (int i = 0; entries && i < count; ++i) {
      Entry e;
      e.id = nova_theme::wide(entries[i].id);
      if (e.id == nova_theme::kAuto || !nova_theme::valid_theme_id(e.id))
        continue;
      e.path = nova_theme::wide(entries[i].path);
      e.name = nova_theme::wide(entries[i].name);
      if (e.name.empty())
        e.name = e.id;
      e.dark = std::string(entries[i].appearance ? entries[i].appearance
                                                 : "") != "light";
      e.user = entries[i].user != 0;
      out.push_back(e);
    }
    nova_ui_theme_list_free(list);
  }
  if (with_user) {
    std::set<std::wstring> seen;
    for (const Entry& e : out)
      seen.insert(e.id);
    std::map<std::string, bool> enabled_map;
    for (const auto& kv : nova::plugin_choices())
      enabled_map[wtou8(kv.first)] = kv.second;
    const auto builtin = WeaselSharedDataPath() / L"plugins";
    const auto user_plugins = WeaselUserDataPath() / L"plugins";
    for (const auto& p :
         nova_plugins::scan(builtin, user_plugins, &enabled_map, "theme")) {
      if (p.type != "theme" || !p.usable() ||
          !nova_plugins::is_enabled(enabled_map, p.id, p.builtin, p.type))
        continue;
      const std::wstring id = nova_theme::wide(p.id.c_str());
      if (id == nova_theme::kAuto || seen.count(id))
        continue;
      const fs::path yaml = p.dir / L"theme.yaml";
      NovaUITheme* t = nova_ui_theme_load(nova_theme::utf8(yaml).c_str());
      if (!t)
        continue;
      Entry e;
      e.id = id;
      e.name = get(t, "name");
      if (e.name.empty())
        e.name = nova_theme::wide(p.name.c_str());
      if (e.name.empty())
        e.name = e.id;
      e.plugin_path = yaml.wstring();
      e.path = yaml;
      e.static_skin = p.has_static_skin;
      e.dark = is_dark(t);
      e.user = false;
      nova_ui_theme_free(t);
      out.push_back(e);
      seen.insert(id);
    }
  }
  return out;
}

std::vector<Entry> list_themes() {
  std::set<std::wstring> builtin;
  for (const Entry& e : scan(false))
    builtin.insert(e.id);
  std::vector<Entry> all = scan(true);
  std::map<std::wstring, size_t> counts;
  for (const auto& e : all)
    ++counts[e.name];
  for (Entry& e : all) {
    e.overrides_builtin = e.user && builtin.count(e.id);
    e.label = e.name;
    if (counts[e.name] > 1) {
      if (!e.plugin_path.empty())
        e.label += e.static_skin ? L" · 静态皮肤" : L" · 基础主题";
      e.label += L"  (" + e.id + L")";
    }
  }
  return all;
}

// 用户目录里不和已有主题重名的编号。
std::wstring free_id(const std::wstring& base) {
  std::set<std::wstring> taken{nova_theme::kAuto};
  for (const Entry& e : list_themes())
    taken.insert(e.id);
  std::wstring id = base.empty() ? L"custom" : base;
  const std::wstring stem = id;
  for (int i = 2; taken.count(id); ++i)
    id = stem + L"-" + std::to_wstring(i);
  return id;
}

fs::path user_path(const std::wstring& id) {
  std::error_code ec;
  fs::create_directories(nova_theme::user_dir(), ec);
  return nova_theme::user_dir() / (id + L".yaml");
}

bool save_theme(NovaUITheme* theme, const fs::path& path) {
  return nova_ui_theme_save(theme, nova_theme::utf8(path).c_str()) != 0;
}

// ---- 预览控件：用真正的面板绘制代码画两个样子 ----

// 自然码：wo mf | mk tm | qu | gs yr | sj bu。焦点在最后一块，带备选。
// 和 Mac 版 NovaThemeSample 是同一份内容。
struct Sample {
  NovaUITree* tree = nullptr;
  NovaUIContent tree_content{};
  NovaUICandidate candidates[3] = {};
  NovaUIContent list_content{};

  Sample() {
    const char* text =
        "0\t0\t4\twomf\t\xe6\x88\x91\xe4\xbb\xac\n"    // 我们
        "0c\t4\t8\tmktm\t\xe6\x98\x8e\xe5\xa4\xa9\n"   // 明天
        "0u\t8\t10\tqu\t\xe5\x8e\xbb\n"                // 去
        "1\t10\t14\tgsyr\t\xe5\x85\xac\xe5\x9b\xad\n"  // 公园
        "0f\t14\t18\tsjbu\t\xe6\x95\xa3\xe6\xad\xa5\x1f"
        "71\t"  // 散步 71
        "\xe6\x95\xa3\xe5\xb8\x83\x1f"
        "20\t"                         // 散布 20
        "\xe4\xb8\x89\xe6\xad\xa5\n";  // 三步
    tree = nova_ui_tree_parse(text);
    int count = 0;
    tree_content.preedit = "";
    tree_content.sel_location = -1;
    tree_content.blocks = nova_ui_tree_blocks(tree, &count);
    tree_content.block_count = count;
    tree_content.letters = "womfmktmqugsyrsjbu";
    tree_content.cursor = 18;

    candidates[0] = {"1", "\xe4\xbd\xa0\xe5\xa5\xbd", ""};  // 你好
    candidates[1] = {"2", "\xe6\x8b\x9f\xe5\xa5\xbd", ""};  // 拟好
    candidates[2] = {"3", "\xe4\xbd\xa0", "n\xc7\x90"};     // 你 nǐ
    list_content.preedit = "nihk";
    list_content.sel_location = -1;
    list_content.letters = "";
    list_content.candidates = candidates;
    list_content.candidate_count = 3;
  }
  ~Sample() { nova_ui_tree_free(tree); }
};

Sample& sample() {
  static Sample s;
  return s;
}

struct Preview {
  nova_theme::ThemePtr theme;
  fs::path theme_path;
  weasel::NovaRenderer tree, list;
  bool upward = false;
  ComPtr<ID2D1HwndRenderTarget> rt;
};

Preview* preview_of(HWND hwnd) {
  return reinterpret_cast<Preview*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
}

void set_preview_theme(HWND hwnd,
                       nova_theme::ThemePtr theme,
                       const fs::path& path = {}) {
  Preview* p = preview_of(hwnd);
  if (!p)
    return;
  // 只使用列表校验过的插件路径。和真实候选窗一样，主题解析有误时
  // 保留基础样式；预览不查询当前生效主题或改动它的注册表路径。
  const char* problems = theme ? nova_ui_theme_problems(theme.get()) : nullptr;
  p->theme_path = problems && !*problems ? path : fs::path();
  p->theme = std::move(theme);
  InvalidateRect(hwnd, NULL, FALSE);
}

HRESULT draw_preview(HWND hwnd,
                     Preview& p,
                     ID2D1RenderTarget* rt,
                     D2D1_SIZE_U size,
                     double dpi_scale) {
  weasel::NovaRenderer::Style style;
  style.theme = p.theme ? p.theme : nova_theme::wrap(nullptr);
  style.theme_path = p.theme_path;
  style.skin_window = hwnd;
  constexpr double pad = 10;
  const double max_width = (std::max)(120., size.width / dpi_scale - 2 * pad);
  const bool tree = p.tree.BuildContent(dwrite(), &sample().tree_content, style,
                                        max_width, p.upward);
  const bool list = p.list.BuildContent(dwrite(), &sample().list_content, style,
                                        max_width, false);

  rt->BeginDraw();
  // 面板浮在别的应用上面，背景按主题的深浅给一个接近的底色。
  const float bg = is_dark(style.theme.get()) ? 0.18f : 0.93f;
  rt->Clear(D2D1::ColorF(bg, bg, bg, 1));

  // 用包含装饰外扩的完整尺寸选排布和统一缩放比。两个样例都保留，
  // 不能把第二个候选窗或框边裁掉。偏移用物理像素，缩放交给 Paint。
  const double tw = tree ? p.tree.width() : 0, th = tree ? p.tree.height() : 0;
  const double lw = list ? p.list.width() : 0, lh = list ? p.list.height() : 0;
  const double gap = tree && list ? 14 : 0;
  auto fit = [&](double w, double h) {
    return (std::min)(
        {dpi_scale, size.width / (w + 2 * pad), size.height / (h + 2 * pad)});
  };
  const double row_width = tw + gap + lw;
  const double column_height = th + gap + lh;
  const double across = fit(row_width, (std::max)(th, lh));
  const double down = fit((std::max)(tw, lw), column_height);
  const bool horizontal = across >= down;
  const double scale = horizontal ? across : down;
  double cursor = horizontal ? (size.width - row_width * scale) / 2
                             : (size.height - column_height * scale) / 2;
  auto paint = [&](weasel::NovaRenderer& panel) {
    const double x =
        horizontal ? cursor : (size.width - panel.width() * scale) / 2;
    const double y =
        horizontal ? (size.height - panel.height() * scale) / 2 : cursor;
    cursor += ((horizontal ? panel.width() : panel.height()) + gap) * scale;
    rt->SetTransform(D2D1::Matrix3x2F::Translation(float(std::round(x)),
                                                   float(std::round(y))));
    if (!panel.Paint(rt, float(scale), -1) && panel.has_skin()) {
      panel.DisableSkin();
      InvalidateRect(hwnd, NULL, FALSE);
    }
  };
  if (tree)
    paint(p.tree);
  if (list)
    paint(p.list);
  rt->SetTransform(D2D1::Matrix3x2F::Identity());
  return rt->EndDraw();
}

void paint_preview(HWND hwnd, Preview* p) {
  PAINTSTRUCT ps;
  BeginPaint(hwnd, &ps);
  RECT rc;
  GetClientRect(hwnd, &rc);
  const D2D1_SIZE_U size = D2D1::SizeU(rc.right, rc.bottom);
  if (!size.width || !size.height) {
    EndPaint(hwnd, &ps);
    return;
  }
  if (p->rt && FAILED(p->rt->Resize(size)))
    p->rt.Reset();
  if (!p->rt && d2d()) {
    d2d()->CreateHwndRenderTarget(D2D1::RenderTargetProperties(),
                                  D2D1::HwndRenderTargetProperties(hwnd, size),
                                  p->rt.GetAddressOf());
  }
  if (p->rt) {
    UINT dx = 96, dy = 96;
    const auto monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    nova_win::GetDpiForMonitorCompat(monitor, MDT_EFFECTIVE_DPI, &dx, &dy);
    const auto hr =
        draw_preview(hwnd, *p, p->rt.Get(), size, dy ? dy / 96. : 1.);
    if (hr == D2DERR_RECREATE_TARGET) {
      p->rt.Reset();
      InvalidateRect(hwnd, NULL, FALSE);
    }
  }
  EndPaint(hwnd, &ps);
}

LRESULT CALLBACK preview_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  switch (msg) {
    case WM_NCCREATE: {
      auto* p = new Preview();
      SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)p);
      break;
    }
    case weasel::NovaRenderer::kSkinReady: {
      Preview* p = preview_of(hwnd);
      if (p && (p->tree.SkinReady() || p->list.SkinReady()))
        InvalidateRect(hwnd, NULL, FALSE);
      return 0;
    }
    case WM_ERASEBKGND:
      return 1;
    case WM_PAINT:
      if (Preview* p = preview_of(hwnd)) {
        paint_preview(hwnd, p);
        return 0;
      }
      break;
    case WM_SIZE:
      InvalidateRect(hwnd, NULL, FALSE);
      return 0;
    case WM_NCDESTROY:
      delete preview_of(hwnd);
      SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
      break;
  }
  return DefWindowProcW(hwnd, msg, wp, lp);
}

// ---- 控件小工具 ----

struct Maker {
  HWND parent;
  const Fonts* fonts;
  int px(int dip) const { return MulDiv(dip, fonts->dpi, 96); }
  HWND make(const wchar_t* cls,
            const wchar_t* text,
            DWORD style,
            int x,
            int y,
            int w,
            int h,
            int id = 0,
            bool bold = false,
            DWORD ex = 0) const {
    HWND c = CreateWindowExW(ex, cls, text, WS_CHILD | WS_VISIBLE | style,
                             px(x), px(y), px(w), px(h), parent,
                             (HMENU)(INT_PTR)id, g_inst, NULL);
    SendMessageW(c, WM_SETFONT, (WPARAM)(bold ? fonts->bold : fonts->normal),
                 TRUE);
    return c;
  }
};

// 文字在给定宽度里折行后的高度（逻辑单位）。
int text_height(const Fonts& fonts, const std::wstring& text, int width) {
  if (text.empty())
    return 0;
  HDC dc = GetDC(NULL);
  HGDIOBJ old = SelectObject(dc, fonts.normal);
  RECT r = {0, 0, MulDiv(width, fonts.dpi, 96), 0};
  DrawTextW(dc, text.c_str(), (int)text.size(), &r,
            DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX);
  SelectObject(dc, old);
  ReleaseDC(NULL, dc);
  return MulDiv(r.bottom, 96, fonts.dpi) + 2;
}

std::wstring choice_name(const std::wstring& choice) {
  if (choice == L"dark")
    return L"深色";
  if (choice == L"light")
    return L"浅色";
  if (choice == L"invert")
    return L"反色";
  if (choice == L"underline")
    return L"下划线";
  if (choice == L"dashed")
    return L"虚线框";
  if (choice == L"solid")
    return L"无虚线";
  return choice;
}

std::vector<std::wstring> split_choices(const char* choices) {
  std::vector<std::wstring> out;
  std::wstring all = nova_theme::wide(choices);
  size_t start = 0;
  while (start <= all.size()) {
    size_t end = all.find(L',', start);
    if (end == std::wstring::npos)
      end = all.size();
    if (end > start)
      out.push_back(all.substr(start, end - start));
    start = end + 1;
  }
  return out;
}

COLORREF parse_color(const std::wstring& hex) {
  std::wstring d = hex;
  if (!d.empty() && d[0] == L'#')
    d = d.substr(1);
  if (d.size() != 6 && d.size() != 8)
    return RGB(0, 0, 0);
  unsigned long v = wcstoul(d.substr(0, 6).c_str(), nullptr, 16);
  return RGB((v >> 16) & 0xff, (v >> 8) & 0xff, v & 0xff);
}

std::wstring format_color(COLORREF c) {
  wchar_t buf[16];
  swprintf_s(buf, L"#%02x%02x%02x", GetRValue(c), GetGValue(c), GetBValue(c));
  return buf;
}

std::wstring format_number(double v) {
  v = std::round(v * 100) / 100;
  wchar_t buf[32];
  swprintf_s(buf, L"%g", v);
  return buf;
}

// ---- 编辑器 ----

struct FieldRow {
  NovaUIThemeField field;
  std::string key;
  HWND control = NULL;  // 滑块 / 下拉 / 颜色按钮 / 输入框
  HWND value = NULL;    // 数字和颜色旁边显示当前值
  HWND pick = NULL;     // 字体的「选…」
  std::vector<std::wstring> choices;
};

struct Editor {
  HWND hwnd = NULL;
  HWND fields = NULL;  // 左边可滚动的字段列表
  HWND preview = NULL;
  HWND problems = NULL;
  HWND path = NULL;
  HWND notify = NULL;  // 存好以后通知的窗口（设置窗口）
  Fonts fonts;
  nova_theme::ThemePtr theme;
  std::wstring id;
  std::vector<FieldRow> rows;
  std::set<HWND> notes;
  int content_height = 0;  // 字段列表总高，像素
  int scroll = 0;          // 像素
  bool syncing = false;    // 程序在改控件，忽略控件发来的通知
  COLORREF custom[16] = {};
};

Editor* g_editor = nullptr;

int epx(int dip) {
  return MulDiv(dip, g_editor->fonts.dpi, 96);
}

void refresh_problems() {
  Editor& e = *g_editor;
  const auto list = lines(nova_ui_theme_check(e.theme.get()));
  std::wstring text;
  if (list.empty()) {
    text = L"✓ 颜色都看得清。";
  } else {
    for (const auto& line : list)
      text += L"⚠ " + line + L"\r\n";
  }
  SetWindowTextW(e.problems, text.c_str());
  InvalidateRect(e.problems, NULL, TRUE);
}

void sync_row(FieldRow& r) {
  Editor& e = *g_editor;
  const std::wstring v = get(e.theme.get(), r.key.c_str());
  e.syncing = true;
  switch (r.field.kind) {
    case NOVA_THEME_NUMBER: {
      double d = _wtof(v.c_str());
      const double step = r.field.step > 0 ? r.field.step : 1;
      SendMessageW(r.control, TBM_SETPOS, TRUE,
                   (LPARAM)std::lround((d - r.field.min) / step));
      SetWindowTextW(r.value, v.c_str());
      break;
    }
    case NOVA_THEME_CHOICE: {
      int sel = -1;
      for (size_t i = 0; i < r.choices.size(); ++i)
        if (r.choices[i] == v)
          sel = (int)i;
      ComboBox_SetCurSel(r.control, sel);
      break;
    }
    case NOVA_THEME_COLOR:
      SetWindowTextW(r.value, v.c_str());
      InvalidateRect(r.control, NULL, TRUE);
      break;
    default: {
      wchar_t buf[512];
      GetWindowTextW(r.control, buf, 512);
      if (v != buf)
        SetWindowTextW(r.control, v.c_str());
      break;
    }
  }
  e.syncing = false;
}

void set_value(FieldRow& r, const std::wstring& value) {
  Editor& e = *g_editor;
  if (get(e.theme.get(), r.key.c_str()) == value)
    return;
  nova_ui_theme_set(e.theme.get(), r.key.c_str(),
                    nova_theme::utf8(value).c_str());
  sync_row(r);
  set_preview_theme(e.preview, e.theme);
  refresh_problems();
}

void scroll_to(int pos) {
  Editor& e = *g_editor;
  RECT rc;
  GetClientRect(e.fields, &rc);
  const int max_pos = (std::max)(0, e.content_height - (int)rc.bottom);
  pos = (std::max)(0, (std::min)(pos, max_pos));
  const int dy = e.scroll - pos;
  if (dy == 0)
    return;
  e.scroll = pos;
  ScrollWindowEx(e.fields, 0, dy, NULL, NULL, NULL, NULL,
                 SW_SCROLLCHILDREN | SW_INVALIDATE | SW_ERASE);
  SetScrollPos(e.fields, SB_VERT, pos, TRUE);
}

void update_scrollbar() {
  Editor& e = *g_editor;
  RECT rc;
  GetClientRect(e.fields, &rc);
  SCROLLINFO si = {sizeof(si), SIF_RANGE | SIF_PAGE | SIF_POS};
  si.nMin = 0;
  si.nMax = e.content_height;
  si.nPage = rc.bottom;
  si.nPos = e.scroll;
  SetScrollInfo(e.fields, SB_VERT, &si, TRUE);
}

void build_fields() {
  Editor& e = *g_editor;
  Maker m{e.fields, &e.fonts};
  int count = 0;
  const NovaUIThemeField* fields = nova_ui_theme_fields(&count);
  const int x = 16, label_w = 96, control_x = x + label_w + 10, control_w = 280;
  int y = 12;
  std::string group;
  e.rows.reserve(count);
  for (int i = 0; i < count; ++i) {
    const NovaUIThemeField& f = fields[i];
    if (group != f.group) {
      group = f.group;
      y += group.empty() || i == 0 ? 0 : 10;
      m.make(L"STATIC", nova_theme::wide(f.group).c_str(), SS_LEFT, x, y, 380,
             22, 0, true);
      y += 28;
    }
    FieldRow r;
    r.field = f;
    r.key = f.key;
    const int id = IDC_FIELD + i * 2;
    const auto label = r.key == "font/face"   ? L"中文字体"
                       : r.key == "font/mono" ? L"英文字体"
                                              : nova_theme::wide(f.label);
    m.make(L"STATIC", label.c_str(), SS_LEFT, x, y + 3, label_w, 20);
    switch (f.kind) {
      case NOVA_THEME_NUMBER: {
        r.control =
            m.make(TRACKBAR_CLASSW, L"", TBS_HORZ | TBS_NOTICKS | WS_TABSTOP,
                   control_x, y, control_w - 52, 26, id);
        const double step = f.step > 0 ? f.step : 1;
        SendMessageW(r.control, TBM_SETRANGEMIN, FALSE, 0);
        SendMessageW(r.control, TBM_SETRANGEMAX, TRUE,
                     (LPARAM)std::lround((f.max - f.min) / step));
        r.value = m.make(L"STATIC", L"", SS_RIGHT, control_x + control_w - 48,
                         y + 3, 48, 20);
        break;
      }
      case NOVA_THEME_CHOICE: {
        r.control = m.make(WC_COMBOBOXW, L"",
                           CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP,
                           control_x, y, 160, 200, id);
        r.choices = split_choices(f.choices);
        for (const auto& c : r.choices)
          ComboBox_AddString(r.control, choice_name(c).c_str());
        break;
      }
      case NOVA_THEME_COLOR:
        r.control = m.make(L"BUTTON", L"", BS_OWNERDRAW | WS_TABSTOP, control_x,
                           y, 44, 24, id);
        r.value =
            m.make(L"STATIC", L"", SS_LEFT, control_x + 54, y + 3, 120, 20);
        break;
      default: {
        const bool font = r.key.rfind("font/", 0) == 0;
        r.control = m.make(WC_EDITW, L"", ES_AUTOHSCROLL | WS_TABSTOP,
                           control_x, y, font ? control_w - 60 : control_w, 24,
                           id, false, WS_EX_CLIENTEDGE);
        if (font)
          r.pick = m.make(L"BUTTON", L"选…", BS_PUSHBUTTON | WS_TABSTOP,
                          control_x + control_w - 52, y, 52, 24, id + 1);
        break;
      }
    }
    y += 30;
    const std::wstring note =
        r.key == "font/mono" ? L"英文、拼音与序号。留空沿用默认字体。"
        : r.key == "font/face" ? L"中文与正文中的其他文字。留空使用系统字体。"
                               : nova_theme::wide(f.note);
    if (!note.empty()) {
      const int h = text_height(e.fonts, note, control_w);
      HWND n = m.make(L"STATIC", note.c_str(), SS_LEFT | SS_NOPREFIX, control_x,
                      y - 4, control_w, h);
      e.notes.insert(n);
      y += h + 2;
    }
    e.rows.push_back(r);
  }
  for (auto& r : e.rows)
    sync_row(r);
  e.content_height = epx(y + 12);
  update_scrollbar();
}

FieldRow* row_of(int id) {
  const int i = (id - IDC_FIELD) / 2;
  if (id < IDC_FIELD || i >= (int)g_editor->rows.size())
    return nullptr;
  return &g_editor->rows[i];
}

void pick_color(FieldRow& r) {
  Editor& e = *g_editor;
  CHOOSECOLORW cc = {sizeof(cc)};
  cc.hwndOwner = e.hwnd;
  cc.rgbResult = parse_color(get(e.theme.get(), r.key.c_str()));
  cc.lpCustColors = e.custom;
  cc.Flags = CC_FULLOPEN | CC_RGBINIT;
  if (ChooseColorW(&cc))
    set_value(r, format_color(cc.rgbResult));
}

void pick_font(FieldRow& r) {
  Editor& e = *g_editor;
  LOGFONTW lf = {};
  const std::wstring cur = get(e.theme.get(), r.key.c_str());
  wcsncpy_s(lf.lfFaceName, cur.substr(0, cur.find(L',')).c_str(),
            LF_FACESIZE - 1);
  CHOOSEFONTW cf = {sizeof(cf)};
  cf.hwndOwner = e.hwnd;
  cf.lpLogFont = &lf;
  cf.Flags = CF_SCREENFONTS | CF_NOSIZESEL | CF_NOSTYLESEL | CF_NOVERTFONTS |
             (cur.empty() ? 0 : CF_INITTOLOGFONTSTRUCT);
  if (ChooseFontW(&cf))
    set_value(r, lf.lfFaceName);
}

void draw_swatch(const DRAWITEMSTRUCT* d) {
  FieldRow* r = row_of((int)d->CtlID);
  if (!r)
    return;
  const COLORREF c = parse_color(get(g_editor->theme.get(), r->key.c_str()));
  RECT rc = d->rcItem;
  FillRect(d->hDC, &rc, GetSysColorBrush(COLOR_BTNFACE));
  DrawEdge(d->hDC, &rc,
           (d->itemState & ODS_SELECTED) ? EDGE_SUNKEN : EDGE_RAISED, BF_RECT);
  InflateRect(&rc, -4, -4);
  HBRUSH b = CreateSolidBrush(c);
  FillRect(d->hDC, &rc, b);
  DeleteObject(b);
  FrameRect(d->hDC, &rc, GetSysColorBrush(COLOR_GRAYTEXT));
  if (d->itemState & ODS_FOCUS) {
    RECT f = d->rcItem;
    InflateRect(&f, -2, -2);
    DrawFocusRect(d->hDC, &f);
  }
}

LRESULT CALLBACK fields_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  Editor* e = g_editor;
  switch (msg) {
    case WM_VSCROLL: {
      if (!e)
        break;
      SCROLLINFO si = {sizeof(si), SIF_ALL};
      GetScrollInfo(hwnd, SB_VERT, &si);
      int pos = e->scroll;
      switch (LOWORD(wp)) {
        case SB_LINEUP:
          pos -= epx(30);
          break;
        case SB_LINEDOWN:
          pos += epx(30);
          break;
        case SB_PAGEUP:
          pos -= (int)si.nPage;
          break;
        case SB_PAGEDOWN:
          pos += (int)si.nPage;
          break;
        case SB_THUMBTRACK:
        case SB_THUMBPOSITION:
          pos = si.nTrackPos;
          break;
        case SB_TOP:
          pos = 0;
          break;
        case SB_BOTTOM:
          pos = e->content_height;
          break;
      }
      scroll_to(pos);
      return 0;
    }
    case WM_MOUSEWHEEL:
      if (e)
        scroll_to(e->scroll -
                  MulDiv(GET_WHEEL_DELTA_WPARAM(wp), epx(90), WHEEL_DELTA));
      return 0;
    case WM_SIZE:
      if (e) {
        update_scrollbar();
        scroll_to(e->scroll);
      }
      return 0;
    case WM_HSCROLL: {
      if (!e || e->syncing)
        break;
      HWND bar = (HWND)lp;
      for (auto& r : e->rows) {
        if (r.control != bar)
          continue;
        const double step = r.field.step > 0 ? r.field.step : 1;
        const LRESULT pos = SendMessageW(bar, TBM_GETPOS, 0, 0);
        set_value(r, format_number(r.field.min + pos * step));
        break;
      }
      return 0;
    }
    case WM_COMMAND: {
      if (!e || e->syncing)
        break;
      const int id = LOWORD(wp);
      FieldRow* r = row_of(id);
      if (!r)
        break;
      const bool is_pick = (id - IDC_FIELD) % 2 == 1;
      const int code = HIWORD(wp);
      if (is_pick) {
        if (code == BN_CLICKED)
          pick_font(*r);
      } else if (r->field.kind == NOVA_THEME_COLOR && code == BN_CLICKED) {
        pick_color(*r);
      } else if (r->field.kind == NOVA_THEME_CHOICE && code == CBN_SELCHANGE) {
        const int sel = ComboBox_GetCurSel(r->control);
        if (sel >= 0 && sel < (int)r->choices.size())
          set_value(*r, r->choices[sel]);
      } else if (r->field.kind == NOVA_THEME_TEXT && code == EN_CHANGE) {
        wchar_t buf[512];
        GetWindowTextW(r->control, buf, 512);
        // 打字时不回写输入框，免得光标跳到开头。
        e->syncing = true;
        nova_ui_theme_set(e->theme.get(), r->key.c_str(),
                          nova_theme::utf8(std::wstring(buf)).c_str());
        e->syncing = false;
        set_preview_theme(e->preview, e->theme);
        refresh_problems();
      }
      return 0;
    }
    case WM_DRAWITEM:
      draw_swatch((const DRAWITEMSTRUCT*)lp);
      return TRUE;
    case WM_CTLCOLORSTATIC: {
      HDC dc = (HDC)wp;
      SetBkMode(dc, TRANSPARENT);
      if (e && e->notes.count((HWND)lp))
        SetTextColor(dc, GetSysColor(COLOR_GRAYTEXT));
      return (LRESULT)GetSysColorBrush(COLOR_WINDOW);
    }
  }
  return DefWindowProcW(hwnd, msg, wp, lp);
}

void close_editor() {
  if (g_editor && g_editor->hwnd)
    DestroyWindow(g_editor->hwnd);
}

void save_editor() {
  Editor& e = *g_editor;
  const fs::path path = user_path(e.id);
  if (!save_theme(e.theme.get(), path)) {
    MessageBoxW(e.hwnd, path.c_str(), L"存不了主题文件", MB_OK | MB_ICONERROR);
    return;
  }
  if (e.notify)
    SendMessageW(e.notify, WM_NOVA_THEMES_CHANGED, 0, 0);
  close_editor();
}

void layout_editor() {
  Editor& e = *g_editor;
  RECT rc;
  GetClientRect(e.hwnd, &rc);
  const int left_w = epx(440);
  MoveWindow(e.fields, 0, 0, left_w, rc.bottom, TRUE);
  const int x = left_w + epx(16);
  const int w = rc.right - x - epx(16);
  int y = epx(12);
  // 标题「预览」是第一个子窗口之后建的静态文字，这里只排预览以下的东西。
  y += epx(28);
  MoveWindow(e.preview, x, y, w, epx(230), TRUE);
  y += epx(242);
  MoveWindow(e.problems, x, y, w, epx(96), TRUE);
  y += epx(104);
  MoveWindow(e.path, x, y, w, epx(40), TRUE);
  HWND save = GetDlgItem(e.hwnd, IDC_SAVE);
  HWND cancel = GetDlgItem(e.hwnd, IDC_CANCEL);
  const int by = rc.bottom - epx(44);
  MoveWindow(save, rc.right - epx(16 + 120), by, epx(120), epx(30), TRUE);
  MoveWindow(cancel, rc.right - epx(16 + 120 + 10 + 90), by, epx(90), epx(30),
             TRUE);
}

LRESULT CALLBACK editor_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  switch (msg) {
    case WM_SIZE:
      if (g_editor && g_editor->fields)
        layout_editor();
      return 0;
    case WM_GETMINMAXINFO: {
      auto* mm = (MINMAXINFO*)lp;
      if (g_editor) {
        mm->ptMinTrackSize.x = epx(820);
        mm->ptMinTrackSize.y = epx(560);
      }
      return 0;
    }
    case WM_COMMAND:
      if (LOWORD(wp) == IDC_SAVE || LOWORD(wp) == IDOK) {
        save_editor();
        return 0;
      }
      if (LOWORD(wp) == IDC_CANCEL || LOWORD(wp) == IDCANCEL) {
        close_editor();
        return 0;
      }
      break;
    case WM_CTLCOLORSTATIC: {
      HDC dc = (HDC)wp;
      SetBkMode(dc, TRANSPARENT);
      if (g_editor && (HWND)lp == g_editor->problems &&
          nova_ui_theme_check(g_editor->theme.get())[0])
        SetTextColor(dc, RGB(0xc2, 0x41, 0x0c));
      else if (g_editor && (HWND)lp == g_editor->path)
        SetTextColor(dc, GetSysColor(COLOR_GRAYTEXT));
      return (LRESULT)GetSysColorBrush(COLOR_BTNFACE);
    }
    case WM_CLOSE:
      close_editor();
      return 0;
    case WM_DESTROY:
      if (g_editor) {
        HWND owner = g_editor->notify;
        delete g_editor;
        g_editor = nullptr;
        if (owner) {
          EnableWindow(owner, TRUE);
          SetForegroundWindow(owner);
        }
      }
      return 0;
  }
  return DefWindowProcW(hwnd, msg, wp, lp);
}

// 打开编辑器。theme 是一份拷贝，存之前不影响正在用的主题。
void open_editor(HWND owner,
                 const Fonts& fonts,
                 nova_theme::ThemePtr theme,
                 const std::wstring& id) {
  if (g_editor) {
    SetForegroundWindow(g_editor->hwnd);
    return;
  }
  g_editor = new Editor();
  Editor& e = *g_editor;
  e.fonts = fonts;
  e.theme = std::move(theme);
  e.id = id;
  e.notify = owner;
  for (auto& c : e.custom)
    c = RGB(255, 255, 255);

  RECT r = {0, 0, epx(900), epx(640)};
  const DWORD style = WS_OVERLAPPEDWINDOW & ~WS_MAXIMIZEBOX;
  AdjustWindowRectEx(&r, style, FALSE, WS_EX_DLGMODALFRAME);
  RECT o;
  GetWindowRect(owner, &o);
  e.hwnd =
      CreateWindowExW(WS_EX_DLGMODALFRAME, kEditorClass, L"编辑主题", style,
                      o.left + epx(30), o.top + epx(30), r.right - r.left,
                      r.bottom - r.top, owner, NULL, g_inst, NULL);
  if (!e.hwnd) {
    delete g_editor;
    g_editor = nullptr;
    return;
  }
  e.fields = CreateWindowExW(
      0, kFieldsClass, L"",
      WS_CHILD | WS_VISIBLE | WS_VSCROLL | WS_CLIPCHILDREN | WS_TABSTOP, 0, 0,
      epx(440), epx(640), e.hwnd, NULL, g_inst, NULL);
  SetWindowLongPtrW(
      e.fields, GWL_EXSTYLE,
      GetWindowLongPtrW(e.fields, GWL_EXSTYLE) | WS_EX_CONTROLPARENT);
  Maker m{e.hwnd, &e.fonts};
  m.make(L"STATIC", L"预览", SS_LEFT, 456, 12, 200, 22, 0, true);
  e.preview = CreateWindowExW(0, kPreviewClass, L"", WS_CHILD | WS_VISIBLE, 0,
                              0, 10, 10, e.hwnd, NULL, g_inst, NULL);
  e.problems = m.make(L"STATIC", L"", SS_LEFT | SS_NOPREFIX, 0, 0, 10, 10);
  const std::wstring where =
      L"存在设置文件夹的 nova_themes\\" + e.id + L".yaml。";
  e.path =
      m.make(L"STATIC", where.c_str(), SS_LEFT | SS_NOPREFIX, 0, 0, 10, 10);
  m.make(L"BUTTON", L"取消", BS_PUSHBUTTON | WS_TABSTOP, 0, 0, 10, 10,
         IDC_CANCEL);
  m.make(L"BUTTON", L"保存主题", BS_DEFPUSHBUTTON | WS_TABSTOP, 0, 0, 10, 10,
         IDC_SAVE);

  build_fields();
  set_preview_theme(e.preview, e.theme);
  refresh_problems();
  layout_editor();
  EnableWindow(owner, FALSE);
  ShowWindow(e.hwnd, SW_SHOW);
  SetForegroundWindow(e.hwnd);
}

// ---- 外观页 ----

struct Page {
  HWND parent = NULL;
  Fonts fonts;
  HWND theme = NULL, light = NULL, dark = NULL;
  HWND light_label = NULL, dark_label = NULL;
  HWND preview = NULL, active = NULL, caption = NULL;
  HWND apply = NULL, revert = NULL, edit = NULL, remove = NULL;
  HWND message = NULL;
  std::vector<Entry> entries;
  std::vector<std::wstring> light_ids, dark_ids;
  Choices saved, draft;
  bool preview_dark = false;
  DWORD generation = 0;
};

Page g_page;

std::wstring shown_id() {
  return g_page.draft.shown(g_page.preview_dark).id;
}

const Entry* entry_of(const std::wstring& id) {
  for (const Entry& e : g_page.entries)
    if (e.id == id)
      return &e;
  return nullptr;
}

void message(const std::wstring& text) {
  SetWindowTextW(g_page.message, text.c_str());
}

bool changed() {
  const auto& p = g_page;
  return !(p.draft.main == p.saved.main) ||
         (p.draft.automatic() && (!(p.draft.light == p.saved.light) ||
                                  !(p.draft.dark == p.saved.dark)));
}

nova_theme::ThemePtr read_theme(const Entry* e) {
  return nova_theme::ThemePtr(
      e ? nova_ui_theme_load(nova_theme::utf8(e->path).c_str()) : nullptr,
      nova_theme::ThemeDeleter());
}

// 同深浅的主题排在前面。下拉框的选择只更新草稿，不写注册表。
void fill_side(HWND combo,
               std::vector<std::wstring>* ids,
               bool dark,
               const std::wstring& current) {
  ComboBox_ResetContent(combo);
  ids->clear();
  int sel = -1;
  for (int pass = 0; pass < 2; ++pass) {
    for (const Entry& e : g_page.entries) {
      if ((e.dark == dark) != (pass == 0))
        continue;
      if (e.id == current)
        sel = (int)ids->size();
      ComboBox_AddString(combo, e.label.c_str());
      ids->push_back(e.id);
    }
  }
  ComboBox_SetCurSel(combo, sel);
}

void show_preview() {
  Page& p = g_page;
  const bool automatic = p.draft.automatic();
  for (HWND c : {p.light, p.dark, p.light_label, p.dark_label})
    EnableWindow(c, automatic);
  const Entry* e = entry_of(shown_id());
  auto theme = read_theme(e);
  const bool valid = e && theme && e->choice() == p.draft.shown(p.preview_dark);
  const bool dirty = changed();
  EnableWindow(p.apply, dirty && valid);
  EnableWindow(p.revert, dirty || (automatic && p.preview_dark !=
                                                    nova_theme::system_dark()));
  EnableWindow(p.edit, valid && e->plugin_path.empty());
  EnableWindow(p.remove, valid && e->user);
  SetWindowTextW(p.remove, e && e->overrides_builtin ? L"恢复自带" : L"删除");
  std::wstring caption =
      automatic ? (p.preview_dark ? L"深色预览" : L"浅色预览") : L"候选窗预览";
  if (dirty)
    caption += L"  ·  尚未应用";
  if (valid && e->static_skin) {
    std::error_code ec;
    if (!fs::is_regular_file(nova_theme::renderer_path(), ec))
      caption += L"  ·  未安装图片组件，显示基础样式";
    else
      caption += L"  ·  32 位应用和 GDI 显示基础样式";
  }
  SetWindowTextW(p.caption, caption.c_str());
  set_preview_theme(p.preview,
                    valid ? std::move(theme) : nova_theme::wrap(nullptr),
                    valid && e->static_skin ? e->path : fs::path());
  if (!valid)
    message(L"主题不可用，预览显示默认样式。请选择其他主题。");
}

void show_choices() {
  Page& p = g_page;
  const auto* active = entry_of(nova_theme::current_id());
  const bool matches =
      active && nova_theme::paths_equal(active->path.native(),
                                        nova_theme::current_path().native());
  std::wstring status = L"当前生效    ";
  if (p.saved.automatic())
    status += nova_theme::system_dark() ? L"跟随系统 · 深色 · "
                                        : L"跟随系统 · 浅色 · ";
  status += matches ? active->label : L"默认样式";
  SetWindowTextW(p.active, status.c_str());

  ComboBox_ResetContent(p.theme);
  ComboBox_AddString(p.theme, L"跟随系统");
  int index = p.draft.automatic() ? 0 : -1;
  for (const auto& e : p.entries) {
    int row = ComboBox_AddString(p.theme, e.label.c_str());
    if (e.id == p.draft.main.id)
      index = row;
  }
  ComboBox_SetCurSel(p.theme, index);
  fill_side(p.light, &p.light_ids, false, p.draft.light.id);
  fill_side(p.dark, &p.dark_ids, true, p.draft.dark.id);
  show_preview();
}

// When a plugin changes in the other window, keep unrelated pending edits.
// Never transfer a pending selection to a different package with the same ID.
void refresh_page(bool reset = false) {
  Page& p = g_page;
  p.generation = nova::plugins_gen();
  p.entries = list_themes();
  auto saved = Choices::read();
  // Older settings can store only the verified plugin directory, or only
  // the per-slot fallback. Match the resolver without rewriting either one.
  for (Choice* c : {&saved.main, &saved.light, &saved.dark}) {
    if (const auto* entry = entry_of(c->id)) {
      const auto resolved = nova_theme::path_of(c->id);
      if (nova_theme::paths_equal(resolved.native(), entry->path.native()))
        *c = entry->choice();
    }
  }
  bool lost = false;
  auto sync = [&](Choice& draft, const Choice& old, const Choice& current) {
    const Entry* entry = entry_of(draft.id);
    if (reset || draft == old) {
      draft = current;
    } else if (draft.id != nova_theme::kAuto &&
               (!entry || !(entry->choice() == draft))) {
      lost = true;
      draft = current;
    }
  };
  sync(p.draft.main, p.saved.main, saved.main);
  sync(p.draft.light, p.saved.light, saved.light);
  sync(p.draft.dark, p.saved.dark, saved.dark);
  p.saved = saved;
  if (reset || lost || !changed())
    p.preview_dark = nova_theme::system_dark();
  message(lost ? L"待选主题已不可用，已取消该项预览。" : L"");
  show_choices();
}

void apply_preview() {
  Page& p = g_page;
  if (!changed())
    return;
  // A theme may have been disabled, removed or replaced while the page was
  // open.
  const auto fresh = list_themes();
  auto available = [&](const Choice& c) {
    const auto* old = entry_of(c.id);
    for (const auto& e : fresh)
      if (old && e.choice() == c && e.path == old->path)
        return bool(read_theme(&e));
    return false;
  };
  if (p.draft.automatic()
          ? (!available(p.draft.light) || !available(p.draft.dark))
          : !available(p.draft.main)) {
    refresh_page();
    message(L"应用失败。主题已变更或不可用，请重新选择。");
    return;
  }
  if (!apply_choices(p.draft)) {
    message(L"应用失败。无法保存外观设置，已保留原主题。");
    return;
  }
  nova_theme::notify_change(p.parent);
  refresh_page(true);
  message(L"已应用。");
}

void preview_saved(const std::wstring& id) {
  refresh_page();
  if (const auto* entry = entry_of(id)) {
    auto& p = g_page;
    if (p.draft.automatic())
      (p.preview_dark ? p.draft.dark : p.draft.light) = entry->choice();
    else
      p.draft.main = entry->choice();
    show_choices();
    message(changed() ? L"已保存主题。点击「应用」切换外观。"
                      : L"已保存主题。");
  }
}

void edit_current(bool duplicate) {
  const std::wstring id = shown_id();
  auto selected = read_theme(entry_of(id));
  if (!selected)
    return;
  nova_theme::ThemePtr theme =
      nova_theme::wrap(nova_ui_theme_copy(selected.get()));
  std::wstring target = id;
  // Saving an edit under the live ID would immediately replace the theme on
  // disk. Keep the original available until the user applies the new one.
  if (duplicate || nova_theme::current_id() == id) {
    const std::wstring name = get(theme.get(), "name");
    nova_ui_theme_set(theme.get(), "name",
                      nova_theme::utf8(name + L" 副本").c_str());
    nova_ui_theme_set(theme.get(), "author", "");
    target = free_id(L"custom");
  }
  open_editor(g_page.parent, g_page.fonts, theme, target);
}

void remove_current() {
  const Entry* e = entry_of(shown_id());
  if (!e || !e->user)
    return;
  const Entry entry = *e;
  const std::wstring title =
      entry.overrides_builtin ? L"把「" + entry.name + L"」恢复成自带的样子？"
                              : L"删除主题「" + entry.name + L"」？";
  const std::wstring body = title +
                            L"\r\n\r\n会删掉设置文件夹里的 nova_themes\\" +
                            entry.id + L".yaml。";
  if (MessageBoxW(g_page.parent, body.c_str(), L"Nova 星语",
                  MB_OKCANCEL | MB_ICONQUESTION) != IDOK)
    return;
  std::error_code ec;
  fs::remove(nova_theme::user_dir() / (entry.id + L".yaml"), ec);
  if (ec) {
    message(L"删除失败，无法移除主题文件。");
    return;
  }
  if (nova_theme::selection() == entry.id && !entry.overrides_builtin)
    nova_theme::set_selection(nova_theme::kAuto);
  if (!entry.overrides_builtin) {
    if (nova_theme::light_id() == entry.id)
      nova_theme::set_light_id(L"light");
    if (nova_theme::dark_id() == entry.id)
      nova_theme::set_dark_id(L"dark");
  }
  nova_theme::notify_change(g_page.parent);
  refresh_page();
}

void import_theme() {
  wchar_t file[MAX_PATH] = {0};
  OPENFILENAMEW of = {sizeof(of)};
  of.hwndOwner = g_page.parent;
  of.lpstrFilter =
      L"Nova 星语主题 (*.yaml;*.yml)\0*.yaml;*.yml\0所有文件\0*.*\0";
  of.lpstrFile = file;
  of.nMaxFile = MAX_PATH;
  of.lpstrTitle = L"选一个 Nova 星语的主题文件（.yaml）";
  of.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
  if (!GetOpenFileNameW(&of))
    return;
  const fs::path src(file);
  nova_theme::ThemePtr theme(nova_ui_theme_load(nova_theme::utf8(src).c_str()),
                             nova_theme::ThemeDeleter());
  if (!theme) {
    message(L"读不了 " + src.filename().wstring() + L"。");
    return;
  }
  const std::wstring id = free_id(src.stem().wstring());
  if (!save_theme(theme.get(), user_path(id))) {
    message(L"存不了主题文件：" + user_path(id).wstring());
    return;
  }
  preview_saved(id);
  const size_t skipped = lines(nova_ui_theme_problems(theme.get())).size();
  std::wstring text =
      L"已导入「" + get(theme.get(), "name") + L"」。点击「应用」切换外观。";
  if (skipped)
    text += L"跳过了 " + std::to_wstring(skipped) + L" 行不认识的设置。";
  message(text);
}

void export_theme() {
  const std::wstring id = shown_id();
  wchar_t file[MAX_PATH] = {0};
  wcsncpy_s(file, (id + L".yaml").c_str(), MAX_PATH - 1);
  OPENFILENAMEW of = {sizeof(of)};
  of.hwndOwner = g_page.parent;
  of.lpstrFilter = L"Nova 星语主题 (*.yaml)\0*.yaml\0";
  of.lpstrFile = file;
  of.nMaxFile = MAX_PATH;
  of.lpstrDefExt = L"yaml";
  of.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
  if (!GetSaveFileNameW(&of))
    return;
  auto theme = read_theme(entry_of(id));
  message(theme && save_theme(theme.get(), fs::path(file))
              ? L"已导出到 " + std::wstring(file) + L"。"
              : std::wstring(L"导出失败。"));
}

// 设置窗口的子类过程：接编辑器存好以后的通知。
WNDPROC g_parent_proc = nullptr;

LRESULT CALLBACK parent_hook(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  if (msg == WM_NOVA_THEMES_CHANGED && g_editor) {
    preview_saved(g_editor->id);
    nova_theme::notify_change(hwnd);
    return 0;
  }
  if (msg == nova_theme::kThemeChanged) {
    refresh_page();
    return 0;
  }
  if (msg == WM_ACTIVATE && LOWORD(wp) != WA_INACTIVE &&
      g_page.generation != nova::plugins_gen())
    refresh_page();
  if (msg == WM_SETTINGCHANGE && lp &&
      wcscmp((const wchar_t*)lp, L"ImmersiveColorSet") == 0) {
    // 系统换了深浅色，跟随系统时预览跟着换。
    g_page.preview_dark = nova_theme::system_dark();
    show_choices();
  }
  if (msg == WM_NCDESTROY) {
    auto old = g_parent_proc;
    g_parent_proc = nullptr;
    g_page = Page{};
    return CallWindowProcW(old, hwnd, msg, wp, lp);
  }
  if (msg == WM_DPICHANGED) {
    const auto result = CallWindowProcW(g_parent_proc, hwnd, msg, wp, lp);
    auto& p = g_page;
    p.fonts.normal = (HFONT)SendMessageW(p.theme, WM_GETFONT, 0, 0);
    p.fonts.bold = (HFONT)SendMessageW(p.active, WM_GETFONT, 0, 0);
    p.fonts.dpi = HIWORD(wp);
    RECT r{};
    GetWindowRect(p.theme, &r);
    for (HWND c : {p.light, p.dark, p.theme})
      SendMessageW(c, CB_SETDROPPEDWIDTH, r.right - r.left, 0);
    return result;
  }
  return CallWindowProcW(g_parent_proc, hwnd, msg, wp, lp);
}

}  // namespace

void Register(HINSTANCE inst) {
  g_inst = inst;
  INITCOMMONCONTROLSEX icc = {sizeof(icc), ICC_BAR_CLASSES};
  InitCommonControlsEx(&icc);

  WNDCLASSEXW wc = {sizeof(wc)};
  wc.hInstance = inst;
  wc.hCursor = LoadCursor(NULL, IDC_ARROW);

  wc.lpfnWndProc = preview_proc;
  wc.lpszClassName = kPreviewClass;
  RegisterClassExW(&wc);

  wc.lpfnWndProc = fields_proc;
  wc.lpszClassName = kFieldsClass;
  wc.hbrBackground = GetSysColorBrush(COLOR_WINDOW);
  RegisterClassExW(&wc);

  wc.lpfnWndProc = editor_proc;
  wc.lpszClassName = kEditorClass;
  wc.hbrBackground = GetSysColorBrush(COLOR_BTNFACE);
  RegisterClassExW(&wc);
}

void BuildPage(HWND parent,
               const Fonts& fonts,
               int x,
               int y,
               int w,
               std::vector<HWND>* controls,
               std::vector<HWND>* hints) {
  Page& p = g_page;
  p.parent = parent;
  p.fonts = fonts;
  Maker m{parent, &fonts};
  auto keep = [&](HWND h) {
    controls->push_back(h);
    return h;
  };

  p.active = keep(m.make(L"STATIC", L"", SS_NOPREFIX | SS_ENDELLIPSIS, x, y, w,
                         22, 0, true));
  y += 34;
  keep(m.make(L"STATIC", L"预览主题", SS_LEFT, x, y + 4, 60, 20));
  p.theme =
      keep(m.make(WC_COMBOBOXW, L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP,
                  x + 64, y, w - 64, 300, IDC_THEME));
  y += 34;
  p.light_label = keep(m.make(L"STATIC", L"浅色时", SS_LEFT, x, y + 4, 60, 20));
  p.light =
      keep(m.make(WC_COMBOBOXW, L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP,
                  x + 64, y, 188, 300, IDC_LIGHT));
  p.dark_label =
      keep(m.make(L"STATIC", L"深色时", SS_LEFT, x + 272, y + 4, 60, 20));
  p.dark =
      keep(m.make(WC_COMBOBOXW, L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP,
                  x + 336, y, w - 336, 300, IDC_DARK));
  for (HWND c : {p.light, p.dark, p.theme})
    SendMessageW(c, CB_SETDROPPEDWIDTH, m.px(w), 0);
  y += 40;
  p.caption =
      keep(m.make(L"STATIC", L"", SS_LEFT | SS_ENDELLIPSIS, x, y, w - 120, 20));
  keep(m.make(L"BUTTON", L"词块向上展开", BS_AUTOCHECKBOX | WS_TABSTOP,
              x + w - 116, y, 116, 20, IDC_PREVIEW_UP));
  y += 24;
  p.preview = keep(CreateWindowExW(0, kPreviewClass, L"", WS_CHILD | WS_VISIBLE,
                                   m.px(x), m.px(y), m.px(w), m.px(288), parent,
                                   NULL, g_inst, NULL));
  y += 300;
  p.revert = keep(m.make(L"BUTTON", L"取消预览", BS_PUSHBUTTON | WS_TABSTOP,
                         x + w - 196, y, 92, 30, IDC_REVERT));
  p.apply = keep(m.make(L"BUTTON", L"应用", BS_PUSHBUTTON | WS_TABSTOP,
                        x + w - 96, y, 96, 30, IDC_APPLY, true));
  p.message =
      keep(m.make(L"STATIC", L"", SS_LEFT | SS_NOPREFIX, x, y, w - 204, 40));
  y += 52;
  p.edit = keep(m.make(L"BUTTON", L"编辑…", BS_PUSHBUTTON | WS_TABSTOP, x, y,
                       70, 28, IDC_EDIT));
  keep(m.make(L"BUTTON", L"复制成新主题…", BS_PUSHBUTTON | WS_TABSTOP, x + 76,
              y, 112, 28, IDC_DUPLICATE));
  p.remove = keep(m.make(L"BUTTON", L"删除", BS_PUSHBUTTON | WS_TABSTOP,
                         x + 194, y, 76, 28, IDC_REMOVE));
  keep(m.make(L"BUTTON", L"导入…", BS_PUSHBUTTON | WS_TABSTOP, x + w - 150, y,
              72, 28, IDC_IMPORT));
  keep(m.make(L"BUTTON", L"导出…", BS_PUSHBUTTON | WS_TABSTOP, x + w - 72, y,
              72, 28, IDC_EXPORT));
  y += 40;
  HWND about =
      keep(m.make(L"STATIC",
                  L"选择主题只会更新预览。点击「应用」后，候选窗才会切换。\r\n"
                  L"点「编辑…」可选中英文字体。插件请在工坊修改，复制和导出仅保"
                  L"留基础样式。",
                  SS_LEFT, x, y, w, 48));
  if (hints)
    hints->push_back(about);

  if (!g_parent_proc)
    g_parent_proc =
        (WNDPROC)SetWindowLongPtrW(parent, GWLP_WNDPROC, (LONG_PTR)parent_hook);
  refresh_page(true);
}

bool OnCommand(HWND parent, WPARAM wp, LPARAM lp) {
  const int id = LOWORD(wp);
  const int code = HIWORD(wp);
  Page& p = g_page;
  switch (id) {
    case IDC_THEME:
      if (code == CBN_SELCHANGE) {
        const int sel = ComboBox_GetCurSel(p.theme);
        if (sel == 0)
          p.draft.main = {nova_theme::kAuto, L""};
        else if (sel > 0 && sel <= (int)p.entries.size())
          p.draft.main = p.entries[sel - 1].choice();
        p.preview_dark = nova_theme::system_dark();
        message(L"");
        show_preview();
      }
      return true;
    case IDC_LIGHT:
    case IDC_DARK:
      if (code == CBN_SELCHANGE && p.draft.automatic()) {
        const bool light = id == IDC_LIGHT;
        const auto& ids = light ? p.light_ids : p.dark_ids;
        const int sel = ComboBox_GetCurSel(light ? p.light : p.dark);
        if (sel >= 0 && sel < (int)ids.size()) {
          if (const Entry* e = entry_of(ids[sel])) {
            (light ? p.draft.light : p.draft.dark) = e->choice();
            p.preview_dark = !light;
            message(L"");
            show_preview();
          }
        }
      }
      return true;
  }
  if (code != BN_CLICKED)
    return false;
  switch (id) {
    case IDC_PREVIEW_UP:
      if (auto* sample = preview_of(p.preview)) {
        sample->upward =
            IsDlgButtonChecked(parent, IDC_PREVIEW_UP) == BST_CHECKED;
        InvalidateRect(p.preview, nullptr, FALSE);
      }
      return true;
    case IDC_APPLY:
      apply_preview();
      return true;
    case IDC_REVERT:
      refresh_page(true);
      return true;
    case IDC_EDIT:
      edit_current(false);
      return true;
    case IDC_DUPLICATE:
      edit_current(true);
      return true;
    case IDC_REMOVE:
      remove_current();
      return true;
    case IDC_IMPORT:
      import_theme();
      return true;
    case IDC_EXPORT:
      export_theme();
      return true;
  }
  return false;
}

bool PreTranslate(MSG* msg) {
  if (!g_editor || !g_editor->hwnd)
    return false;
  // 滚轮在字段列表上方时滚列表，不让滑块或下拉框吃掉。
  if (msg->message == WM_MOUSEWHEEL) {
    POINT pt = {GET_X_LPARAM(msg->lParam), GET_Y_LPARAM(msg->lParam)};
    HWND under = WindowFromPoint(pt);
    if (under == g_editor->fields || IsChild(g_editor->fields, under)) {
      HWND focus = GetFocus();
      const bool dropped =
          focus && SendMessageW(focus, CB_GETDROPPEDSTATE, 0, 0);
      if (!dropped) {
        SendMessageW(g_editor->fields, WM_MOUSEWHEEL, msg->wParam, msg->lParam);
        return true;
      }
    }
  }
  return IsDialogMessageW(g_editor->hwnd, msg) != FALSE;
}

}  // namespace nova_theme_ui
