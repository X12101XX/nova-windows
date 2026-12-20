#include "stdafx.h"
#include "WeaselTrayIcon.h"
#include <atlstr.h>

// nasty
#include <resource.h>
#include <NovaOptions.h>
#include <NovaDiagLog.h>

static UINT mode_icon[] = {IDI_ZH, IDI_ZH, IDI_EN, IDI_RELOAD, IDI_FULL_SHAPE};
static const WCHAR* mode_label[] = {NULL, /*L"中文"*/ NULL, /*L"西文"*/ NULL,
                                    L"Under maintenance", NULL};
// Nova shows 中/英/全 on the tray icon instead of a tip next to the caret.
static const WCHAR* mode_tip[] = {L"", L" · 中文", L" · 英文", L"",
                                  L" · 中文 · 全角"};

WeaselTrayIcon::WeaselTrayIcon(weasel::UI& ui)
    : m_style(ui.style()),
      m_status(ui.status()),
      m_mode(INITIAL),
      m_schema_zhung_icon(),
      m_schema_ascii_icon(),
      m_disabled(false) {}

void WeaselTrayIcon::CustomizeMenu(HMENU hMenu) {
  nova::check_menu(hMenu);
}

BOOL WeaselTrayIcon::Create(HWND hTargetWnd) {
  HMODULE hModule = GetModuleHandle(NULL);
  CIcon icon;
  icon.LoadIconW(IDI_ZH);
  BOOL bRet =
      CSystemTray::Create(hModule, NULL, WM_WEASEL_TRAY_NOTIFY,
                          get_weasel_ime_name().c_str(), icon, IDR_MENU_POPUP);
  if (hTargetWnd) {
    SetTargetWnd(hTargetWnd);
  }
  if (!m_style.display_tray_icon) {
    RemoveIcon();
  } else {
    AddIcon();
  }
  return bRet;
}

void WeaselTrayIcon::RequestRefresh() {
  RequestRefresh(m_style, m_status);
}

void WeaselTrayIcon::RequestRefresh(const weasel::UIStyle& style,
                                    const weasel::Status& status) {
  std::lock_guard<std::mutex> lock(m_state_mutex);
  if (!m_refresh_enabled) {
    return;
  }
  m_pending_state = WeaselTrayIconState::From(style, status);
  if (m_refresh_pending) {
    return;
  }
  m_refresh_pending = true;
  if (!::PostMessage(GetTargetWnd(), WM_WEASEL_SERVICE_NOTIFY, 0, 0)) {
    m_refresh_pending = false;
  }
}

void WeaselTrayIcon::RequestFontNotice() {
  std::lock_guard<std::mutex> lock(m_state_mutex);
  if (!m_refresh_enabled || m_font_notice_pending)
    return;
  m_font_notice_pending = true;
  if (!m_refresh_pending &&
      !::PostMessage(GetTargetWnd(), WM_WEASEL_SERVICE_NOTIFY, 0, 0))
    m_font_notice_pending = false;
}

LRESULT WeaselTrayIcon::OnTrayNotification(WPARAM id, LPARAM event) {
  if (id == m_tnd.uID && m_font_notice_active) {
    switch (LOWORD(event)) {
      case NIN_BALLOONUSERCLICK:
        m_font_notice_active = false;
        if (open_font_market)
          open_font_market();
        return 0;
      case NIN_BALLOONHIDE:
      case NIN_BALLOONTIMEOUT:
        m_font_notice_active = false;
        return 0;
    }
  }
  return CSystemTray::OnTrayNotification(id, event);
}

void WeaselTrayIcon::ApplyRefresh() {
  bool refresh = false;
  bool notify = false;
  WeaselTrayIconState state;
  {
    std::lock_guard<std::mutex> lock(m_state_mutex);
    if ((!m_refresh_pending && !m_font_notice_pending) || !m_refresh_enabled) {
      return;
    }
    refresh = m_refresh_pending;
    notify = m_font_notice_pending;
    m_font_notice_pending = false;
    state = m_pending_state;
    m_refresh_pending = false;
    m_refresh_in_progress = true;
  }
  // Shell_NotifyIcon 同步等托盘宿主（资源管理器，或 MyDockFinder
  // 之类）处理。慢了记一笔（nova-windows#18）。
  const ULONGLONG started = ::GetTickCount64();
  if (refresh)
    Refresh(state);
  if (notify && !m_disabled && Visible() && !nova::missing_glyph_notified()) {
    m_font_notice_active = !!ShowBalloon(
        L"本机缺少扩展区字体。点击打开插件中心的「扩展字体」分类，"
        L"安装合适的字体后再试。",
        L"Nova 星语：部分生僻字无法显示", NIIF_INFO);
    if (m_font_notice_active)
      nova::set_missing_glyph_notified();
  }
  const ULONGLONG took = ::GetTickCount64() - started;
  if (took > 500)
    nova_diag::Write(nova_diag::Format("tray: refresh took %llu ms", took));
  {
    std::lock_guard<std::mutex> lock(m_state_mutex);
    m_refresh_in_progress = false;
  }
  m_state_cv.notify_all();
}

void WeaselTrayIcon::DisableRefresh() {
  std::unique_lock<std::mutex> lock(m_state_mutex);
  m_refresh_enabled = false;
  m_refresh_pending = false;
  m_state_cv.wait(lock, [this] { return !m_refresh_in_progress; });
}

void WeaselTrayIcon::Refresh(const WeaselTrayIconState& state) {
  if (!state.display_tray_icon &&
      !state.disabled)  // display notification when deploying
  {
    if (m_mode != INITIAL) {
      m_font_notice_active = false;
      RemoveIcon();
      m_mode = INITIAL;
    }
    m_disabled = false;
    return;
  }
  WeaselTrayMode mode = state.disabled     ? DISABLED
                        : state.ascii_mode ? ASCII
                        : state.full_shape ? FULL
                                           : ZHUNG;
  /* change icon, when
          1,mode changed
          2,icon changed
          3,both m_schema_zhung_icon and state.current_zhung_icon empty(for
     initialize) 4,both m_schema_ascii_icon and state.current_ascii_icon
     empty(for initialize)
  */
  if (mode != m_mode || m_schema_zhung_icon != state.current_zhung_icon ||
      m_schema_ascii_icon != state.current_ascii_icon) {
    ShowIcon();
    m_mode = mode;
    m_schema_zhung_icon = state.current_zhung_icon;
    m_schema_ascii_icon = state.current_ascii_icon;
    if (mode == ASCII) {
      if (m_schema_ascii_icon.empty())
        SetIcon(mode_icon[mode]);
      else
        SetIcon(m_schema_ascii_icon.c_str());
    } else if (mode == ZHUNG) {
      if (m_schema_zhung_icon.empty())
        SetIcon(mode_icon[mode]);
      else
        SetIcon(m_schema_zhung_icon.c_str());
    } else
      SetIcon(mode_icon[mode]);
    SetTooltipText((get_weasel_ime_name() + mode_tip[mode]).c_str());

    if (mode_label[mode] && m_disabled == false) {
      CString info;
      info.LoadStringW(IDS_STR_UNDER_MAINTENANCE);
      m_font_notice_active = false;
      ShowBalloon(info, get_weasel_ime_name().c_str());
      m_disabled = true;
    }
    if (m_mode != DISABLED)
      m_disabled = false;
  } else if (!Visible()) {
    ShowIcon();
  }
}
