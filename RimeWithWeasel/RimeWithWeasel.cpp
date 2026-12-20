#include "stdafx.h"
#include <RimeWithWeasel.h>
#include <StringAlgorithm.hpp>
#include <WeaselConstants.h>
#include <WeaselStyleColor.h>
#include <WeaselUtility.h>

#include <cassert>
#include <filesystem>
#include <map>
#include <array>
#include <vector>
#include <regex>
#include <rime_api.h>
#include <NovaOptions.h>
#include <NovaPlugins.h>
#include <NovaWireCodec.h>
#include <dwrite_2.h>
#include <wrl/client.h>

#define TRANSPARENT_COLOR 0x00000000

using namespace weasel;

static RimeApi* rime_api;

// Nova: read the rime properties the Nova candidate panel needs.
// A property that is missing or does not fit the buffer counts as absent
// (librime's strncpy leaves no terminating NUL on overflow).
static bool NovaProperty(RimeSessionId session_id,
                         const char* name,
                         size_t capacity,
                         std::wstring& out) {
  std::vector<char> buffer(capacity, 0);
  if (!rime_api->get_property(session_id, name, buffer.data(), capacity) ||
      buffer[capacity - 1] != 0)
    return false;
  out = string_to_wstring(buffer.data(), CP_UTF8);
  return true;
}

// Nova 繁体输出（会话属性 nova_output，
// 由 mode-switch 这类插件设置）：
// 引擎上屏已在 librime 的 FormatText 里转换；
// 界面显示的词块树、候选、预编辑和前端自己发的上屏在这里转。
// 没设时原样返回。
static std::string NovaOutputConfig(RimeSessionId session_id) {
  char buffer[64] = {0};
  if (!session_id ||
      !rime_api->get_property(session_id, "nova_output", buffer,
                              sizeof(buffer)) ||
      buffer[sizeof(buffer) - 1] != 0)
    return std::string();
  return buffer;
}

static std::string NovaOutputU8(const std::string& config,
                                const std::string& text) {
  if (config.empty() || text.empty())
    return text;
  char* converted = RimeNovaOutputConvert(config.c_str(), text.c_str());
  if (!converted)
    return text;
  std::string out = converted;
  RimeNovaOutputFree(converted);
  return out;
}

static void NovaOutputWide(const std::string& config, std::wstring& text) {
  if (config.empty() || text.empty())
    return;
  text = string_to_wstring(NovaOutputU8(config, wtou8(text)).c_str(), CP_UTF8);
}

// Returns true (and fills `nova`) when the Nova schema is driving this session.
static bool FillNovaData(RimeSessionId session_id, NovaData& nova) {
  nova.clear();
  nova.has_tree = NovaProperty(session_id, "nova_tree", 8192, nova.tree);
  nova.has_list = NovaProperty(session_id, "nova_list", 1024, nova.list);
  // 标点暂存：只有暂存前文、还没开始打下一句时（没有树也没有列表），仍按 Nova
  // 面板显示前文。
  NovaProperty(session_id, "nova_pending_prefix", 4096, nova.pending_prefix);
  if (!nova.has_tree && !nova.has_list && nova.pending_prefix.empty()) {
    // 方案本身仍是
    // nova（例如五笔单字重码、标点符号表、自定义短语等普通列表场景）时， 仍由
    // NovaRenderer 用同一套主题绘制，避免在普通白底小狼毫面板与深色 Nova
    // 面板之间反复闪烁（nova-windows#23）。
    bool is_nova_schema = false;
    RIME_STRUCT(RimeStatus, status);
    if (rime_api->get_status(session_id, &status)) {
      is_nova_schema =
          status.schema_id && strcmp(status.schema_id, "nova") == 0;
      rime_api->free_status(&status);
    }
    if (!is_nova_schema) {
      nova.clear();
      return false;
    }
  }
  nova.has_cursor = NovaProperty(session_id, "nova_cursor", 32, nova.cursor);
  nova.has_raw = NovaProperty(session_id, "nova_qp_raw", 4096, nova.qp_raw);
  nova.has_map = NovaProperty(session_id, "nova_qp_map", 16384, nova.qp_map);
  nova.has_caret = NovaProperty(session_id, "nova_qp_caret", 64, nova.qp_caret);
  NovaProperty(session_id, "nova_alt_label_start", 16, nova.alt_label_start);
  std::wstring idle_str;
  if (NovaProperty(session_id, "nova_idle_ms", 32, idle_str) &&
      !idle_str.empty())
    nova.idle_ms = _wtoi(idle_str.c_str());
  const char* input = rime_api->get_input(session_id);
  nova.input = input ? string_to_wstring(input, CP_UTF8) : std::wstring();
  const std::string output = NovaOutputConfig(session_id);
  NovaOutputWide(output, nova.tree);
  NovaOutputWide(output, nova.list);
  NovaOutputWide(output, nova.pending_prefix);
  nova.on = true;
  return true;
}
WeaselSessionId _GenerateNewWeaselSessionId(SessionStatusMap sm, DWORD pid) {
  if (sm.empty())
    return (WeaselSessionId)(pid + 1);
  return (WeaselSessionId)(sm.rbegin()->first + 1);
}

int expand_ibus_modifier(int m) {
  return (m & 0xff) | ((m & 0xff00) << 16);
}

RimeWithWeaselHandler::RimeWithWeaselHandler(UI* ui)
    : m_ui(ui),
      m_active_session(0),
      m_last_session(0),
      m_disabled(true),
      m_current_dark_mode(false),
      m_global_ascii_mode(false),
      m_show_notifications_time(1200),
      _UpdateUICallback(NULL) {
  LOG(INFO) << "constructing RimeWithWeaselHandler";
  m_ui->InServer() = true;
  m_sync_ui_msg = ::RegisterWindowMessageW(NOVA_SYNC_UI_MSG_NAME);
  rime_api = rime_get_api();
  assert(rime_api);
  m_pid = GetCurrentProcessId();
  uint16_t msbit = 0;
  for (auto i = 31; i >= 0; i--) {
    if (m_pid & (1 << i)) {
      msbit = i;
      break;
    }
  }
  m_pid = (m_pid << (31 - msbit));
  LOG(INFO) << "setting up Rime traits";
  _Setup();
  LOG(INFO) << "RimeWithWeaselHandler constructed";
}

RimeWithWeaselHandler::~RimeWithWeaselHandler() {
  m_show_notifications.clear();
  m_session_status_map.clear();
  m_app_options.clear();
}

bool add_session = false;
void _UpdateUIStyle(RimeConfig* config, UI* ui, bool initialize);
bool _UpdateUIStyleColor(RimeConfig* config,
                         UIStyle& style,
                         const std::string& color = std::string());
void _LoadAppOptions(RimeConfig* config, AppOptionsByAppName& app_options);

void _RefreshTrayIcon(const RimeSessionId session_id,
                      const std::function<void()> _UpdateUICallback) {
  // RequestRefresh() is already non-blocking (PostMessage to server main
  // thread); never spawn detached boost::thread per keystroke in explorer.exe
  // (#1822).
  if (_UpdateUICallback)
    _UpdateUICallback();
}

void RimeWithWeaselHandler::_Setup() {
  RIME_STRUCT(RimeTraits, weasel_traits);
  std::string shared_dir = wtou8(WeaselSharedDataPath().wstring());
  std::string user_dir = wtou8(WeaselUserDataPath().wstring());
  weasel_traits.shared_data_dir = shared_dir.c_str();
  weasel_traits.user_data_dir = user_dir.c_str();
  // prebuilt_data_dir 不设，用 librime 的默认值 shared_data_dir/build：
  // Nova 的预编译词库装在 data\build\。设成
  // data\ 时全新安装找不到词库，没有候选。
  std::string distribution_name = wtou8(get_weasel_ime_name());
  weasel_traits.distribution_name = distribution_name.c_str();
  weasel_traits.distribution_code_name = WEASEL_CODE_NAME;
  weasel_traits.distribution_version = WEASEL_PRODUCT_VERSION;
  weasel_traits.app_name = "rime.nova";
  std::string log_dir = WeaselLogPath().u8string();
  weasel_traits.log_dir = log_dir.c_str();
  rime_api->setup(&weasel_traits);
  rime_api->set_notification_handler(&RimeWithWeaselHandler::OnNotify, this);
}

void RimeWithWeaselHandler::Initialize() {
  m_disabled = _IsDeployerRunning();
  if (m_disabled) {
    return;
  }

  // 1.0.5.4 以前的辅助码设置换成插件 id，正在用的方案记成开（只读写注册表）。
  nova::migrate_plugins();
  m_nova_layout_key.clear();
  m_nova_lshift_schema.clear();
  m_nova_lshift_allowed = true;

  LOG(INFO) << "Initializing la rime.";
  LOG(INFO) << "calling rime_api->initialize";
  rime_api->initialize(NULL);
  LOG(INFO) << "starting Rime maintenance";
  if (rime_api->start_maintenance(/*full_check = */ False)) {
    m_disabled = true;
    LOG(INFO) << "waiting for Rime maintenance";
    rime_api->join_maintenance_thread();
  }

  RimeConfig config = {NULL};
  if (rime_api->config_open("weasel", &config)) {
    if (m_ui) {
      _UpdateUIStyle(&config, m_ui, true);
      _UpdateShowNotifications(&config, true);
      m_current_dark_mode = IsUserDarkMode();
      if (m_current_dark_mode) {
        const int BUF_SIZE = 255;
        char buffer[BUF_SIZE + 1] = {0};
        if (rime_api->config_get_string(&config, "style/color_scheme_dark",
                                        buffer, BUF_SIZE)) {
          std::string color_name(buffer);
          _UpdateUIStyleColor(&config, m_ui->style(), color_name);
        }
      }
      m_base_style = m_ui->style();
      // Warm up UI resources with finalized style to avoid first-show latency.
      m_ui->Refresh();
      m_ui->Hide();
    }
    Bool global_ascii = false;
    if (rime_api->config_get_bool(&config, "global_ascii", &global_ascii))
      m_global_ascii_mode = !!global_ascii;
    if (!rime_api->config_get_int(&config, "show_notifications_time",
                                  &m_show_notifications_time))
      m_show_notifications_time = 1200;
    _LoadAppOptions(&config, m_app_options);
    rime_api->config_close(&config);
  }
  m_last_schema_id.clear();
}

void RimeWithWeaselHandler::Finalize() {
  m_active_session = 0;
  m_last_session = 0;
  m_disabled = true;
  m_nova_lshift_schema.clear();
  m_nova_lshift_allowed = true;
  m_session_status_map.clear();
  LOG(INFO) << "Finalizing la rime.";
  rime_api->finalize();
}

DWORD RimeWithWeaselHandler::FindSession(WeaselSessionId ipc_id) {
  if (m_disabled)
    return 0;
  Bool found = rime_api->find_session(to_session_id(ipc_id));
  DLOG(INFO) << "Find session: session_id = " << to_session_id(ipc_id)
             << ", found = " << found;
  return found ? (ipc_id) : 0;
}

DWORD RimeWithWeaselHandler::AddSession(LPWSTR buffer, EatLine eat) {
  if (m_disabled) {
    DLOG(INFO) << "Trying to resume service.";
    EndMaintenance();
    if (m_disabled)
      return 0;
  }
  RimeSessionId session_id = (RimeSessionId)rime_api->create_session();
  _ApplyNovaOptions(session_id);
  if (m_global_ascii_mode) {
    for (const auto& pair : m_session_status_map) {
      if (pair.first) {
        rime_api->set_option(session_id, "ascii_mode",
                             !!pair.second.status.is_ascii_mode);
        break;
      }
    }
  }

  WeaselSessionId ipc_id =
      _GenerateNewWeaselSessionId(m_session_status_map, m_pid);
  DLOG(INFO) << "Add session: created session_id = " << session_id
             << ", ipc_id = " << ipc_id;
  SessionStatus& session_status = new_session_status(ipc_id);
  session_status.style = m_base_style;
  session_status.session_id = session_id;
  _ReadClientInfo(ipc_id, buffer);

  RIME_STRUCT(RimeStatus, status);
  if (rime_api->get_status(session_id, &status)) {
    std::string schema_id = status.schema_id;
    m_last_schema_id = schema_id;
    _LoadSchemaSpecificSettings(ipc_id, schema_id);
    _LoadAppInlinePreeditSet(ipc_id, true);
    _UpdateInlinePreeditStatus(ipc_id);
    session_status.status = status;
    session_status.__synced = false;
    rime_api->free_status(&status);
  }
  // show session's welcome message :-) if any
  if (eat) {
    _Respond(ipc_id, eat);
  }
  add_session = true;
  _UpdateUI(ipc_id);
  add_session = false;
  _SetActiveSession(ipc_id);
  return ipc_id;
}

DWORD RimeWithWeaselHandler::RemoveSession(WeaselSessionId ipc_id) {
  _HideServerUI(true);
  if (m_disabled)
    return 0;
  DLOG(INFO) << "Remove session: session_id = " << to_session_id(ipc_id);
  // TODO: force committing? otherwise current composition would be lost
  rime_api->destroy_session(to_session_id(ipc_id));
  m_session_status_map.erase(ipc_id);
  if (m_active_session == ipc_id)
    m_active_session = 0;
  if (m_last_session == ipc_id)
    m_last_session = 0;
  return 0;
}

void RimeWithWeaselHandler::UpdateColorTheme(BOOL darkMode) {
  RimeConfig config = {NULL};
  if (rime_api->config_open("weasel", &config)) {
    LoadWeaselUIStyle(&config, m_base_style, true);
    m_current_dark_mode = darkMode;
    if (darkMode) {
      const int BUF_SIZE = 255;
      char buffer[BUF_SIZE + 1] = {0};
      if (rime_api->config_get_string(&config, "style/color_scheme_dark",
                                      buffer, BUF_SIZE)) {
        std::string color_name(buffer);
        _UpdateUIStyleColor(&config, m_base_style, color_name);
      }
    }
    rime_api->config_close(&config);
  }

  for (auto& pair : m_session_status_map) {
    RIME_STRUCT(RimeStatus, status);
    if (rime_api->get_status(to_session_id(pair.first), &status)) {
      _LoadSchemaSpecificSettings(pair.first, std::string(status.schema_id));
      _LoadAppInlinePreeditSet(pair.first, true);
      _UpdateInlinePreeditStatus(pair.first);
      pair.second.status = status;
      pair.second.__synced = false;
      rime_api->free_status(&status);
    }
  }
  if (m_active_session && m_session_status_map.count(m_active_session)) {
    const auto& active = m_session_status_map[m_active_session];
    if (active.oop_ui && active.oop_visible)
      _UpdateUI(m_active_session);
  }
}

BOOL RimeWithWeaselHandler::ProcessKeyEvent(KeyEvent keyEvent,
                                            WeaselSessionId ipc_id,
                                            EatLine eat) {
  DLOG(INFO) << "Process key event: keycode = " << keyEvent.keycode
             << ", mask = " << keyEvent.mask << ", ipc_id = " << ipc_id;
  if (m_disabled)
    return FALSE;
  // KeyEvent(0, 0) is a pure state-sync pull (e.g. after out-of-process panel
  // click/commit or focus restore): return pending commit + status without
  // feeding a synthetic zero key into librime or disturbing panel state.
  if (keyEvent.keycode == 0 && keyEvent.mask == 0) {
    _Respond(ipc_id, eat);
    return FALSE;
  }
  RimeSessionId session_id = to_session_id(ipc_id);
  if (m_nova_dirty.exchange(false)) {
    for (const auto& pair : m_session_status_map)
      if (pair.second.session_id)
        _ApplyNovaOptions(pair.second.session_id);
    _NovaRefreshInline();
  }
  if (_NovaLeftShift(keyEvent, session_id)) {
    _Respond(ipc_id, eat);
    _UpdateUI(ipc_id);
    _SetActiveSession(ipc_id);
    return TRUE;
  }
  Bool handled = rime_api->process_key(session_id, keyEvent.keycode,
                                       expand_ibus_modifier(keyEvent.mask));
  // vim_mode when keydown only
  if (!handled && !(keyEvent.mask & ibus::Modifier::RELEASE_MASK)) {
    bool isVimBackInCommandMode =
        (keyEvent.keycode == ibus::Keycode::Escape) ||
        ((keyEvent.mask & (1 << 2)) &&
         (keyEvent.keycode == ibus::Keycode::XK_c ||
          keyEvent.keycode == ibus::Keycode::XK_C ||
          keyEvent.keycode == ibus::Keycode::XK_bracketleft));
    if (isVimBackInCommandMode &&
        rime_api->get_option(session_id, "vim_mode") &&
        !rime_api->get_option(session_id, "ascii_mode")) {
      rime_api->set_option(session_id, "ascii_mode", True);
    }
  }
  _Respond(ipc_id, eat);
  _UpdateUI(ipc_id);
  _SetActiveSession(ipc_id);
  return (BOOL)handled;
}

// 全拼或别家双拼正在输入（有编码、不是英文模式）。这几种输入在 rime
// 里都换成了自然码， 上屏要用 nova_qp_raw（小鹤 will 在引擎里是
// widl，nova-macos#9）。
bool RimeWithWeaselHandler::_NovaQuanpinComposing(RimeSessionId session_id) {
  const char* input = rime_api->get_input(session_id);
  return input && *input && !rime_api->get_option(session_id, "zrm") &&
         !rime_api->get_option(session_id, "ascii_mode");
}

// 把标点暂存的前文和用户打的字母（全拼是 nova_qp_raw，不是引擎里的双拼码）放进
// m_nova_pending_commit，再清空组字；下一次 _Respond 把它作为 commit 发给前端。
void RimeWithWeaselHandler::_NovaTakeTyped(RimeSessionId session_id) {
  char raw[4096] = {0};
  std::string text;
  if (rime_api->get_property(session_id, "nova_qp_raw", raw, sizeof(raw)) &&
      raw[sizeof(raw) - 1] == 0)
    text = raw;
  if (text.empty()) {
    const char* input = rime_api->get_input(session_id);
    if (input)
      text = input;
  }
  std::wstring pending;
  if (NovaProperty(session_id, "nova_pending_prefix", 4096, pending))
    m_nova_pending_commit +=
        NovaOutputU8(NovaOutputConfig(session_id), wtou8(pending));
  m_nova_pending_commit += text;
  rime_api->clear_composition(session_id);
}

// 返回 true 表示这个键由 Nova 处理完了，不再交给 rime。
// 只接管左 Shift；右 Shift 仍走 ascii_composer 的 commit_text。
// 按住超过 500ms，或按住期间按了别的键，松开时不切英文（和 ascii_composer
// 一样）。 连击输入开着时 Shift 参与组合键，不接管。双拼不接管。
bool RimeWithWeaselHandler::_NovaLeftShift(const KeyEvent& keyEvent,
                                           RimeSessionId session_id) {
  const bool release = (keyEvent.mask & ibus::Modifier::RELEASE_MASK) != 0;
  if (keyEvent.keycode != ibus::Keycode::Shift_L) {
    // Ignore key-up of a previously pressed letter rolling over onto Shift
    // (#1628).
    if (!release && m_nova_lshift_time)
      m_nova_lshift_used = true;
    return false;
  }
  if (!release) {
    if (m_nova_lshift_time)  // 按住不放时系统重复发的按下
      return true;
    if (!_NovaQuanpinComposing(session_id) ||
        rime_api->get_option(session_id, "_chord_typing"))
      return false;
    // 与 macOS 对齐：尊重当前方案的 ascii_composer/switch_key/Shift_L 配置（按
    // schema 缓存，不每次按键重开配置）。
    {
      char cur_schema[128] = {0};
      std::string schema_id = rime_api->get_current_schema(
                                  session_id, cur_schema, sizeof(cur_schema)) &&
                                      cur_schema[0]
                                  ? std::string(cur_schema)
                                  : std::string("nova");
      if (schema_id != m_nova_lshift_schema) {
        bool has_shift_action = false;
        std::string shift_action;
        RimeConfig cfg = {0};
        char buf[64] = {0};
        if (rime_api->schema_open(schema_id.c_str(), &cfg)) {
          const bool got = rime_api->config_get_string(
              &cfg, "ascii_composer/switch_key/Shift_L", buf, sizeof(buf) - 1);
          buf[sizeof(buf) - 1] = '\0';
          if (got) {
            has_shift_action = true;
            shift_action = buf;
          }
          rime_api->config_close(&cfg);
        }
        if (!has_shift_action && rime_api->config_open("default", &cfg)) {
          buf[0] = '\0';
          const bool got = rime_api->config_get_string(
              &cfg, "ascii_composer/switch_key/Shift_L", buf, sizeof(buf) - 1);
          buf[sizeof(buf) - 1] = '\0';
          if (got) {
            has_shift_action = true;
            shift_action = buf;
          }
          rime_api->config_close(&cfg);
        }
        m_nova_lshift_schema = schema_id;
        m_nova_lshift_allowed = !has_shift_action ||
                                shift_action == "commit_code" ||
                                shift_action == "inline_ascii";
      }
      if (!m_nova_lshift_allowed)
        return false;
    }
    m_nova_lshift_time = GetTickCount64();
    m_nova_lshift_used = false;
    return true;
  }
  if (!m_nova_lshift_time)
    return false;
  const ULONGLONG held = GetTickCount64() - m_nova_lshift_time;
  const bool used = m_nova_lshift_used;
  m_nova_lshift_time = 0;
  m_nova_lshift_used = false;
  if (!used && held < 500) {
    if (_NovaQuanpinComposing(session_id))
      _NovaTakeTyped(session_id);
    rime_api->set_option(session_id, "ascii_mode", True);
  }
  return true;
}

void RimeWithWeaselHandler::CommitComposition(WeaselSessionId ipc_id) {
  DLOG(INFO) << "Commit composition: ipc_id = " << ipc_id;
  m_nova_lshift_time = 0;
  m_nova_lshift_used = false;
  if (m_disabled)
    return;
  rime_api->commit_composition(to_session_id(ipc_id));
  _UpdateUI(ipc_id);
  _SetActiveSession(ipc_id);
}

void RimeWithWeaselHandler::ClearComposition(WeaselSessionId ipc_id) {
  DLOG(INFO) << "Clear composition: ipc_id = " << ipc_id;
  if (m_disabled)
    return;
  if (m_session_status_map.count(ipc_id)) {
    auto& st = m_session_status_map[ipc_id];
    st.oop_positioned = false;
    st.oop_visible = false;
    st.oop_has_pending_snapshot = false;
    st.oop_pending_commit.clear();
  }
  rime_api->clear_composition(to_session_id(ipc_id));
  _UpdateUI(ipc_id);
  _SetActiveSession(ipc_id);
}

void RimeWithWeaselHandler::SelectCandidateOnCurrentPage(
    size_t index,
    WeaselSessionId ipc_id) {
  DLOG(INFO) << "select candidate on current page, ipc_id = " << ipc_id
             << ", index = " << index;
  if (m_disabled)
    return;
  rime_api->select_candidate_on_current_page(to_session_id(ipc_id), index);
}

bool RimeWithWeaselHandler::HighlightCandidateOnCurrentPage(
    size_t index,
    WeaselSessionId ipc_id,
    EatLine eat) {
  DLOG(INFO) << "highlight candidate on current page, ipc_id = " << ipc_id
             << ", index = " << index;
  bool res = rime_api->highlight_candidate_on_current_page(
      to_session_id(ipc_id), index);
  _Respond(ipc_id, eat);
  _UpdateUI(ipc_id);
  return res;
}

bool RimeWithWeaselHandler::ChangePage(bool backward,
                                       WeaselSessionId ipc_id,
                                       EatLine eat) {
  DLOG(INFO) << "change page, ipc_id = " << ipc_id
             << (backward ? "backward" : "foreward");
  bool res = rime_api->change_page(to_session_id(ipc_id), backward);
  _Respond(ipc_id, eat);
  _UpdateUI(ipc_id);
  return res;
}

// Nova panel actions. Same behaviour as nova_ui_rime_* in
// nova-ui/src/rime_glue.cc (kept inline so RimeWithWeasel does not depend on
// the nova-ui layout code).
bool RimeWithWeaselHandler::NovaAction(int kind,
                                       int value,
                                       WeaselSessionId ipc_id,
                                       EatLine eat) {
  DLOG(INFO) << "nova action, ipc_id = " << ipc_id << ", kind = " << kind
             << ", value = " << value;
  if (m_disabled)
    return false;
  const RimeSessionId session = to_session_id(ipc_id);
  constexpr int kKeyPageUp = 0xff55, kKeyPageDown = 0xff56, kKeyF20 = 0xffd1;
  bool res = false;
  switch (kind) {
    case NOVA_ACT_SELECT:
      res = rime_api->select_candidate_on_current_page(session, (size_t)value);
      break;
    case NOVA_ACT_PIN:
      res = rime_api->process_key(session, 0x30 + value, 0);
      break;
    case NOVA_ACT_CURSOR:
      rime_api->set_property(session, "nova_cursor",
                             std::to_string(value).c_str());
      res = rime_api->process_key(session, kKeyF20, 0);
      break;
    case NOVA_ACT_PAGE:
      res =
          rime_api->process_key(session, value ? kKeyPageUp : kKeyPageDown, 0);
      break;
    case NOVA_ACT_LETTER:
      // 全拼：拼音光标，lua/nova_quanpin.lua 收到 F20 时按 nova_qp_click 移。
      rime_api->set_property(session, "nova_qp_click",
                             std::to_string(value).c_str());
      res = rime_api->process_key(session, kKeyF20, 0);
      break;
    case NOVA_ACT_IDLE:
      // 钩子插件停顿刷新：前端计时器到期后置 nova_idle_fired 并触发 F20。
      rime_api->set_property(session, "nova_idle_fired", "1");
      res = rime_api->process_key(session, kKeyF20, 0);
      break;
    case NOVA_ACT_ADD_PHRASE: {
      RimeContext ctx = {0};
      RIME_STRUCT_INIT(RimeContext, ctx);
      std::string top_text;
      if (rime_api->get_context(session, &ctx)) {
        if (ctx.menu.num_candidates > 0 && ctx.menu.candidates[0].text) {
          top_text = ctx.menu.candidates[0].text;
        }
        rime_api->free_context(&ctx);
      }
      if (!top_text.empty()) {
        wchar_t tmp_dir[MAX_PATH] = {}, tmp_file[MAX_PATH] = {},
                mod_path[MAX_PATH] = {};
        if (GetTempPathW(MAX_PATH, tmp_dir) > 0 &&
            GetTempFileNameW(tmp_dir, L"nvp", 0, tmp_file) > 0 &&
            GetModuleFileNameW(NULL, mod_path, MAX_PATH) > 0) {
          HANDLE hf =
              CreateFileW(tmp_file, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                          FILE_ATTRIBUTE_NORMAL, nullptr);
          if (hf != INVALID_HANDLE_VALUE) {
            DWORD written = 0;
            WriteFile(hf, top_text.data(), static_cast<DWORD>(top_text.size()),
                      &written, nullptr);
            CloseHandle(hf);
          }
          std::wstring dir(mod_path);
          size_t slash = dir.find_last_of(L"\\/");
          if (slash != std::wstring::npos)
            dir.resize(slash + 1);
          std::wstring exe = dir + L"WeaselDeployer.exe";
          std::wstring cmdline = L"\"" + exe + L"\" /addphrase \"" +
                                 std::wstring(tmp_file) + L"\"";
          STARTUPINFOW si = {sizeof(si)};
          PROCESS_INFORMATION pi = {};
          if (CreateProcessW(exe.c_str(), cmdline.data(), nullptr, nullptr,
                             FALSE, 0, nullptr, dir.c_str(), &si, &pi)) {
            CloseHandle(pi.hThread);
            CloseHandle(pi.hProcess);
            res = true;
          } else {
            DeleteFileW(tmp_file);
            LOG(ERROR)
                << "Nova: failed to launch WeaselDeployer /addphrase, err="
                << GetLastError();
          }
        }
      }
      break;
    }
    case NOVA_ACT_COMMIT_PENDING: {
      // 离开输入框时有标点暂存：前文和当前打的字母一起上屏，不随清空丢掉
      // （nova-windows#45）。没有暂存时什么都不做，前端照旧清空组字。
      std::wstring pending;
      if (NovaProperty(session, "nova_pending_prefix", 4096, pending) &&
          !pending.empty()) {
        _NovaTakeTyped(session);
        res = true;
      }
      break;
    }
    default:
      return false;
  }
  _Respond(ipc_id, eat);
  _UpdateUI(ipc_id);
  return res;
}

void RimeWithWeaselHandler::FocusIn(DWORD client_caps, WeaselSessionId ipc_id) {
  DLOG(INFO) << "Focus in: ipc_id = " << ipc_id
             << ", client_caps = " << client_caps;
  if (m_disabled)
    return;
  _UpdateUI(ipc_id);
  _SetActiveSession(ipc_id);
}

void RimeWithWeaselHandler::FocusOut(DWORD param, WeaselSessionId ipc_id) {
  DLOG(INFO) << "Focus out: ipc_id = " << ipc_id;
  m_nova_lshift_time = 0;
  m_nova_lshift_used = false;
  if (m_session_status_map.count(ipc_id)) {
    auto& st = m_session_status_map[ipc_id];
    st.oop_positioned = false;
    st.oop_visible = false;
    st.oop_has_pending_snapshot = false;
  }
  _HideServerUI(true);
  if (m_active_session == ipc_id)
    m_active_session = 0;
  if (!m_disabled) {
    RimeSessionId sid = to_session_id(ipc_id);
    if (rime_api->find_session(sid))
      rime_api->set_property(sid, "nova_lm_reset", "1");
    if (RIME_API_AVAILABLE(rime_api, cleanup_stale_sessions))
      rime_api->cleanup_stale_sessions();
  }
}

void RimeWithWeaselHandler::SetSurroundingText(std::wstring const& text,
                                               WeaselSessionId ipc_id) {
  if (m_disabled || text.empty())
    return;
  RimeSessionId session_id = to_session_id(ipc_id);
  if (!rime_api->find_session(session_id))
    return;
  std::string u8 = wtou8(text);
  if (!u8.empty())
    rime_api->set_property(session_id, "nova_lm_surrounding", u8.c_str());
}

void RimeWithWeaselHandler::UpdateInputPosition(RECT const& rc,
                                                WeaselSessionId ipc_id) {
  DLOG(INFO) << "Update input position: (" << rc.left << ", " << rc.top
             << "), ipc_id = " << ipc_id
             << ", m_active_session = " << m_active_session;
  if (m_disabled)
    return;
  auto it = m_session_status_map.find(ipc_id);
  if (it != m_session_status_map.end() && it->second.oop_ui) {
    SessionStatus& st = it->second;
    st.oop_positioned = true;
    st.oop_rc = rc;
    _SetActiveSession(ipc_id);
    if (st.oop_has_pending_snapshot && m_ui) {
      ServerUiSnapshot snap = std::move(st.oop_pending_snapshot);
      st.oop_has_pending_snapshot = false;
      snap.has_rect = true;
      snap.rc = rc;
      snap.show = true;
      snap.reset_pos = true;
      st.oop_visible = true;
      m_ui->PostServerSnapshot(std::move(snap));
    } else if (st.oop_visible && m_ui) {
      m_ui->UpdateInputPosition(rc);
    }
    return;
  }
  if (m_ui)
    m_ui->UpdateInputPosition(rc);
  if (m_active_session != ipc_id) {
    _UpdateUI(ipc_id);
    _SetActiveSession(ipc_id);
  }
}

std::string RimeWithWeaselHandler::m_message_type;
std::string RimeWithWeaselHandler::m_message_value;
std::string RimeWithWeaselHandler::m_message_label;
std::string RimeWithWeaselHandler::m_option_name;
std::mutex RimeWithWeaselHandler::m_notifier_mutex;

void RimeWithWeaselHandler::OnNotify(void* context_object,
                                     uintptr_t session_id,
                                     const char* message_type,
                                     const char* message_value) {
  // may be running in a thread when deploying rime
  RimeWithWeaselHandler* self =
      reinterpret_cast<RimeWithWeaselHandler*>(context_object);
  if (!self || !message_type || !message_value)
    return;
  // Nova 的 Lua 每次按键、失焦都会改 nova_* 属性，rime 对每次改动都发
  // "property" 通知。这类通知不是给用户看的：当成消息会弹出中英提示，
  // 而且用的是上一个窗口的状态和位置（#6）；还会盖掉同一次按键里真正的
  // ascii_mode 切换通知。直接忽略。
  if (!strcmp(message_type, "property"))
    return;
  std::lock_guard<std::mutex> lock(m_notifier_mutex);
  m_message_type = message_type;
  m_message_value = message_value;
  if (RIME_API_AVAILABLE(rime_api, get_state_label) &&
      !strcmp(message_type, "option")) {
    Bool state = message_value[0] != '!';
    const char* option_name = message_value + !state;
    m_option_name = option_name;
    const char* state_label =
        rime_api->get_state_label(session_id, option_name, state);
    if (state_label) {
      m_message_label = std::string(state_label);
    }
  }
}

void RimeWithWeaselHandler::_ReadClientInfo(WeaselSessionId ipc_id,
                                            LPWSTR buffer) {
  std::string app_name;
  bool oop_ui = false;
  HWND notify_hwnd = nullptr;
  // parse request text
  wbufferstream bs(buffer, WEASEL_IPC_BUFFER_LENGTH);
  std::wstring line;
  while (bs.good()) {
    std::getline(bs, line);
    if (!bs.good())
      break;
    // file ends
    if (line == L".")
      break;
    const std::wstring kClientAppKey = L"session.client_app=";
    const std::wstring kOopUiKey = L"session.oop_ui=";
    const std::wstring kNotifyHwndKey = L"session.notify_hwnd=";
    if (starts_with(line, kClientAppKey)) {
      std::wstring lwr = line;
      to_lower(lwr);
      app_name = wtou8(lwr.substr(kClientAppKey.length()));
    } else if (starts_with(line, kOopUiKey)) {
      oop_ui = (line.substr(kOopUiKey.length()) == L"1");
    } else if (starts_with(line, kNotifyHwndKey)) {
      unsigned long long raw =
          _wcstoui64(line.substr(kNotifyHwndKey.length()).c_str(), nullptr, 10);
      notify_hwnd = reinterpret_cast<HWND>(static_cast<uintptr_t>(raw));
    }
  }
  SessionStatus& session_status = get_session_status(ipc_id);
  session_status.oop_ui = oop_ui;
  session_status.notify_hwnd = notify_hwnd;
  session_status.oop_positioned = false;
  session_status.oop_visible = false;
  session_status.oop_has_pending_snapshot = false;
  RimeSessionId session_id = session_status.session_id;
  // set app specific options
  if (!app_name.empty()) {
    rime_api->set_property(session_id, "client_app", app_name.c_str());
    // Nova: per-app learning (nova_learned_apps.txt,
    // nova_lm/personal_memory_apps.tsv) keys on nova_lm_app, the exe name here
    // (the macOS frontend sends the bundle ID). Password managers learn nothing
    // (nova_learn_off).
    rime_api->set_property(session_id, "nova_lm_app", app_name.c_str());
    static const char* kLearnBlocked[] = {"1password.exe", "bitwarden.exe",
                                          "keepassxc.exe", "keepass.exe"};
    bool learn_off = false;
    for (const char* blocked : kLearnBlocked)
      if (app_name == blocked)
        learn_off = true;
    rime_api->set_property(session_id, "nova_learn_off", learn_off ? "1" : "");

    auto it = m_app_options.find(app_name);
    if (it != m_app_options.end()) {
      AppOptions& options(m_app_options[it->first]);
      for (const auto& pair : options) {
        DLOG(INFO) << "set app option: " << pair.first << " = " << pair.second;
        rime_api->set_option(session_id, pair.first.c_str(), Bool(pair.second));
      }
    }
  }
  // inline preedit
  bool inline_preedit = session_status.style.inline_preedit;
  rime_api->set_option(session_id, "inline_preedit", Bool(inline_preedit));
  // show soft cursor on weasel panel but not inline
  rime_api->set_option(session_id, "soft_cursor", Bool(!inline_preedit));
}

void RimeWithWeaselHandler::_GetCandidateInfo(CandidateInfo& cinfo,
                                              RimeContext& ctx,
                                              RimeSessionId session_id) {
  const std::string output = NovaOutputConfig(session_id);
  cinfo.candies.resize(ctx.menu.num_candidates);
  cinfo.comments.resize(ctx.menu.num_candidates);
  cinfo.labels.resize(ctx.menu.num_candidates);
  for (int i = 0; i < ctx.menu.num_candidates; ++i) {
    cinfo.candies[i].str = escape_string(
        u8tow(NovaOutputU8(output, ctx.menu.candidates[i].text).c_str()));
    if (ctx.menu.candidates[i].comment) {
      cinfo.comments[i].str =
          escape_string(u8tow(ctx.menu.candidates[i].comment));
    }
    if (RIME_STRUCT_HAS_MEMBER(ctx, ctx.select_labels) && ctx.select_labels) {
      cinfo.labels[i].str = escape_string(u8tow(ctx.select_labels[i]));
    } else if (ctx.menu.select_keys) {
      cinfo.labels[i].str =
          escape_string(std::wstring(1, ctx.menu.select_keys[i]));
    } else {
      cinfo.labels[i].str = std::to_wstring((i + 1) % 10);
    }
  }
  cinfo.highlighted = ctx.menu.highlighted_candidate_index;
  cinfo.currentPage = ctx.menu.page_no;
  cinfo.is_last_page = ctx.menu.is_last_page;
}

void RimeWithWeaselHandler::StartMaintenance() {
  m_session_status_map.clear();
  Finalize();
  _UpdateUI(0);
}

void RimeWithWeaselHandler::EndMaintenance() {
  if (m_disabled) {
    Initialize();
    _UpdateUI(0);
  }
  m_active_session = 0;
  m_last_session = 0;
  m_nova_lshift_schema.clear();
  m_nova_lshift_allowed = true;
  m_session_status_map.clear();
}

// 单选组每一项都设，选中的为真；和 Mac 版 NovaOptions.all 一样。
// 打法：开关 zrm、quanpin 和会话属性 nova_layout（插件
// id）、nova_layout_dir、nova_plugins_gen， 旧的单选开关 flypy mspy sogou
// 一律关（lua 还认它们，免得和 nova_layout 打架）。和 Mac 版 NovaOptions.all、
// NovaOptions.properties 一样。
void RimeWithWeaselHandler::_ApplyNovaOptions(RimeSessionId session_id) {
  if (!session_id)
    return;
  _NovaResolveLayout();
  const std::string& cur = m_nova_layout;
  rime_api->set_option(session_id, "zrm", Bool(cur == "zrm"));
  rime_api->set_option(session_id, "quanpin", Bool(cur == "quanpin"));
  for (const char* legacy : {"flypy", "mspy", "sogou"})
    rime_api->set_option(session_id, legacy, False);
  rime_api->set_property(session_id, "nova_layout", cur.c_str());
  rime_api->set_property(session_id, "nova_layout_type",
                         m_nova_layout_type.c_str());
  rime_api->set_property(session_id, "nova_layout_dir",
                         m_nova_layout_dir.c_str());
  rime_api->set_property(session_id, "nova_user_lua_dir",
                         m_nova_user_lua_dir.c_str());
  rime_api->set_property(session_id, "nova_dicts", m_nova_dicts.c_str());
  rime_api->set_property(session_id, "nova_hooks", m_nova_hooks.c_str());
  rime_api->set_property(session_id, "nova_phrases_dirs",
                         m_nova_phrases_dirs.c_str());
  rime_api->set_property(session_id, "nova_keymap_dirs",
                         m_nova_keymap_dirs.c_str());
  rime_api->set_property(session_id, "nova_algebra_dirs",
                         m_nova_algebra_dirs.c_str());
  rime_api->set_property(session_id, "nova_fuzzy",
                         nova::fuzzy_property().c_str());
  rime_api->set_property(session_id, "nova_missing_blocks",
                         m_nova_missing_blocks.c_str());
  rime_api->set_property(session_id, "nova_punct_dirs",
                         m_nova_punct_dirs.c_str());
  rime_api->set_property(session_id, "nova_lm_model", m_nova_lm_model.c_str());
  rime_api->set_property(session_id, "nova_lm_tau", m_nova_lm_tau.c_str());
  rime_api->set_property(session_id, "nova_lm_repick_tau",
                         m_nova_lm_repick_tau.c_str());
  rime_api->set_property(session_id, "nova_lm_reranker",
                         m_nova_lm_reranker.c_str());
  rime_api->set_property(session_id, "nova_lm_reranker_weight",
                         m_nova_lm_reranker_weight.c_str());
  rime_api->set_property(session_id, "nova_overview_mode",
                         wtou8(nova::overview_mode()).c_str());
  rime_api->set_property(session_id, "nova_lm_input_style",
                         wtou8(nova::input_style()).c_str());
  rime_api->set_property(session_id, "nova_lm_auto_fix",
                         std::to_string(nova::auto_fix_chars()).c_str());
  rime_api->set_property(session_id, "nova_plugins_gen",
                         std::to_string(nova::plugins_gen()).c_str());
  for (const auto& t : nova::kToggles)
    rime_api->set_option(session_id, t.option, Bool(nova::toggle(t)));
  for (const auto& a : nova::kHotkeys) {
    const char* chosen = a.presets[nova::hotkey(a)].id;
    for (size_t i = 0; i < a.rime_preset_count; ++i) {
      const std::string name =
          std::string("kb_") + a.id + "_" + a.rime_presets[i];
      rime_api->set_option(session_id, name.c_str(),
                           Bool(strcmp(a.rime_presets[i], chosen) == 0));
    }
  }
}

// lua 用 io.open 读插件，Windows
// 上它按系统代码页解释路径：路径里有中文（用户名）时换成 8.3 短路径。
// 探测本机 DirectWrite 是否缺少 CJK
// 扩展区（A–I）字形，返回逗号分隔的缺失区号（如 "C,D,E,F,H,I"）。 通过动态加载
// dwrite.dll 调用 IDWriteFactory2::GetSystemFontFallback，不增加额外链接依赖。
struct NovaProbeTextSource : public IDWriteTextAnalysisSource {
  std::wstring text;
  explicit NovaProbeTextSource(std::wstring t) : text(std::move(t)) {}
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
    if (!ppv)
      return E_POINTER;
    if (riid == __uuidof(IUnknown) ||
        riid == __uuidof(IDWriteTextAnalysisSource)) {
      *ppv = static_cast<IDWriteTextAnalysisSource*>(this);
      return S_OK;
    }
    *ppv = nullptr;
    return E_NOINTERFACE;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return 1; }
  ULONG STDMETHODCALLTYPE Release() override { return 1; }
  HRESULT STDMETHODCALLTYPE GetTextAtPosition(UINT32 pos,
                                              const WCHAR** out,
                                              UINT32* len) override {
    if (pos >= text.size()) {
      *out = nullptr;
      *len = 0;
      return S_OK;
    }
    *out = text.c_str() + pos;
    *len = static_cast<UINT32>(text.size() - pos);
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetTextBeforePosition(UINT32 pos,
                                                  const WCHAR** out,
                                                  UINT32* len) override {
    if (pos == 0 || pos > text.size()) {
      *out = nullptr;
      *len = 0;
      return S_OK;
    }
    *out = text.c_str();
    *len = pos;
    return S_OK;
  }
  DWRITE_READING_DIRECTION STDMETHODCALLTYPE
  GetParagraphReadingDirection() override {
    return DWRITE_READING_DIRECTION_LEFT_TO_RIGHT;
  }
  HRESULT STDMETHODCALLTYPE GetLocaleName(UINT32 pos,
                                          UINT32* len,
                                          const WCHAR** locale) override {
    *len = static_cast<UINT32>(text.size() - pos);
    *locale = L"zh-CN";
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE
  GetNumberSubstitution(UINT32 pos,
                        UINT32* len,
                        IDWriteNumberSubstitution** sub) override {
    *len = static_cast<UINT32>(text.size() - pos);
    *sub = nullptr;
    return S_OK;
  }
};

static std::string ProbeMissingCJKBlocks() {
  HMODULE mod = ::LoadLibraryW(L"dwrite.dll");
  if (!mod)
    return "";
  using DWriteCreateFactoryFn =
      HRESULT(WINAPI*)(DWRITE_FACTORY_TYPE, REFIID, IUnknown**);
  auto create_fn = reinterpret_cast<DWriteCreateFactoryFn>(
      ::GetProcAddress(mod, "DWriteCreateFactory"));
  if (!create_fn) {
    ::FreeLibrary(mod);
    return "";
  }
  Microsoft::WRL::ComPtr<IDWriteFactory2> factory;
  if (FAILED(create_fn(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory2),
                       reinterpret_cast<IUnknown**>(factory.GetAddressOf()))) ||
      !factory) {
    ::FreeLibrary(mod);
    return "";
  }
  Microsoft::WRL::ComPtr<IDWriteFontFallback> fallback;
  Microsoft::WRL::ComPtr<IDWriteFontCollection> sys_fonts;
  if (FAILED(factory->GetSystemFontFallback(&fallback)) || !fallback ||
      FAILED(factory->GetSystemFontCollection(&sys_fonts)) || !sys_fonts) {
    ::FreeLibrary(mod);
    return "";
  }
  struct Probe {
    const char* block;
    uint32_t cp;
  };
  static constexpr Probe kProbes[] = {
      {"A", 0x3400},  {"B", 0x20974}, {"C", 0x2A7F2},
      {"D", 0x2B740}, {"E", 0x2B820}, {"F", 0x2CEB0},
      {"I", 0x2EBF0}, {"G", 0x30000}, {"H", 0x31350},
  };
  std::string out;
  for (const auto& p : kProbes) {
    std::wstring s;
    if (p.cp <= 0xFFFF) {
      s.push_back(static_cast<wchar_t>(p.cp));
    } else {
      const uint32_t v = p.cp - 0x10000;
      s.push_back(static_cast<wchar_t>(0xD800 + (v >> 10)));
      s.push_back(static_cast<wchar_t>(0xDC00 + (v & 0x3FF)));
    }
    NovaProbeTextSource src(s);
    UINT32 mapped_len = 0;
    FLOAT scale = 1.0f;
    Microsoft::WRL::ComPtr<IDWriteFont> font;
    bool ok = false;
    if (SUCCEEDED(fallback->MapCharacters(
            &src, 0, static_cast<UINT32>(s.size()), sys_fonts.Get(),
            L"Microsoft YaHei", DWRITE_FONT_WEIGHT_REGULAR,
            DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, &mapped_len,
            &font, &scale)) &&
        font && mapped_len > 0) {
      BOOL exists = FALSE;
      if (SUCCEEDED(font->HasCharacter(p.cp, &exists)) && exists)
        ok = true;
    }
    if (!ok) {
      if (!out.empty())
        out += ',';
      out += p.block;
    }
  }
  factory.Reset();
  fallback.Reset();
  sys_fonts.Reset();
  ::FreeLibrary(mod);
  return out;
}

static bool HasCodepointInMissingBlocks(const std::wstring& s,
                                        const std::string& missing_blocks) {
  if (missing_blocks.empty() || s.empty())
    return false;
  for (size_t i = 0; i < s.size(); ++i) {
    uint32_t cp = s[i];
    if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < s.size()) {
      const uint32_t lo = s[i + 1];
      if (lo >= 0xDC00 && lo <= 0xDFFF) {
        cp = 0x10000 + (((cp - 0xD800) << 10) | (lo - 0xDC00));
        ++i;
      }
    }
    char blk = 0;
    if (cp >= 0x20000) {
      if (cp <= 0x2A6DF)
        blk = 'B';
      else if (cp <= 0x2B73F)
        blk = 'C';
      else if (cp <= 0x2B81F)
        blk = 'D';
      else if (cp <= 0x2CEAF)
        blk = 'E';
      else if (cp <= 0x2EBEF)
        blk = 'F';
      else if (cp <= 0x2EE5F)
        blk = 'I';
      else if (cp >= 0x30000 && cp <= 0x3134F)
        blk = 'G';
      else if (cp >= 0x31350 && cp <= 0x323AF)
        blk = 'H';
    } else if (cp >= 0x3400 && cp <= 0x4DBF) {
      blk = 'A';
    }
    if (blk && missing_blocks.find(blk) != std::string::npos)
      return true;
  }
  return false;
}

static std::string NovaLuaPath(const std::filesystem::path& dir) {
  std::wstring w = dir.wstring();
  bool ascii = true;
  for (wchar_t c : w)
    ascii = ascii && c < 0x80;
  if (!ascii) {
    wchar_t buf[MAX_PATH * 2] = {0};
    const DWORD n = GetShortPathNameW(w.c_str(), buf, (DWORD)std::size(buf));
    if (n > 0 && n < std::size(buf))
      w = buf;
  }
  if (!w.empty() && w.back() != L'\\' && w.back() != L'/')
    w += L'\\';
  return wtou8(w);
}

void RimeWithWeaselHandler::_NovaResolveLayout() {
  const std::wstring stored = nova::layout();
  const std::wstring key = stored + L"|" + std::to_wstring(nova::plugins_gen());
  if (key == m_nova_layout_key)
    return;
  m_nova_layout_key = key;
  m_nova_layout_dir.clear();
  m_nova_layout_type.clear();
  m_nova_dicts.clear();
  m_nova_hooks.clear();
  m_nova_phrases_dirs.clear();
  m_nova_keymap_dirs.clear();
  m_nova_algebra_dirs.clear();
  m_nova_punct_dirs.clear();
  m_nova_missing_blocks = ProbeMissingCJKBlocks();
  m_nova_lm_model.clear();
  m_nova_lm_tau.clear();
  m_nova_lm_repick_tau.clear();
  m_nova_lm_reranker.clear();
  m_nova_lm_reranker_weight.clear();
  m_nova_layout = wtou8(stored);

  const auto builtin = WeaselSharedDataPath() / L"plugins";
  const auto user_root = WeaselUserDataPath();
  const auto user = user_root / L"plugins";
  {
    std::error_code dir_ec;
    std::filesystem::create_directories(user_root / L"plugin_data", dir_ec);
    std::filesystem::create_directories(user_root / L"plugin_settings", dir_ec);
  }
  m_nova_user_lua_dir = NovaLuaPath(user_root);
  // 词库插件（type: dict）和脚本钩子插件（type: hook）等：收集启用的目录传给
  // lua；语言模型取首个启用的模型。
  std::map<std::string, bool> enabled_map;
  for (const auto& kv : nova::plugin_choices())
    enabled_map[wtou8(kv.first)] = kv.second;
  // 模糊音改成内置开关以后做一次：开着的 algebra 插件（市场的 fuzzy-mandarin
  // 这些）每条规则都是内置的某一对时，打开这几对，把插件记为已被内置取代
  // （插件保持开着，退回 1.0.6.2 时模糊音不丢；和 Mac 版
  // NovaOptions.migrateFuzzyPlugins 一样）。
  const bool migrate_fuzzy = !nova::reg_dword(L"NovaFuzzyMigrated", 0);
  for (const auto& p : nova_plugins::scan(builtin, user, &enabled_map)) {
    if (!p.usable() ||
        !nova_plugins::is_enabled(enabled_map, p.id, p.builtin, p.type))
      continue;
    if (p.type == "dict") {
      if (!m_nova_dicts.empty())
        m_nova_dicts += '\n';
      m_nova_dicts += NovaLuaPath(p.dir);
    } else if (p.type == "hook") {
      if (!m_nova_hooks.empty())
        m_nova_hooks += '\n';
      m_nova_hooks += NovaLuaPath(p.dir);
    } else if (p.type == "phrase") {
      if (!m_nova_phrases_dirs.empty())
        m_nova_phrases_dirs += '\n';
      m_nova_phrases_dirs += NovaLuaPath(p.dir);
    } else if (p.type == "keymap") {
      if (!m_nova_keymap_dirs.empty())
        m_nova_keymap_dirs += '\n';
      m_nova_keymap_dirs += NovaLuaPath(p.dir);
    } else if (p.type == "algebra") {
      if (nova::fuzzy_superseded(p.id))
        continue;
      std::string rules;
      std::vector<std::string> pairs;
      if (migrate_fuzzy &&
          nova_plugins::read_file(p.dir / L"rules.tsv", &rules) &&
          nova::builtin_fuzzy_pairs(rules, &pairs)) {
        for (const auto& id : pairs)
          nova::set_fuzzy_pair(id.c_str(), true);
        nova::add_fuzzy_superseded(p.id);
        continue;
      }
      if (!m_nova_algebra_dirs.empty())
        m_nova_algebra_dirs += '\n';
      m_nova_algebra_dirs += NovaLuaPath(p.dir);
    } else if (p.type == "punct") {
      if (!m_nova_punct_dirs.empty())
        m_nova_punct_dirs += '\n';
      m_nova_punct_dirs += NovaLuaPath(p.dir);
    } else if (p.type == "model") {
      std::string dir_path = NovaLuaPath(p.dir);
      while (dir_path.size() > 1 &&
             (dir_path.back() == '\\' || dir_path.back() == '/') &&
             (dir_path[dir_path.size() - 2] == '\\' ||
              dir_path[dir_path.size() - 2] == '/')) {
        dir_path.pop_back();
      }
      if (!dir_path.empty()) {
        if (p.model_role == "reranker") {
          if (m_nova_lm_reranker.empty()) {
            m_nova_lm_reranker = dir_path + "model.gguf";
            m_nova_lm_reranker_weight = p.model_reranker_weight;
          }
        } else if (m_nova_lm_model.empty()) {
          m_nova_lm_model = dir_path + "model.gguf";
          m_nova_lm_tau = p.model_tau;
          m_nova_lm_repick_tau = p.model_repick_tau;
        }
      }
    }
  }

  if (migrate_fuzzy)
    nova::set_reg_dword(L"NovaFuzzyMigrated", 1);
  if (stored == L"zrm" || stored == L"quanpin")
    return;
  // 选着的插件没了、文件坏了：用自然码（和 Mac 版 NovaOptions.layout 一样）。
  auto plugin =
      nova_plugins::find_usable(builtin, user, m_nova_layout, "shuangpin");
  if (!plugin) {
    plugin = nova_plugins::find_usable(builtin, user, m_nova_layout, "table");
    if (plugin)
      m_nova_layout_type = "table";
  }
  if (!plugin) {
    LOG(WARNING) << "Nova: layout plugin " << m_nova_layout
                 << " is missing or broken, using zrm.";
    m_nova_layout = "zrm";
    return;
  }
  m_nova_layout_dir = NovaLuaPath(plugin->dir);
  LOG(INFO) << "Nova: layout " << m_nova_layout << " from "
            << (plugin->builtin ? "builtin" : "user") << " plugin "
            << m_nova_layout_dir;
}

bool RimeWithWeaselHandler::_NovaInlineOverride(UIStyle& style) {
  const int v = nova::inline_candidate();
  if (v < 0)
    return false;
  const bool inline_preedit = v == 1;
  const auto preedit_type =
      inline_preedit ? UIStyle::PREVIEW : m_base_style.preedit_type;
  const bool changed = style.inline_preedit != inline_preedit ||
                       style.preedit_type != preedit_type;
  style.inline_preedit = inline_preedit;
  style.preedit_type = preedit_type;
  return changed;
}

void RimeWithWeaselHandler::_NovaRefreshInline() {
  for (auto& pair : m_session_status_map) {
    if (!pair.second.session_id)
      continue;
    _LoadAppInlinePreeditSet(pair.first, true);
    _UpdateInlinePreeditStatus(pair.first);
    pair.second.__synced = false;
  }
}

void RimeWithWeaselHandler::SetOption(WeaselSessionId ipc_id,
                                      const std::string& opt,
                                      bool val) {
  WeaselSessionId target_id = ipc_id;
  if (!target_id) {
    WeaselSessionId candidate =
        m_active_session ? m_active_session : m_last_session;
    auto it = m_session_status_map.find(candidate);
    if (candidate && it != m_session_status_map.end() && it->second.session_id)
      target_id = candidate;
  }
  // from no-session client, not actual typing session
  if (!ipc_id) {
    if (m_global_ascii_mode && opt == "ascii_mode") {
      for (auto& pair : m_session_status_map)
        if (pair.first && pair.second.session_id)
          rime_api->set_option(pair.second.session_id, "ascii_mode", val);
    } else if (target_id) {
      rime_api->set_option(to_session_id(target_id), opt.c_str(), val);
    }
  } else {
    auto it = m_session_status_map.find(ipc_id);
    if (it != m_session_status_map.end() && it->second.session_id)
      rime_api->set_option(it->second.session_id, opt.c_str(), val);
  }
  // refresh UI (and tray icon) so the option change takes effect immediately,
  // e.g. when toggling ascii_mode from the TSF language bar or tray menu
  _UpdateUI(target_id);
}

void RimeWithWeaselHandler::OnUpdateUI(std::function<void()> const& cb) {
  _UpdateUICallback = cb;
}

void RimeWithWeaselHandler::OnTrayStateChanged(
    std::function<void(const weasel::UIStyle&, const weasel::Status&)> const&
        cb) {
  _TrayStateCallback = cb;
}

void RimeWithWeaselHandler::_NotifyTray(const UIStyle& style,
                                        const Status& status) {
  if (_TrayStateCallback)
    _TrayStateCallback(style, status);
  else if (_UpdateUICallback)
    _UpdateUICallback();
}

void RimeWithWeaselHandler::_HideServerUI(bool reset_pos) {
  if (!m_ui)
    return;
  ServerUiSnapshot snap;
  snap.show = false;
  snap.reset_pos = reset_pos;
  m_ui->PostServerSnapshot(std::move(snap));
}

void RimeWithWeaselHandler::_NotifyOopClient(
    const SessionStatus& session_status) {
  if (!m_sync_ui_msg || !session_status.oop_ui || !session_status.notify_hwnd)
    return;
  if (::IsWindow(session_status.notify_hwnd)) {
    ::PostMessageW(session_status.notify_hwnd, m_sync_ui_msg, 0, 0);
  }
}

void RimeWithWeaselHandler::_FinishServerUIAction(WeaselSessionId ipc_id) {
  auto it = m_session_status_map.find(ipc_id);
  if (it == m_session_status_map.end() || !it->second.oop_ui)
    return;
  SessionStatus& st = it->second;
  const RimeSessionId session = st.session_id;
  RIME_STRUCT(RimeCommit, commit);
  if (rime_api->get_commit(session, &commit)) {
    if (commit.text)
      st.oop_pending_commit += commit.text;
    rime_api->free_commit(&commit);
  }
  bool still_composing = false;
  RIME_STRUCT(RimeStatus, status);
  if (rime_api->get_status(session, &status)) {
    still_composing = !!status.is_composing;
    rime_api->free_status(&status);
  }
  _UpdateUI(ipc_id);
  if (!st.oop_pending_commit.empty() || !still_composing ||
      st.style.inline_preedit) {
    _NotifyOopClient(st);
  }
}

void RimeWithWeaselHandler::HandleServerNovaAction(int kind, int value) {
  if (m_disabled || !m_active_session)
    return;
  auto it = m_session_status_map.find(m_active_session);
  if (it == m_session_status_map.end() || !it->second.oop_ui ||
      !it->second.session_id)
    return;
  const RimeSessionId session = it->second.session_id;
  constexpr int kKeyPageUp = 0xff55, kKeyPageDown = 0xff56, kKeyF20 = 0xffd1;
  switch (kind) {
    case NOVA_ACT_SELECT:
      rime_api->select_candidate_on_current_page(session, (size_t)value);
      break;
    case NOVA_ACT_PIN:
      rime_api->process_key(session, 0x30 + value, 0);
      break;
    case NOVA_ACT_CURSOR:
      rime_api->set_property(session, "nova_cursor",
                             std::to_string(value).c_str());
      rime_api->process_key(session, kKeyF20, 0);
      break;
    case NOVA_ACT_PAGE:
      rime_api->process_key(session, value ? kKeyPageUp : kKeyPageDown, 0);
      break;
    case NOVA_ACT_LETTER:
      rime_api->set_property(session, "nova_qp_click",
                             std::to_string(value).c_str());
      rime_api->process_key(session, kKeyF20, 0);
      break;
    case NOVA_ACT_IDLE:
      rime_api->set_property(session, "nova_idle_fired", "1");
      rime_api->process_key(session, kKeyF20, 0);
      break;
    default:
      return;
  }
  _FinishServerUIAction(m_active_session);
}

void RimeWithWeaselHandler::HandleServerUICallback(size_t* const sel,
                                                   size_t* const hov,
                                                   bool* const next,
                                                   bool* const scroll_next) {
  if (m_disabled || !m_active_session)
    return;
  auto it = m_session_status_map.find(m_active_session);
  if (it == m_session_status_map.end() || !it->second.oop_ui ||
      !it->second.session_id)
    return;
  const SessionStatus& st = it->second;
  const RimeSessionId session = st.session_id;
  if (sel) {
    rime_api->select_candidate_on_current_page(session, *sel);
  } else if (hov) {
    rime_api->highlight_candidate_on_current_page(session, *hov);
  } else if (scroll_next) {
    if (st.style.paging_on_scroll) {
      rime_api->change_page(session, !(*scroll_next));
    } else {
      RIME_STRUCT(RimeContext, ctx);
      if (rime_api->get_context(session, &ctx)) {
        const int cur = ctx.menu.highlighted_candidate_index;
        const int cnt = ctx.menu.num_candidates;
        rime_api->free_context(&ctx);
        const bool is_reposition = m_ui ? m_ui->GetIsReposition() : false;
        int offset = (*scroll_next ? 1 : -1) * (is_reposition ? -1 : 1);
        int idx = cur + offset;
        if (idx >= 0 && idx < cnt) {
          rime_api->highlight_candidate_on_current_page(session, (size_t)idx);
        } else {
          rime_api->process_key(session, (idx < 0) ? ibus::Up : ibus::Down, 0);
        }
      }
    }
  } else if (next) {
    rime_api->change_page(session, !(*next));
  } else {
    return;
  }
  _FinishServerUIAction(m_active_session);
}

bool RimeWithWeaselHandler::_IsDeployerRunning() {
  HANDLE hMutex = CreateMutex(NULL, TRUE, L"NovaDeployerMutex");
  bool deployer_detected = hMutex && GetLastError() == ERROR_ALREADY_EXISTS;
  if (hMutex) {
    CloseHandle(hMutex);
  }
  return deployer_detected;
}

void RimeWithWeaselHandler::_UpdateUI(WeaselSessionId ipc_id) {
  // if m_ui nullptr, _UpdateUI meaningless
  if (!m_ui)
    return;

  Status weasel_status;
  Context weasel_context;

  RimeSessionId session_id = to_session_id(ipc_id);

  if (ipc_id == 0)
    weasel_status.disabled = m_disabled;

  _GetStatus(weasel_status, ipc_id, weasel_context);

  SessionStatus& session_status = get_session_status(ipc_id);
  if (rime_api->get_option(session_id, "inline_preedit"))
    session_status.style.client_caps |= INLINE_PREEDIT_CAPABLE;
  else
    session_status.style.client_caps &= ~INLINE_PREEDIT_CAPABLE;

  const bool show_msg =
      !(session_status.oop_ui && weasel_status.composing) &&
      _ShowMessage(weasel_context, weasel_status, session_status.style);
  if (!show_msg) {
    if (session_status.oop_ui) {
      if (weasel_status.composing) {
        _GetContext(weasel_context, session_id);
        if (!m_nova_missing_blocks.empty() && !nova::missing_glyph_notified()) {
          bool hit = HasCodepointInMissingBlocks(weasel_context.nova.tree,
                                                 m_nova_missing_blocks);
          if (!hit) {
            for (const auto& c : weasel_context.cinfo.candies) {
              if (HasCodepointInMissingBlocks(c.str, m_nova_missing_blocks)) {
                hit = true;
                break;
              }
            }
          }
          if (hit) {
            if (m_on_missing_glyph)
              m_on_missing_glyph();
          }
        }
        ServerUiSnapshot snap;
        snap.ctx = std::move(weasel_context);
        snap.status = weasel_status;
        snap.style = session_status.style;
        snap.has_style = true;
        snap.show = true;
        if (session_status.oop_positioned) {
          snap.has_rect = true;
          snap.rc = session_status.oop_rc;
          session_status.oop_visible = true;
          session_status.oop_has_pending_snapshot = false;
          m_ui->PostServerSnapshot(std::move(snap));
        } else {
          // Wait ~0.2ms for WeaselTSF's UpdateInputPosition(rc) so frame 1
          // renders at the exact new caret with zero flash (#2001).
          session_status.oop_pending_snapshot = std::move(snap);
          session_status.oop_has_pending_snapshot = true;
        }
      } else {
        session_status.oop_positioned = false;
        session_status.oop_visible = false;
        session_status.oop_has_pending_snapshot = false;
        _HideServerUI(true);
      }
    } else {
      // AppContainer / UWP in-process client: never mutate or resize the hidden
      // server panel from pipe worker threads (#1852, #1906, #1963).
      if (m_ui->IsShown() && !m_ui->IsCountingDown())
        _HideServerUI(true);
    }
  }

  _NotifyTray(session_status.style, weasel_status);

  {
    std::lock_guard<std::mutex> lock(m_notifier_mutex);
    m_message_type.clear();
    m_message_value.clear();
    m_message_label.clear();
    m_option_name.clear();
  }
}

void RimeWithWeaselHandler::_LoadSchemaSpecificSettings(
    WeaselSessionId ipc_id,
    const std::string& schema_id) {
  if (!m_ui)
    return;
  RimeConfig config;
  if (!rime_api->schema_open(schema_id.c_str(), &config))
    return;
  _UpdateShowNotifications(&config);
  SessionStatus& session_status = get_session_status(ipc_id);
  session_status.style = m_base_style;
  LoadWeaselUIStyle(&config, session_status.style, false);
  UIStyle& style = session_status.style;
  // load schema color style config
  const int BUF_SIZE = 255;
  char buffer[BUF_SIZE + 1] = {0};
  const auto update_color_scheme = [&]() {
    std::string color_name(buffer);
    RimeConfigIterator preset = {0};
    if (rime_api->config_begin_map(
            &preset, &config, ("preset_color_schemes/" + color_name).c_str())) {
      _UpdateUIStyleColor(&config, style, color_name);
      rime_api->config_end(&preset);
    } else {
      RimeConfig weaselconfig;
      if (rime_api->config_open("weasel", &weaselconfig)) {
        _UpdateUIStyleColor(&weaselconfig, style, color_name);
        rime_api->config_close(&weaselconfig);
      }
    }
  };
  const char* key =
      m_current_dark_mode ? "style/color_scheme_dark" : "style/color_scheme";
  if (rime_api->config_get_string(&config, key, buffer, BUF_SIZE))
    update_color_scheme();
  // load schema icon start
  {
    const auto load_icon = [](RimeConfig& config, const char* key1,
                              const char* key2) {
      const auto user_dir = WeaselUserDataPath();
      const auto shared_dir = WeaselSharedDataPath();
      const int BUF_SIZE = 255;
      char buffer[BUF_SIZE + 1] = {0};
      if (rime_api->config_get_string(&config, key1, buffer, BUF_SIZE) ||
          (key2 != NULL &&
           rime_api->config_get_string(&config, key2, buffer, BUF_SIZE))) {
        auto resource = u8tow(buffer);
        if (fs::is_regular_file(user_dir / resource))
          return (user_dir / resource).wstring();
        else if (fs::is_regular_file(shared_dir / resource))
          return (shared_dir / resource).wstring();
      }
      return std::wstring();
    };
    style.current_zhung_icon =
        load_icon(config, "schema/icon", "schema/zhung_icon");
    style.current_ascii_icon = load_icon(config, "schema/ascii_icon", NULL);
    style.current_full_icon = load_icon(config, "schema/full_icon", NULL);
    style.current_half_icon = load_icon(config, "schema/half_icon", NULL);
  }
  // load schema icon end
  rime_api->config_close(&config);
}

void RimeWithWeaselHandler::_LoadAppInlinePreeditSet(WeaselSessionId ipc_id,
                                                     bool ignore_app_name) {
  SessionStatus& session_status = get_session_status(ipc_id);
  RimeSessionId session_id = session_status.session_id;
  char _app_name[256] = {0};
  std::string app_name;
  if (rime_api->get_property(session_id, "client_app", _app_name,
                             sizeof(_app_name) - 1)) {
    app_name = _app_name;
  }
  if (!ignore_app_name && m_last_app_name == app_name)
    return;
  m_last_app_name = app_name;
  bool inline_preedit = session_status.style.inline_preedit;
  bool found = false;
  if (!app_name.empty()) {
    auto it = m_app_options.find(app_name);
    if (it != m_app_options.end()) {
      AppOptions& options(m_app_options[it->first]);
      for (const auto& pair : options) {
        if (pair.first == "inline_preedit") {
          rime_api->set_option(session_id, pair.first.c_str(),
                               Bool(pair.second));
          session_status.style.inline_preedit = Bool(pair.second);
          found = true;
          break;
        }
      }
    }
  }
  if (!found) {
    session_status.style.inline_preedit = m_base_style.inline_preedit;
    // load from schema.
    RIME_STRUCT(RimeStatus, status);
    if (rime_api->get_status(session_id, &status)) {
      std::string schema_id = status.schema_id;
      RimeConfig config;
      if (rime_api->schema_open(schema_id.c_str(), &config)) {
        Bool value = False;
        if (rime_api->config_get_bool(&config, "style/inline_preedit",
                                      &value)) {
          session_status.style.inline_preedit = value;
        }
        rime_api->config_close(&config);
      }
      rime_api->free_status(&status);
    }
    _NovaInlineOverride(session_status.style);
  } else if (session_status.style.inline_preedit &&
             nova::inline_candidate() == 1) {
    session_status.style.preedit_type = UIStyle::PREVIEW;
  }
  if (session_status.style.inline_preedit != inline_preedit)
    _UpdateInlinePreeditStatus(ipc_id);
}

bool RimeWithWeaselHandler::_ShowMessage(Context& ctx,
                                         Status& status,
                                         const UIStyle& style) {
  std::lock_guard<std::mutex> lock(m_notifier_mutex);
  if (m_message_type.empty() || m_message_value.empty())
    return m_ui->IsCountingDown();
  // show as auxiliary string
  std::wstring& tips(ctx.aux.str);
  bool show_icon = false;
  if (m_message_type == "deploy") {
    if (m_message_value == "start")
      if (GetThreadUILanguage() == MAKELANGID(LANG_ENGLISH, SUBLANG_ENGLISH_US))
        tips = L"Deploying RIME";
      else
        tips = L"正在部署 RIME";
    else if (m_message_value == "success")
      if (GetThreadUILanguage() == MAKELANGID(LANG_ENGLISH, SUBLANG_ENGLISH_US))
        tips = L"Deployed";
      else
        tips = L"部署完成";
    else if (m_message_value == "failure") {
      if (GetThreadUILanguage() ==
          MAKELANGID(LANG_CHINESE, SUBLANG_CHINESE_TRADITIONAL))
        tips = L"有錯誤，請查看日誌 %TEMP%\\rime.nova\\rime.nova.*.INFO";
      else if (GetThreadUILanguage() ==
               MAKELANGID(LANG_CHINESE, SUBLANG_CHINESE_SIMPLIFIED))
        tips = L"有错误，请查看日志 %TEMP%\\rime.nova\\rime.nova.*.INFO";
      else
        tips =
            L"There is an error, please check the logs "
            L"%TEMP%\\rime.nova\\rime.nova.*.INFO";
    }
  } else if (m_message_type == "schema") {
    tips = /*L"【" + */ status.schema_name /* + L"】"*/;
  } else if (m_message_type == "option") {
    status.type = SCHEMA;
    if (m_message_value == "!ascii_mode") {
      show_icon = true;
    } else if (m_message_value == "ascii_mode") {
      show_icon = true;
    } else
      tips = u8tow(m_message_label);

    if (m_message_value == "full_shape" || m_message_value == "!full_shape")
      status.type = FULL_SHAPE;
  }
  auto counter = m_ui->IsCountingDown();
  if (!show_icon && counter)
    return counter;
  auto foption = m_show_notifications.find(m_option_name);
  auto falways = m_show_notifications.find("always");
  if ((!add_session && (foption != m_show_notifications.end() ||
                        falways != m_show_notifications.end())) ||
      m_message_type == "deploy") {
    ServerUiSnapshot snap;
    snap.ctx = ctx;
    snap.status = status;
    snap.style = style;
    snap.has_style = true;
    snap.show = true;
    snap.is_notification = true;
    snap.timeout_ms = m_show_notifications_time;
    m_ui->PostServerSnapshot(std::move(snap));
    return true;
  } else {
    return m_ui->IsCountingDown();
  }
}
inline std::string _GetLabelText(const std::vector<Text>& labels,
                                 int id,
                                 const wchar_t* format) {
  if (id < 0 || static_cast<size_t>(id) >= labels.size())
    return {};
  const std::wstring& lbl = labels[id].str;
  if (!format || !*format)
    return wtou8(lbl);
  std::wstring fmt(format);
  const size_t pos = fmt.find(L"%s");
  if (pos != std::wstring::npos) {
    fmt.replace(pos, 2, lbl);
    return wtou8(fmt);
  }
  return wtou8(lbl);
}

bool RimeWithWeaselHandler::_Respond(WeaselSessionId ipc_id, EatLine eat) {
  std::wstring body;
  body.reserve(4096);
  std::vector<const char*> actions;
  actions.reserve(8);

  SessionStatus& session_status = get_session_status(ipc_id);
  RimeSessionId session_id = session_status.session_id;
  std::string commit_text;
  if (!session_status.oop_pending_commit.empty()) {
    commit_text.swap(session_status.oop_pending_commit);
  }
  if (!m_nova_pending_commit.empty()) {
    commit_text += m_nova_pending_commit;
    m_nova_pending_commit.clear();
  }
  RIME_STRUCT(RimeCommit, commit);
  if (rime_api->get_commit(session_id, &commit)) {
    commit_text += commit.text;
    rime_api->free_commit(&commit);
  }
  if (!commit_text.empty()) {
    actions.push_back("commit");
    std::wstring commit_text_w = escape_string(u8tow(commit_text.c_str()));
    body.append(L"commit=").append(commit_text_w).append(L"\n");
  }

  bool is_composing = false;
  RIME_STRUCT(RimeStatus, status);
  static const std::wstring Bool_wstring[] = {L"0", L"1"};
  if (rime_api->get_status(session_id, &status)) {
    is_composing = !!status.is_composing;
    actions.push_back("status");
    body.append(L"status.ascii_mode=")
        .append(Bool_wstring[!!status.is_ascii_mode])
        .append(L"\n")
        .append(L"status.composing=")
        .append(Bool_wstring[!!status.is_composing])
        .append(L"\n")
        .append(L"status.disabled=")
        .append(Bool_wstring[!!status.is_disabled])
        .append(L"\n")
        .append(L"status.full_shape=")
        .append(Bool_wstring[!!status.is_full_shape])
        .append(L"\n")
        .append(L"status.schema_id=")
        .append(status.schema_id ? u8tow(status.schema_id) : std::wstring())
        .append(L"\n");
    if (m_global_ascii_mode &&
        (session_status.status.is_ascii_mode != status.is_ascii_mode)) {
      for (auto& pair : m_session_status_map) {
        if (pair.first != ipc_id)
          rime_api->set_option(to_session_id(pair.first), "ascii_mode",
                               !!status.is_ascii_mode);
      }
    }
    session_status.status = status;
    rime_api->free_status(&status);
  }

  RIME_STRUCT(RimeContext, ctx);
  if (rime_api->get_context(session_id, &ctx)) {
    bool has_candidates = ctx.menu.num_candidates > 0;
    CandidateInfo cinfo;
    if (has_candidates) {
      _GetCandidateInfo(cinfo, ctx, session_id);
    }
    if (is_composing) {
      const auto& preedit = ctx.composition.preedit;
      const auto& start = ctx.composition.sel_start;
      const auto& end = ctx.composition.sel_end;
      const auto& cursor = ctx.composition.cursor_pos;
      static const auto u8towstring = [](const char* u8str, int len = 0) {
        return std::to_wstring(utf8towcslen(u8str, len));
      };
      actions.push_back("ctx");
      switch (session_status.style.preedit_type) {
        case UIStyle::PREVIEW: {
          if (ctx.commit_text_preview) {
            // 繁体输出：转换后长度不变才用（光标下标按字数算）。
            const std::string preview_raw = ctx.commit_text_preview;
            const std::string preview_out =
                NovaOutputU8(NovaOutputConfig(session_id), preview_raw);
            const char* first_utf8 =
                utf8towcslen(preview_out.c_str(), (int)preview_out.size()) ==
                        utf8towcslen(preview_raw.c_str(),
                                     (int)preview_raw.size())
                    ? preview_out.c_str()
                    : ctx.commit_text_preview;
            const size_t first_len = std::strlen(first_utf8);
            const std::wstring first_w = escape_string(u8tow(first_utf8));
            const std::wstring tmp = u8towstring(first_utf8, (int)first_len);
            body.append(L"ctx.preedit=")
                .append(first_w)
                .append(L"\n")
                .append(L"ctx.preedit.cursor=")
                .append(u8towstring(first_utf8, 0))
                .append(L",")
                .append(tmp)
                .append(L",")
                .append(tmp)
                .append(L"\n");
            break;
          }
          // no preview, fall back to composition
        }
        case UIStyle::COMPOSITION: {
          body.append(L"ctx.preedit=")
              .append(escape_string(u8tow(preedit)))
              .append(L"\n");
          if (start <= end) {
            body.append(L"ctx.preedit.cursor=")
                .append(u8towstring(preedit, start))
                .append(L",")
                .append(u8towstring(preedit, end))
                .append(L",")
                .append(u8towstring(preedit, cursor))
                .append(L"\n");
          }
          break;
        }
        case UIStyle::PREVIEW_ALL: {
          body.append(L"ctx.preedit=")
              .append(escape_string(u8tow(preedit)))
              .append(L"  [");
          auto label_valid = session_status.style.label_font_point > 0;
          auto comment_valid = session_status.style.comment_font_point > 0;
          const std::wstring mark_text_w =
              session_status.style.mark_text.empty()
                  ? std::wstring(L"*")
                  : session_status.style.mark_text;
          for (auto i = 0; i < ctx.menu.num_candidates; i++) {
            std::wstring label_w;
            if (label_valid) {
              wchar_t buf_lbl[128];
              swprintf_s<128>(buf_lbl,
                              session_status.style.label_text_format.c_str(),
                              cinfo.labels.at(i).str.c_str());
              label_w = std::wstring(buf_lbl);
            }
            std::wstring comment_w =
                comment_valid ? cinfo.comments.at(i).str : std::wstring();
            std::wstring prefix_w = (i != ctx.menu.highlighted_candidate_index)
                                        ? std::wstring()
                                        : mark_text_w;
            body.append(L" ")
                .append(prefix_w)
                .append(escape_string(label_w))
                .append(escape_string(u8tow(ctx.menu.candidates[i].text)))
                .append(L" ")
                .append(escape_string(comment_w));
          }
          body.append(L" ]\n");
          if (start <= end) {
            body.append(L"ctx.preedit.cursor=")
                .append(u8towstring(preedit, start))
                .append(L",")
                .append(u8towstring(preedit, end))
                .append(L",")
                .append(u8towstring(preedit, cursor))
                .append(L"\n");
          }
          break;
        }
      }
    }
    if (has_candidates) {
      body.append(L"ctx.cand=")
          .append(nova_wire::EncodeCandidateInfo(cinfo))
          .append(L"\n");
    }
    if (is_composing && !session_status.oop_ui) {
      NovaData nova;
      if (FillNovaData(session_id, nova)) {
        body.append(L"ctx.nova.input=")
            .append(escape_string(nova.input))
            .append(L"\n");
        if (nova.has_tree)
          body.append(L"ctx.nova.tree=")
              .append(escape_string(nova.tree))
              .append(L"\n");
        if (nova.has_list)
          body.append(L"ctx.nova.list=")
              .append(escape_string(nova.list))
              .append(L"\n");
        if (nova.has_cursor)
          body.append(L"ctx.nova.cursor=")
              .append(escape_string(nova.cursor))
              .append(L"\n");
        if (nova.has_raw)
          body.append(L"ctx.nova.qp_raw=")
              .append(escape_string(nova.qp_raw))
              .append(L"\n");
        if (nova.has_map)
          body.append(L"ctx.nova.qp_map=")
              .append(escape_string(nova.qp_map))
              .append(L"\n");
        if (!nova.pending_prefix.empty())
          body.append(L"ctx.nova.pending_prefix=")
              .append(escape_string(nova.pending_prefix))
              .append(L"\n");
        if (!nova.alt_label_start.empty())
          body.append(L"ctx.nova.alt_label_start=")
              .append(escape_string(nova.alt_label_start))
              .append(L"\n");
        if (nova.has_caret)
          body.append(L"ctx.nova.qp_caret=")
              .append(escape_string(nova.qp_caret))
              .append(L"\n");
        if (nova.idle_ms > 0)
          body.append(L"ctx.nova.idle_ms=")
              .append(std::to_wstring(nova.idle_ms))
              .append(L"\n");
      }
    }
    rime_api->free_context(&ctx);
  }

  // configuration information
  actions.push_back("config");
  body.append(L"config.inline_preedit=")
      .append(std::to_wstring((int)session_status.style.inline_preedit))
      .append(L"\n");

  // style
  if (!session_status.__synced) {
    actions.push_back("style");
    body.append(L"style=")
        .append(nova_wire::EncodeUIStyle(session_status.style))
        .append(L"\n");
    session_status.__synced = true;
  }

  // summarize: send header first to avoid vector head-insert cost
  std::wstring header;
  if (actions.empty()) {
    header = L"action=noop\n";
  } else {
    std::string actionList;
    actionList.reserve(64);
    for (size_t i = 0; i < actions.size(); ++i) {
      if (i > 0)
        actionList += ',';
      actionList += actions[i];
    }
    header = std::wstring(L"action=") + u8tow(actionList) + L"\n";
  }
  if (!eat(header))
    return false;

  body.append(L".\n");
  if (!eat(body))
    return false;

  return true;
}

// Blend foreground and background ARGB colors taking alpha into account.
// Returns an ABGR COLORREF with premultiplied alpha blended result.
static inline COLORREF blend_colors(COLORREF fcolor, COLORREF bcolor) {
  // Extract ARGB channels from both colors.
  BYTE fA = (fcolor >> 24) & 0xFF;
  BYTE fB = (fcolor >> 16) & 0xFF;
  BYTE fG = (fcolor >> 8) & 0xFF;
  BYTE fR = fcolor & 0xFF;
  BYTE bA = (bcolor >> 24) & 0xFF;
  BYTE bB = (bcolor >> 16) & 0xFF;
  BYTE bG = (bcolor >> 8) & 0xFF;
  BYTE bR = bcolor & 0xFF;
  // Convert alpha to [0,1]
  float fAlpha = fA / 255.0f;
  float bAlpha = bA / 255.0f;
  // Result alpha
  float retAlpha = fAlpha + (1 - fAlpha) * bAlpha;
  if (retAlpha <= 1e-6f) {
    // Fully transparent result — return background unchanged as fallback.
    return bcolor;
  }
  auto mix = [&](float fc, float bc) -> BYTE {
    return static_cast<BYTE>((fc * fAlpha + bc * bAlpha * (1 - fAlpha)) /
                             retAlpha);
  };
  BYTE retR = mix(fR, bR);
  BYTE retG = mix(fG, bG);
  BYTE retB = mix(fB, bB);
  BYTE outA = static_cast<BYTE>(retAlpha * 255.0f);
  return (static_cast<COLORREF>(outA) << 24) | (retB << 16) | (retG << 8) |
         retR;
}
// parse color value, with fallback value
static Bool _RimeGetColor(RimeConfig* config,
                          const std::string& key,
                          int& value,
                          const ColorFormat& fmt,
                          const unsigned int& fallback) {
  char color[256] = {0};
  if (!rime_api->config_get_string(config, key.c_str(), color, 256)) {
    value = fallback;
    return False;
  }
  unsigned int parsed = 0;
  if (!ParseColorValue(std::string(color), fmt, &parsed)) {
    value = fallback;
    return False;
  }
  value = static_cast<int>(parsed);
  return True;
}

template <typename T, size_t N>
using Array = std::array<std::pair<const char*, T>, N>;

// parset bool type configuration to T type value trueValue / falseValue
template <typename T>
void _RimeGetBool(RimeConfig* config,
                  const char* key,
                  bool cond,
                  T& value,
                  const T& trueValue = true,
                  const T& falseValue = false) {
  Bool tempb = False;
  if (rime_api->config_get_bool(config, key, &tempb) || cond)
    value = (!!tempb) ? trueValue : falseValue;
}
// parse string option to T type value, with fallback
template <typename T, size_t N>
void _RimeParseStringOptWithFallback(RimeConfig* config,
                                     const char* key,
                                     T& value,
                                     const Array<T, N>& arr,
                                     const T& fallback) {
  char str_buff[256] = {0};
  if (rime_api->config_get_string(config, key, str_buff, 255)) {
    for (size_t i = 0; i < N; ++i) {
      if (strcmp(arr[i].first, str_buff) == 0) {
        value = arr[i].second;
        return;
      }
    }
  }
  value = fallback;
}

template <typename T>
void _RimeGetIntStr(RimeConfig* config,
                    const char* key,
                    T& value,
                    const char* fb_key = nullptr,
                    const void* fb_value = nullptr,
                    const std::function<void(T&)>& func = nullptr) {
  if constexpr (std::is_same<T, int>::value) {
    if (!rime_api->config_get_int(config, key, &value) && fb_key != 0)
      rime_api->config_get_int(config, fb_key, &value);
  } else if constexpr (std::is_same<T, std::wstring>::value) {
    const int BUF_SIZE = 2047;
    char buffer[BUF_SIZE + 1] = {0};
    if (rime_api->config_get_string(config, key, buffer, BUF_SIZE) ||
        rime_api->config_get_string(config, fb_key, buffer, BUF_SIZE)) {
      value = u8tow(buffer);
    } else if (fb_value) {
      value = *(T*)fb_value;
    }
  }
  if (func)
    func(value);
}

// Helper to iterate a Rime map and invoke callback with key/path
static void ForEachRimeMap(
    RimeConfig* config,
    const std::string& path,
    const std::function<void(const char* key, const char* child_path)>& cb) {
  RimeConfigIterator iter;
  if (!rime_api->config_begin_map(&iter, config, path.c_str()))
    return;
  while (rime_api->config_next(&iter)) {
    cb(iter.key, iter.path);
  }
  rime_api->config_end(&iter);
}

// Helper to iterate a Rime list and invoke callback with item path
static void ForEachRimeList(
    RimeConfig* config,
    const std::string& path,
    const std::function<void(const char* item_path)>& cb) {
  RimeConfigIterator iter;
  if (!rime_api->config_begin_list(&iter, config, path.c_str()))
    return;
  while (rime_api->config_next(&iter)) {
    cb(iter.path);
  }
  rime_api->config_end(&iter);
}

void RimeWithWeaselHandler::_UpdateShowNotifications(RimeConfig* config,
                                                     bool initialize) {
  Bool show_notifications = true;
  if (initialize)
    m_show_notifications_base.clear();
  m_show_notifications.clear();

  if (rime_api->config_get_bool(config, "show_notifications",
                                &show_notifications)) {
    // config read as bool, for global all on or off
    if (show_notifications)
      m_show_notifications["always"] = true;
    if (initialize)
      m_show_notifications_base = m_show_notifications;
  } else {
    // read as list using helper
    ForEachRimeList(config, "show_notifications", [&](const char* item_path) {
      char buffer[256] = {0};
      if (rime_api->config_get_string(config, item_path, buffer, 256))
        m_show_notifications[std::string(buffer)] = true;
    });
    if (initialize)
      m_show_notifications_base = m_show_notifications;
    if (m_show_notifications.empty()) {
      // not configured, or incorrect type
      if (initialize)
        m_show_notifications_base["always"] = true;
      m_show_notifications = m_show_notifications_base;
    }
  }
}

// Load style parameters from `config` into `style`. When `initialize` is true,
// unset values are replaced with defaults; otherwise existing values are kept.
// A non-empty `color_scheme` selects that scheme instead of the active one.
void LoadWeaselUIStyle(RimeConfig* config,
                       UIStyle& style,
                       bool initialize,
                       const std::string& color_scheme) {
  if (!rime_api)
    rime_api = rime_get_api();
  if (!rime_api || !config)
    return;
  const std::function<void(std::wstring&)> rmspace = [](std::wstring& str) {
    str = std::regex_replace(str, std::wregex(L"\\s*(,|:|^|$)\\s*"), L"$1");
  };
  const std::function<void(int&)> _abs = [](int& value) { value = abs(value); };
  // get font faces
  _RimeGetIntStr(config, "style/font_face", style.font_face, 0, 0, rmspace);
  std::wstring* const pFallbackFontFace = initialize ? &style.font_face : NULL;
  _RimeGetIntStr(config, "style/label_font_face", style.label_font_face, 0,
                 pFallbackFontFace, rmspace);
  _RimeGetIntStr(config, "style/comment_font_face", style.comment_font_face, 0,
                 pFallbackFontFace, rmspace);
  // able to set label font/comment font empty, force fallback to font face.
  if (style.label_font_face.empty())
    style.label_font_face = style.font_face;
  if (style.comment_font_face.empty())
    style.comment_font_face = style.font_face;
  // get font points
  _RimeGetIntStr(config, "style/font_point", style.font_point);
  if (style.font_point <= 0)
    style.font_point = 12;
  _RimeGetIntStr(config, "style/label_font_point", style.label_font_point,
                 "style/font_point", 0, _abs);
  _RimeGetIntStr(config, "style/comment_font_point", style.comment_font_point,
                 "style/font_point", 0, _abs);
  _RimeGetIntStr(config, "style/candidate_abbreviate_length",
                 style.candidate_abbreviate_length, 0, 0, _abs);
  _RimeGetBool(config, "style/inline_preedit", initialize,
               style.inline_preedit);
  _RimeGetBool(config, "style/vertical_auto_reverse", initialize,
               style.vertical_auto_reverse);
  static constexpr Array<UIStyle::PreeditType, 3> _preeditArr = {
      {{"composition", UIStyle::COMPOSITION},
       {"preview", UIStyle::PREVIEW},
       {"preview_all", UIStyle::PREVIEW_ALL}}};
  _RimeParseStringOptWithFallback(config, "style/preedit_type",
                                  style.preedit_type, _preeditArr,
                                  style.preedit_type);
  static constexpr Array<UIStyle::AntiAliasMode, 5> _aliasModeArr = {
      {{"force_dword", UIStyle::FORCE_DWORD},
       {"cleartype", UIStyle::CLEARTYPE},
       {"grayscale", UIStyle::GRAYSCALE},
       {"aliased", UIStyle::ALIASED},
       {"default", UIStyle::DEFAULT}}};
  _RimeParseStringOptWithFallback(config, "style/antialias_mode",
                                  style.antialias_mode, _aliasModeArr,
                                  style.antialias_mode);
  static constexpr Array<UIStyle::HoverType, 3> _hoverTypeArr = {
      {{"none", UIStyle::HoverType::NONE},
       {"semi_hilite", UIStyle::HoverType::SEMI_HILITE},
       {"hilite", UIStyle::HoverType::HILITE}}};
  _RimeParseStringOptWithFallback(config, "style/hover_type", style.hover_type,
                                  _hoverTypeArr, style.hover_type);
  static constexpr Array<UIStyle::LayoutAlignType, 3> _alignType = {
      {{"top", UIStyle::ALIGN_TOP},
       {"center", UIStyle::ALIGN_CENTER},
       {"bottom", UIStyle::ALIGN_BOTTOM}}};
  _RimeParseStringOptWithFallback(config, "style/layout/align_type",
                                  style.align_type, _alignType,
                                  style.align_type);
  _RimeGetBool(config, "style/display_tray_icon", initialize,
               style.display_tray_icon);
  _RimeGetBool(config, "style/ascii_tip_follow_cursor", initialize,
               style.ascii_tip_follow_cursor);
  _RimeGetBool(config, "style/horizontal", initialize, style.layout_type,
               UIStyle::LAYOUT_HORIZONTAL, UIStyle::LAYOUT_VERTICAL);
  _RimeGetBool(config, "style/paging_on_scroll", initialize,
               style.paging_on_scroll);
  _RimeGetBool(config, "style/click_to_capture", initialize,
               style.click_to_capture, true, false);
  bool fullscreen = false;
  _RimeGetBool(config, "style/fullscreen", false, fullscreen);
  bool vertical_text = false;
  _RimeGetBool(config, "style/vertical_text", false, vertical_text);
  if (vertical_text) {
    if (fullscreen) {
      style.layout_type = UIStyle::LAYOUT_VERTICAL_TEXT_FULLSCREEN;
    } else {
      style.layout_type = UIStyle::LAYOUT_VERTICAL_TEXT;
    }
  } else {
    if (fullscreen) {
      style.layout_type = (style.layout_type == UIStyle::LAYOUT_HORIZONTAL)
                              ? UIStyle::LAYOUT_HORIZONTAL_FULLSCREEN
                              : UIStyle::LAYOUT_VERTICAL_FULLSCREEN;
    }
  }
  _RimeGetBool(config, "style/vertical_text_left_to_right", false,
               style.vertical_text_left_to_right);
  _RimeGetBool(config, "style/vertical_text_with_wrap", false,
               style.vertical_text_with_wrap);
  _RimeGetBool(config, "style/vertical_right_to_left", initialize,
               style.vertical_right_to_left);
  static constexpr Array<bool, 2> _text_orientation = {
      {{"horizontal", false}, {"vertical", true}}};
  bool _text_orientation_bool = false;
  _RimeParseStringOptWithFallback(config, "style/text_orientation",
                                  _text_orientation_bool, _text_orientation,
                                  _text_orientation_bool);
  if (_text_orientation_bool) {
    if (fullscreen) {
      style.layout_type = UIStyle::LAYOUT_VERTICAL_TEXT_FULLSCREEN;
    } else {
      style.layout_type = UIStyle::LAYOUT_VERTICAL_TEXT;
    }
  }
  _RimeGetIntStr(config, "style/label_format", style.label_text_format);
  _RimeGetIntStr(config, "style/mark_text", style.mark_text);
  _RimeGetIntStr(config, "style/layout/baseline", style.baseline, 0, 0, _abs);
  _RimeGetIntStr(config, "style/layout/linespacing", style.linespacing, 0, 0,
                 _abs);
  _RimeGetIntStr(config, "style/layout/min_width", style.min_width, 0, 0, _abs);
  _RimeGetIntStr(config, "style/layout/max_width", style.max_width, 0, 0, _abs);
  _RimeGetIntStr(config, "style/layout/min_height", style.min_height, 0, 0,
                 _abs);
  _RimeGetIntStr(config, "style/layout/max_height", style.max_height, 0, 0,
                 _abs);
  // layout (alternative to style/horizontal)
  static constexpr Array<UIStyle::LayoutType, 6> _layoutArr = {
      {{"vertical", UIStyle::LAYOUT_VERTICAL},
       {"horizontal", UIStyle::LAYOUT_HORIZONTAL},
       {"vertical_text", UIStyle::LAYOUT_VERTICAL_TEXT},
       {"vertical+fullscreen", UIStyle::LAYOUT_VERTICAL_FULLSCREEN},
       {"horizontal+fullscreen", UIStyle::LAYOUT_HORIZONTAL_FULLSCREEN},
       {"vertical_text+fullscreen", UIStyle::LAYOUT_VERTICAL_TEXT_FULLSCREEN}}};
  _RimeParseStringOptWithFallback(config, "style/layout/type",
                                  style.layout_type, _layoutArr,
                                  style.layout_type);
  // Keep fullscreen vertical-text mode stable even when layout/type is also
  // set. Otherwise layout/type can override the earlier
  // fullscreen+vertical_text combination and cause unintended column wrapping
  // behavior.
  if (fullscreen && (vertical_text || _text_orientation_bool)) {
    style.layout_type = UIStyle::LAYOUT_VERTICAL_TEXT_FULLSCREEN;
  }
  // disable max_width when full screen
  if (style.layout_type == UIStyle::LAYOUT_HORIZONTAL_FULLSCREEN ||
      style.layout_type == UIStyle::LAYOUT_VERTICAL_FULLSCREEN) {
    style.max_width = 0;
    style.inline_preedit = false;
  }
  _RimeGetIntStr(config, "style/layout/border", style.border,
                 "style/layout/border_width", 0, _abs);
  _RimeGetIntStr(config, "style/layout/margin_x", style.margin_x);
  _RimeGetIntStr(config, "style/layout/margin_y", style.margin_y);
  _RimeGetIntStr(config, "style/layout/spacing", style.spacing, 0, 0, _abs);
  _RimeGetIntStr(config, "style/layout/candidate_spacing",
                 style.candidate_spacing, 0, 0, _abs);
  _RimeGetIntStr(config, "style/layout/hilite_spacing", style.hilite_spacing, 0,
                 0, _abs);
  _RimeGetIntStr(config, "style/layout/hilite_padding_x",
                 style.hilite_padding_x, "style/layout/hilite_padding", 0,
                 _abs);
  _RimeGetIntStr(config, "style/layout/hilite_padding_y",
                 style.hilite_padding_y, "style/layout/hilite_padding", 0,
                 _abs);
  _RimeGetIntStr(config, "style/layout/shadow_radius", style.shadow_radius, 0,
                 0, _abs);
  _RimeGetIntStr(config, "style/layout/shadow_offset_x", style.shadow_offset_x);
  _RimeGetIntStr(config, "style/layout/shadow_offset_y", style.shadow_offset_y);
  // round_corner as alias of hilited_corner_radius
  _RimeGetIntStr(config, "style/layout/hilited_corner_radius",
                 style.round_corner, "style/layout/round_corner", 0, _abs);
  // corner_radius not set, fallback to round_corner
  _RimeGetIntStr(config, "style/layout/corner_radius", style.round_corner_ex,
                 "style/layout/round_corner", 0, _abs);
  // fix padding and spacing settings
  if (style.layout_type != UIStyle::LAYOUT_VERTICAL_TEXT) {
    // hilite_padding vs spacing
    // if hilite_padding over spacing, increase spacing
    style.spacing = max(style.spacing, style.hilite_padding_y * 2);
    // hilite_padding vs candidate_spacing
    if (style.layout_type == UIStyle::LAYOUT_VERTICAL_FULLSCREEN ||
        style.layout_type == UIStyle::LAYOUT_VERTICAL) {
      // vertical, if hilite_padding_y over candidate spacing,
      // increase candidate spacing
      style.candidate_spacing =
          max(style.candidate_spacing, style.hilite_padding_y * 2);
    } else {
      // horizontal, if hilite_padding_x over candidate
      // spacing, increase candidate spacing
      style.candidate_spacing =
          max(style.candidate_spacing, style.hilite_padding_x * 2);
    }
    // hilite_padding_x vs hilite_spacing
    if (!style.inline_preedit)
      style.hilite_spacing = max(style.hilite_spacing, style.hilite_padding_x);
  } else  // LAYOUT_VERTICAL_TEXT
  {
    // hilite_padding_x vs spacing
    // if hilite_padding over spacing, increase spacing
    style.spacing = max(style.spacing, style.hilite_padding_x * 2);
    // hilite_padding vs candidate_spacing
    // if hilite_padding_x over candidate
    // spacing, increase candidate spacing
    style.candidate_spacing =
        max(style.candidate_spacing, style.hilite_padding_x * 2);
    // vertical_text_with_wrap and hilite_padding_y over candidate_spacing
    if (style.vertical_text_with_wrap)
      style.candidate_spacing =
          max(style.candidate_spacing, style.hilite_padding_y * 2);
    // hilite_padding_y vs hilite_spacing
    if (!style.inline_preedit)
      style.hilite_spacing = max(style.hilite_spacing, style.hilite_padding_y);
  }
  if (style.layout_type == UIStyle::LAYOUT_VERTICAL_TEXT_FULLSCREEN) {
    style.max_height = 0;
  }
  // fix padding and margin settings
  int scale = style.margin_x < 0 ? -1 : 1;
  style.margin_x = scale * max(style.hilite_padding_x, abs(style.margin_x));
  scale = style.margin_y < 0 ? -1 : 1;
  style.margin_y = scale * max(style.hilite_padding_y, abs(style.margin_y));
  // get enhanced_position
  _RimeGetBool(config, "style/enhanced_position", initialize,
               style.enhanced_position, true, false);
  // get color scheme
  const int BUF_SIZE = 255;
  char buffer[BUF_SIZE + 1] = {0};
  if ((initialize && rime_api->config_get_string(config, "style/color_scheme",
                                                 buffer, BUF_SIZE)) ||
      !color_scheme.empty())
    _UpdateUIStyleColor(config, style, color_scheme);
}

static void _UpdateUIStyle(RimeConfig* config, UI* ui, bool initialize) {
  LoadWeaselUIStyle(config, ui->style(), initialize);
}
// load color configs to style, by "style/color_scheme" or specific scheme name
// "color" which is default empty
static bool _UpdateUIStyleColor(RimeConfig* config,
                                UIStyle& style,
                                const std::string& color) {
  if (!rime_api)
    rime_api = rime_get_api();
  if (!rime_api || !config)
    return false;
  const int BUF_SIZE = 255;
  char buffer[BUF_SIZE + 1] = {0};
  std::string color_mark = "style/color_scheme";
  // color scheme
  if (rime_api->config_get_string(config, color_mark.c_str(), buffer,
                                  BUF_SIZE) ||
      !color.empty()) {
    std::string prefix("preset_color_schemes/");
    prefix += (color.empty()) ? buffer : color;
    // define color format, default abgr if not set
    ColorFormat fmt = COLOR_ABGR;
    static constexpr Array<ColorFormat, 3> _colorFmt = {
        {{"argb", COLOR_ARGB}, {"rgba", COLOR_RGBA}, {"abgr", COLOR_ABGR}}};
    _RimeParseStringOptWithFallback(config, (prefix + "/color_format").c_str(),
                                    fmt, _colorFmt, COLOR_ABGR);
#define COLOR(key, value, fallback) \
  _RimeGetColor(config, (prefix + "/" + key), value, fmt, fallback)
    COLOR("back_color", style.back_color, 0xffffffff);
    COLOR("shadow_color", style.shadow_color, 0);
    COLOR("prevpage_color", style.prevpage_color, 0);
    COLOR("nextpage_color", style.nextpage_color, 0);
    COLOR("text_color", style.text_color, 0xff000000);
    COLOR("candidate_text_color", style.candidate_text_color, style.text_color);
    COLOR("candidate_back_color", style.candidate_back_color, 0);
    COLOR("border_color", style.border_color, style.text_color);
    COLOR("hilited_text_color", style.hilited_text_color, style.text_color);
    COLOR("hilited_back_color", style.hilited_back_color, style.back_color);
    COLOR("hilited_candidate_text_color", style.hilited_candidate_text_color,
          style.hilited_text_color);
    COLOR("hilited_candidate_back_color", style.hilited_candidate_back_color,
          style.hilited_back_color);
    COLOR("hilited_candidate_shadow_color",
          style.hilited_candidate_shadow_color, 0);
    COLOR("hilited_shadow_color", style.hilited_shadow_color, 0);
    COLOR("candidate_shadow_color", style.candidate_shadow_color, 0);
    COLOR("candidate_border_color", style.candidate_border_color, 0);
    COLOR("hilited_candidate_border_color",
          style.hilited_candidate_border_color, 0);
    COLOR("label_color", style.label_text_color,
          blend_colors(style.candidate_text_color, style.candidate_back_color));
    COLOR("hilited_label_color", style.hilited_label_text_color,
          blend_colors(style.hilited_candidate_text_color,
                       style.hilited_candidate_back_color));
    COLOR("comment_text_color", style.comment_text_color,
          style.label_text_color);
    COLOR("hilited_comment_text_color", style.hilited_comment_text_color,
          style.hilited_label_text_color);
    COLOR("hilited_mark_color", style.hilited_mark_color, 0);
#undef COLOR
    return true;
  }
  return false;
}
static void _LoadAppOptions(RimeConfig* config,
                            AppOptionsByAppName& app_options) {
  app_options.clear();
  ForEachRimeMap(
      config, "app_options", [&](const char* app_key, const char* app_path) {
        AppOptions& options(app_options[app_key]);
        ForEachRimeMap(
            config, app_path, [&](const char* opt_key, const char* opt_path) {
              Bool value = False;
              if (rime_api->config_get_bool(config, opt_path, &value)) {
                options[opt_key] = !!value;
              }
            });
      });
}

void RimeWithWeaselHandler::_GetStatus(Status& stat,
                                       WeaselSessionId ipc_id,
                                       Context& ctx) {
  SessionStatus& session_status = get_session_status(ipc_id);
  RimeSessionId session_id = session_status.session_id;
  RIME_STRUCT(RimeStatus, status);
  if (rime_api->get_status(session_id, &status)) {
    std::string schema_id = "";
    if (status.schema_id)
      schema_id = status.schema_id;
    stat.schema_name = u8tow(status.schema_name);
    stat.schema_id = u8tow(status.schema_id);
    stat.ascii_mode = !!status.is_ascii_mode;
    stat.composing = !!status.is_composing;
    stat.disabled = !!status.is_disabled;
    stat.full_shape = !!status.is_full_shape;
    if (schema_id != m_last_schema_id) {
      session_status.__synced = false;
      m_last_schema_id = schema_id;
      if (schema_id != ".default") {  // don't load for schema select menu
        bool inline_preedit = session_status.style.inline_preedit;
        _LoadSchemaSpecificSettings(ipc_id, schema_id);
        _LoadAppInlinePreeditSet(ipc_id, true);
        if (session_status.style.inline_preedit != inline_preedit)
          // in case of inline_preedit set in schema
          _UpdateInlinePreeditStatus(ipc_id);
        // refresh icon after schema changed
        _NotifyTray(session_status.style, stat);
        if (m_show_notifications.find("schema") != m_show_notifications.end() &&
            m_show_notifications_time > 0) {
          ServerUiSnapshot snap;
          snap.ctx = ctx;
          snap.ctx.aux.str = stat.schema_name;
          snap.status = stat;
          snap.style = session_status.style;
          snap.has_style = true;
          snap.show = true;
          snap.is_notification = true;
          snap.timeout_ms = m_show_notifications_time;
          m_ui->PostServerSnapshot(std::move(snap));
        }
      }
    }
    rime_api->free_status(&status);
  }
}

void RimeWithWeaselHandler::_GetContext(Context& weasel_context,
                                        RimeSessionId session_id) {
  RIME_STRUCT(RimeContext, ctx);
  if (rime_api->get_context(session_id, &ctx)) {
    if (ctx.composition.length > 0) {
      // 繁体输出：转换后长度不变才用，高亮范围按原文的下标算。
      const std::string preedit_out =
          NovaOutputU8(NovaOutputConfig(session_id), ctx.composition.preedit);
      weasel_context.preedit.str =
          utf8towcslen(preedit_out.c_str(), (int)preedit_out.size()) ==
                  utf8towcslen(ctx.composition.preedit,
                               (int)std::strlen(ctx.composition.preedit))
              ? u8tow(preedit_out.c_str())
              : u8tow(ctx.composition.preedit);
      if (ctx.composition.sel_start < ctx.composition.sel_end) {
        TextAttribute attr;
        attr.type = HIGHLIGHTED;
        attr.range.start =
            utf8towcslen(ctx.composition.preedit, ctx.composition.sel_start);
        attr.range.end =
            utf8towcslen(ctx.composition.preedit, ctx.composition.sel_end);

        weasel_context.preedit.attributes.push_back(attr);
      }
    }
    if (ctx.menu.num_candidates) {
      CandidateInfo& cinfo(weasel_context.cinfo);
      _GetCandidateInfo(cinfo, ctx, session_id);
      for (auto& cand : cinfo.candies)
        cand.str = unescape_string(cand.str);
      for (auto& label : cinfo.labels)
        label.str = unescape_string(label.str);
      for (auto& comment : cinfo.comments)
        comment.str = unescape_string(comment.str);
    }
    if (ctx.composition.length > 0)
      FillNovaData(session_id, weasel_context.nova);
    rime_api->free_context(&ctx);
  }
}

void RimeWithWeaselHandler::_UpdateInlinePreeditStatus(WeaselSessionId ipc_id) {
  if (!m_ui)
    return;
  SessionStatus& session_status = get_session_status(ipc_id);
  RimeSessionId session_id = session_status.session_id;
  // set inline_preedit option
  bool inline_preedit = session_status.style.inline_preedit;
  rime_api->set_option(session_id, "inline_preedit", Bool(inline_preedit));
  // show soft cursor on weasel panel but not inline
  rime_api->set_option(session_id, "soft_cursor", Bool(!inline_preedit));
}
