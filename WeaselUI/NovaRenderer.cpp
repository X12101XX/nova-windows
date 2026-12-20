#include "NovaRenderer.h"
#include "../NovaSkinRenderer/Api.h"
#include <NovaLoaderLock.h>
#include <NovaTheme.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <map>
#include <mutex>

using Microsoft::WRL::ComPtr;

namespace weasel {

namespace {

std::string ToUtf8(const std::wstring& w) {
  if (w.empty())
    return std::string();
  int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0,
                              nullptr, nullptr);
  std::string s(n, '\0');
  WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), &s[0], n, nullptr,
                      nullptr);
  return s;
}

std::wstring ToWide(const char* s) {
  if (!s || !*s)
    return std::wstring();
  int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, nullptr, 0);
  if (n <= 1)
    return std::wstring();
  std::wstring w(n - 1, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s, -1, &w[0], n);
  return w;
}

// Font family for the body: first entry of "A, B:range, C", without ranges.
std::wstring FirstFace(const std::wstring& faces) {
  size_t end = faces.find_first_of(L",:");
  std::wstring f = faces.substr(0, end);
  size_t a = f.find_first_not_of(L" \t");
  size_t b = f.find_last_not_of(L" \t");
  if (a == std::wstring::npos)
    return std::wstring();
  return f.substr(a, b - a + 1);
}

D2D1_COLOR_F ColorOf(const NovaUITheme* theme, NovaUIColor token) {
  double c[4];
  nova_ui_theme_color(theme, token, c);
  return D2D1::ColorF((float)c[0], (float)c[1], (float)c[2], (float)c[3]);
}

// Theme value as UTF-16; empty when missing. nova_ui_theme_get is not const.
std::wstring ThemeText(const std::shared_ptr<NovaUITheme>& theme,
                       const char* key) {
  if (!theme)
    return std::wstring();
  return ToWide(nova_ui_theme_get(theme.get(), key));
}

// nova-ui style for `style`: the theme's size and shapes when there is one.
NovaUIStyle UIStyleOf(const NovaRenderer::Style& style) {
  NovaUIStyle s = {style.font_size, style.linear ? 1 : 0,
                   style.show_share ? 1 : 0};
  if (style.theme) {
    nova_ui_theme_style(style.theme.get(), &s);
    s.font_size = s.font_size * 96.0 / 72.0;  // theme points -> logical px
  }
  return s;
}

// A window can be destroyed during DLL detach. As with D2D, defer resource
// release to the next safe entry on this rendering thread in that case.
struct SkinInstance {
  HMODULE module = nullptr;
  const nova_skin::Api* api = nullptr;
  void* handle = nullptr;
  SkinInstance* next = nullptr;

  ~SkinInstance() {
    if (handle)
      api->close(handle);
    if (module)
      FreeLibrary(module);
  }
};

thread_local SkinInstance* deferred_skins = nullptr;

struct SkinDeleter {
  void operator()(SkinInstance* skin) const noexcept {
    if (nova_win::IsLoaderLockHeld()) {
      skin->next = deferred_skins;
      deferred_skins = skin;
    } else {
      delete skin;
    }
  }
};
using SkinPtr = std::unique_ptr<SkinInstance, SkinDeleter>;

void DrainDeferredSkins() {
  if (!deferred_skins || nova_win::IsLoaderLockHeld())
    return;
  while (deferred_skins) {
    auto* skin = deferred_skins;
    deferred_skins = skin->next;
    delete skin;
  }
}

bool IsRegularFile(const std::filesystem::path& file) {
  const DWORD attrs = GetFileAttributesW(file.c_str());
  return attrs != INVALID_FILE_ATTRIBUTES &&
         !(attrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT));
}

SkinPtr OpenSkin(const std::filesystem::path& theme) {
#if !defined(_WIN64)
  return {};
#else
  if (!theme.is_absolute() || theme.filename() != L"theme.yaml" ||
      nova_win::IsLoaderLockHeld() ||
      !IsRegularFile(theme.parent_path() / L"skin.yaml"))
    return {};
  // Never search the hosting application, working directory or skin package.
  const auto file = nova_theme::renderer_path();
  if (!file.is_absolute() || !IsRegularFile(file))
    return {};
  SkinPtr skin(new SkinInstance);
  skin->module = LoadLibraryExW(
      file.c_str(), nullptr,
      LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
  if (!skin->module)
    return {};
  auto get_api = reinterpret_cast<nova_skin::GetApi>(
      GetProcAddress(skin->module, "NovaSkinGetApi"));
  const auto* api = get_api ? get_api(nova_skin::kVersion) : nullptr;
  if (!api || !api->open || !api->close || !api->arrange || !api->paint)
    return {};
  skin->api = api;
  skin->handle = api->open(theme.c_str());
  if (!skin->handle)
    return {};
  return skin;
#endif
}

// The renderer owns the only persistent reference to this mailbox. Replacing
// it on a theme revision, reset or teardown invalidates all older work, even
// when the theme path or HWND is reused. The worker never owns a view.
struct SkinResult {
  SkinPtr skin;
  enum class State { Loading, Ready, Failed };
  std::atomic<State> state{State::Loading};

  bool failed() const {
    return state.load(std::memory_order_acquire) == State::Failed;
  }
};

struct SkinRequest {
  std::filesystem::path path;
  HWND window;
  std::weak_ptr<SkinResult> destination;
};

// Allow a new selection to overtake one slow decode. Further changes replace
// the single queued request. Never hold this lock across IO, COM or DLL calls.
struct SkinQueue {
  std::mutex mutex;
  unsigned running = 0;
  std::unique_ptr<SkinRequest> next;
};

#if defined(_WIN64)
struct SkinWork {
  std::shared_ptr<SkinQueue> queue;
  std::unique_ptr<SkinRequest> request;
  HMODULE owner = nullptr;
};

void PrepareSkin(const SkinRequest& request) {
  if (request.destination.expired())
    return;
  SkinPtr skin;
  if (SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) {
    try {
      skin = OpenSkin(request.path);
    } catch (...) {
      // Optional artwork must not throw through the system callback.
    }
    CoUninitialize();
  }
  if (auto result = request.destination.lock()) {
    if (!skin) {
      // Text is already visible. No repaint or automatic retry on failure.
      result->state.store(SkinResult::State::Failed, std::memory_order_release);
      return;
    }
    result->skin = std::move(skin);
    result->state.store(SkinResult::State::Ready, std::memory_order_release);
    PostMessageW(request.window, NovaRenderer::kSkinReady, 0, 0);
  }
}

void CALLBACK RunSkinWork(PTP_CALLBACK_INSTANCE instance, void* context) {
  std::unique_ptr<SkinWork> work(static_cast<SkinWork*>(context));
  // The TSF DLL may otherwise unload as soon as the panel goes away.
  FreeLibraryWhenCallbackReturns(instance, work->owner);
  auto& queue = *work->queue;
  for (;;) {
    PrepareSkin(*work->request);
    std::lock_guard<std::mutex> lock(queue.mutex);
    if (!queue.next) {
      --queue.running;
      return;
    }
    work->request = std::move(queue.next);
  }
}

std::shared_ptr<SkinResult> QueueSkin(const NovaRenderer::Style& style,
                                      std::shared_ptr<SkinQueue>& queue) {
  if (nova_win::IsLoaderLockHeld() || !style.theme_path.is_absolute() ||
      style.theme_path.filename() != L"theme.yaml")
    return {};
  auto result = std::make_shared<SkinResult>();
  if (!queue)
    queue = std::make_shared<SkinQueue>();
  auto work = std::make_unique<SkinWork>();
  work->queue = queue;
  work->request = std::make_unique<SkinRequest>();
  work->request->path = style.theme_path;
  work->request->window = style.skin_window;
  work->request->destination = result;
  {
    std::lock_guard<std::mutex> lock(queue->mutex);
    if (queue->running >= 2) {
      queue->next = std::move(work->request);
      return result;
    }
    ++queue->running;
  }
  if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
                         reinterpret_cast<LPCWSTR>(&RunSkinWork),
                         &work->owner)) {
    // Transfer ownership before submission. The callback can finish inline
    // with respect to the submitting thread.
    auto* context = work.release();
    if (TrySubmitThreadpoolCallback(RunSkinWork, context, nullptr))
      return result;
    work.reset(context);
    FreeLibrary(work->owner);
  }
  std::lock_guard<std::mutex> lock(queue->mutex);
  --queue->running;
  return {};
}
#endif

}  // namespace

struct NovaRenderer::Impl {
  IDWriteFactory* dwrite = nullptr;
  Style style;
  SkinPtr skin;
  std::shared_ptr<SkinResult> pending;
  std::shared_ptr<SkinQueue> queue;
  nova_skin::Layout decoration{};
  NovaUIStyle ui{};
  std::wstring face, latin, mono;
  std::map<std::pair<int, int>, ComPtr<IDWriteTextFormat>> formats;
  NovaUIContentHandle* content = nullptr;
  NovaUILayout* layout = nullptr;
  const NovaUILayoutView* view = nullptr;
  const NovaUIRegions* regions = nullptr;
  const NovaUIContent* source = nullptr;

  void ReleaseLayout() {
    if (layout)
      nova_ui_layout_free(layout);
    if (content)
      nova_ui_content_free(content);
    layout = nullptr;
    content = nullptr;
    view = nullptr;
    regions = nullptr;
    source = nullptr;
  }

  IDWriteTextFormat* Format(NovaUIFont role, float size) {
    if (size <= 0.0f)
      size = (float)nova_ui_font_size(role, ui.font_size);
    const int size_key = (int)std::lround(size * 100.0f);
    const auto key = std::make_pair((int)role, size_key);
    auto it = formats.find(key);
    if (it != formats.end())
      return it->second.Get();
    std::wstring f = face;
    DWRITE_FONT_WEIGHT weight = DWRITE_FONT_WEIGHT_NORMAL;
    if (role != NOVA_FONT_BODY) {
      f = mono.empty() ? L"Consolas" : mono;
      if (role == NOVA_FONT_LABEL)
        weight = DWRITE_FONT_WEIGHT_MEDIUM;
    } else if (f.empty()) {
      f = L"Microsoft YaHei UI";
    }
    ComPtr<IDWriteTextFormat> fmt;
    HRESULT hr = dwrite->CreateTextFormat(
        f.c_str(), nullptr, weight, DWRITE_FONT_STYLE_NORMAL,
        DWRITE_FONT_STRETCH_NORMAL, size, L"zh-cn", &fmt);
    if (FAILED(hr))
      return nullptr;
    fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    auto* raw = fmt.Get();
    formats.emplace(key, std::move(fmt));
    return raw;
  }

  ComPtr<IDWriteTextLayout> TextLayout(const std::wstring& text,
                                       NovaUIFont role,
                                       float size) {
    ComPtr<IDWriteTextLayout> tl;
    IDWriteTextFormat* fmt = Format(role, size);
    if (!fmt)
      return tl;
    dwrite->CreateTextLayout(text.c_str(), (UINT32)text.size(), fmt, 100000.0f,
                             100000.0f, &tl);
    // Apply font/latin consistently for both measurement and painting.
    if (tl && role == NOVA_FONT_BODY && !latin.empty() && latin != face) {
      auto is_latin = [](wchar_t c) {
        return (c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z') ||
               (c >= L'0' && c <= L'9') ||
               (c >= 0x00c0 && c <= 0x024f && c != 0x00d7 && c != 0x00f7) ||
               (c >= 0x1e00 && c <= 0x1eff);
      };
      for (UINT32 i = 0; i < text.size();) {
        if (!is_latin(text[i])) {
          ++i;
          continue;
        }
        const UINT32 start = i++;
        while (i < text.size() &&
               (is_latin(text[i]) || (text[i] >= 0x0300 && text[i] <= 0x036f)))
          ++i;
        tl->SetFontFamilyName(latin.c_str(), {start, i - start});
      }
    }
    return tl;
  }
};

static double MeasureCallback(const char* text, NovaUIFont font, void* user) {
  auto* impl = static_cast<NovaRenderer::Impl*>(user);
  std::wstring w = ToWide(text);
  if (w.empty())
    return 0;
  auto tl = impl->TextLayout(w, font, 0.0f);
  if (!tl)
    return 0;
  DWRITE_TEXT_METRICS m{};
  tl->GetMetrics(&m);
  return m.widthIncludingTrailingWhitespace;
}

static double MeasureCallbackV2(const char* text,
                                NovaUIFont font,
                                double font_size,
                                void* user) {
  auto* impl = static_cast<NovaRenderer::Impl*>(user);
  std::wstring w = ToWide(text);
  if (w.empty())
    return 0;
  auto tl = impl->TextLayout(w, font, (float)font_size);
  if (!tl)
    return 0;
  DWRITE_TEXT_METRICS m{};
  tl->GetMetrics(&m);
  return m.widthIncludingTrailingWhitespace;
}

NovaRenderer::NovaRenderer() : impl_(new Impl) {}
NovaRenderer::~NovaRenderer() {
  Reset();
  delete impl_;
}

void NovaRenderer::Reset() {
  ResetLayout();
  DisableSkin();
  impl_->style = {};
  DrainDeferredSkins();
}

void NovaRenderer::ResetLayout() {
  impl_->ReleaseLayout();
  width_ = height_ = left_ = top_ = 0;
}

void NovaRenderer::ClearContent(const Style& style) {
  const auto& d = *impl_;
  if ((d.skin || d.pending) && d.style.theme == style.theme &&
      d.style.theme_path == style.theme_path &&
      d.style.skin_window == style.skin_window) {
    ResetLayout();
  } else {
    // Don't consume a theme change until there is content to load it for.
    Reset();
  }
}

bool NovaRenderer::WaitingForContent() const {
  const auto& d = *impl_;
  return !d.view && (d.skin || (d.pending && !d.pending->failed()));
}

void NovaRenderer::DisableSkin() {
  // Keep the theme identity until it changes. A failed component must not
  // cause an endless cycle of load, paint failure and redraw.
  impl_->pending.reset();
  impl_->skin.reset();
}

bool NovaRenderer::SkinReady() const {
  const auto& pending = impl_->pending;
  return pending && pending->state.load(std::memory_order_acquire) ==
                        SkinResult::State::Ready;
}

bool NovaRenderer::has_skin() const {
  return impl_->view && impl_->skin;
}

const nova_skin::Layout* NovaRenderer::skin_layout() const {
  return has_skin() ? &impl_->decoration : nullptr;
}

double NovaRenderer::content_width() const {
  return impl_->view ? impl_->view->width : 0;
}

double NovaRenderer::content_height() const {
  return impl_->view ? impl_->view->height : 0;
}

void NovaRenderer::FitMargins(double left,
                              double top,
                              double right,
                              double bottom,
                              double scale) {
  if (!has_skin())
    return;
  const auto& e = impl_->decoration.extra;
  left_ = (std::clamp)(left, 0., double(e.left));
  top_ = (std::clamp)(top, 0., double(e.top));
  // Window positions are physical integers. Snap the content translation
  // to the same pixel so fractional DPI does not move or blur native text.
  if (scale > 0) {
    left_ = std::round(left_ * scale) / scale;
    top_ = std::round(top_ * scale) / scale;
  }
  width_ = content_width() + left_ + (std::clamp)(right, 0., double(e.right));
  height_ =
      content_height() + top_ + (std::clamp)(bottom, 0., double(e.bottom));
}

double NovaRenderer::FullHeight(const Style& style) {
  NovaUIStyle s = UIStyleOf(style);
  return nova_ui_full_height(&s);
}

double NovaRenderer::Edge(const Style& style) {
  NovaUIStyle s = UIStyleOf(style);
  return nova_ui_style_edge(&s);
}

bool NovaRenderer::Build(IDWriteFactory* dwrite,
                         const Context& ctx,
                         const Style& style,
                         double max_width,
                         bool upward) {
  ResetLayout();
  if (!dwrite)
    return false;
  Impl& d = *impl_;

  // --- assemble content from the context (strings stay alive in this scope)
  // ---
  const NovaData& nv = ctx.nova;
  std::string input = ToUtf8(nv.input), tree = ToUtf8(nv.tree),
              list = ToUtf8(nv.list), cursor = ToUtf8(nv.cursor),
              raw = ToUtf8(nv.qp_raw), map = ToUtf8(nv.qp_map),
              caret = ToUtf8(nv.qp_caret), preedit = ToUtf8(ctx.preedit.str);
  const auto& ci = ctx.cinfo;
  size_t count = ci.candies.size();
  std::vector<std::string> texts(count), comments(count), labels(count);
  std::vector<const char*> ptexts(count), pcomments(count), plabels(count);
  for (size_t i = 0; i < count; i++) {
    texts[i] = ToUtf8(ci.candies[i].str);
    comments[i] = i < ci.comments.size() ? ToUtf8(ci.comments[i].str) : "";
    labels[i] =
        i < ci.labels.size() ? ToUtf8(ci.labels[i].str) : std::to_string(i + 1);
    ptexts[i] = texts[i].c_str();
    pcomments[i] = comments[i].c_str();
    plabels[i] = labels[i].c_str();
  }
  NovaUIAssembleInput in = {};
  in.input = input.c_str();
  in.prop_tree = nv.has_tree ? tree.c_str() : nullptr;
  in.prop_list = nv.has_list ? list.c_str() : nullptr;
  in.prop_cursor = nv.has_cursor ? cursor.c_str() : nullptr;
  in.prop_qp_raw = nv.has_raw ? raw.c_str() : nullptr;
  in.prop_qp_map = nv.has_map ? map.c_str() : nullptr;
  in.prop_qp_caret = nv.has_caret ? caret.c_str() : nullptr;
#ifdef NOVA_UI_HAS_PENDING_PREFIX
  const std::string pending_prefix = ToUtf8(nv.pending_prefix);
  in.prop_pending_prefix = pending_prefix.c_str();
#endif
#ifdef NOVA_UI_HAS_ALT_LABEL_START
  const std::string alt_label_start = ToUtf8(nv.alt_label_start);
  in.prop_alt_label_start =
      alt_label_start.empty() ? nullptr : alt_label_start.c_str();
#endif
  in.page_no = ci.currentPage;
  in.highlighted = ci.highlighted;
  in.num_candidates = (int)count;
  in.preedit = preedit.c_str();
  in.sel_location = -1;
  in.sel_length = 0;
  for (const auto& a : ctx.preedit.attributes) {
    if (a.type == HIGHLIGHTED) {
      in.sel_location = a.range.start;
      in.sel_length = a.range.end - a.range.start;
      break;
    }
  }
  in.inline_preedit = style.inline_preedit ? 1 : 0;
  in.count = (int)count;
  in.texts = ptexts.data();
  in.comments = pcomments.data();
  in.labels = plabels.data();
  in.label_count = (int)count;

  d.content = nova_ui_assemble(&in);
  if (!d.content)
    return false;
  return BuildContent(dwrite, nova_ui_content_view(d.content), style, max_width,
                      upward);
}

bool NovaRenderer::BuildContent(IDWriteFactory* dwrite,
                                const NovaUIContent* view,
                                const Style& style,
                                double max_width,
                                bool upward) {
  Impl& d = *impl_;
  if (!dwrite || !view)
    return false;
  // The letters row is laid out next to word blocks, or alone for a single
  // letter (no blocks yet). With no blocks, no candidates, no preedit and no
  // letters there is nothing to draw but the empty card (a small dark dot
  // after the first letter), so show nothing.
  if (view->block_count == 0 && view->candidate_count == 0 &&
      (!view->preedit || !*view->preedit) &&
      (!view->letters || !*view->letters)) {
    ClearContent(style);
    return false;
  }
  NovaUIStyle ui = UIStyleOf(style);
  std::wstring face = style.face, latin, mono;
  if (style.theme) {
    face = FirstFace(ThemeText(style.theme, "font/face"));
    latin = FirstFace(ThemeText(style.theme, "font/latin"));
    mono = FirstFace(ThemeText(style.theme, "font/mono"));
  }
  if (d.dwrite != dwrite || d.face != face || d.latin != latin ||
      d.mono != mono || d.ui.font_size != ui.font_size) {
    d.formats.clear();
  }
  d.dwrite = dwrite;
  DrainDeferredSkins();
  const bool theme_changed = d.style.theme != style.theme ||
                             d.style.theme_path != style.theme_path ||
                             d.style.skin_window != style.skin_window;
  if (theme_changed)
    DisableSkin();
  d.style = style;
  d.ui = ui;
  d.face = face;
  d.latin = latin;
  d.mono = mono;
  d.source = view;
  if (d.layout) {
    nova_ui_layout_free(d.layout);
    d.layout = nullptr;
    d.view = nullptr;
    d.regions = nullptr;
  }
  if (style.theme) {
    NovaUILayoutOptions opt{};
    opt.linear = style.linear ? 1 : 0;
    opt.show_share = style.show_share ? 1 : 0;
    opt.max_width = max_width;
    opt.upward = upward ? 1 : 0;
    opt.font_scale = 96.0 / 72.0;  // theme points -> logical DIPs
    d.layout = nova_ui_layout_create_v2(view, style.theme.get(), &opt,
                                        MeasureCallbackV2, &d);
  } else {
    d.layout = nova_ui_layout_create(view, &d.ui, MeasureCallback, &d,
                                     max_width, upward ? 1 : 0);
  }
  if (!d.layout) {
    Reset();
    return false;
  }
  d.view = nova_ui_layout_view(d.layout);
  d.regions = nova_ui_layout_regions(d.layout);
  left_ = top_ = 0;
  width_ = d.view->width;
  height_ = d.view->height;
#if defined(_WIN64)
  if (theme_changed && style.theme && !style.theme_path.empty()) {
    try {
      if (style.skin_window)
        d.pending = QueueSkin(style, d.queue);
      else
        d.skin = OpenSkin(style.theme_path);
    } catch (...) {
      DisableSkin();
    }
  } else if (d.pending && d.pending->failed()) {
    d.pending.reset();
  } else if (SkinReady()) {
    d.skin = std::move(d.pending->skin);
    d.pending.reset();
  }
#endif
  if (d.skin) {
    if (d.regions &&
        d.skin->api->arrange(d.skin->handle, d.regions, &d.decoration)) {
      const auto& e = d.decoration.extra;
      FitMargins(e.left, e.top, e.right, e.bottom);
    } else {
      DisableSkin();
    }
  }
  return true;
}

bool NovaRenderer::Paint(ID2D1RenderTarget* rt, float scale, int hover) const {
  const Impl& d = *impl_;
  if (!rt || !d.view)
    return true;
  const NovaUILayoutView& v = *d.view;
  const NovaUITheme* theme = d.style.theme.get();
  float old_dx, old_dy;
  rt->GetDpi(&old_dx, &old_dy);
  rt->SetDpi(96.0f, 96.0f);
  D2D1_MATRIX_3X2_F base;
  rt->GetTransform(&base);
  rt->SetTransform(D2D1::Matrix3x2F::Translation(float(left_), float(top_)) *
                   D2D1::Matrix3x2F::Scale(scale, scale) * base);

  ComPtr<ID2D1SolidColorBrush> brush;
  ComPtr<ID2D1SolidColorBrush> hl_brush;
  if (FAILED(rt->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, 1), &brush)) ||
      FAILED(rt->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, 1), &hl_brush))) {
    rt->SetTransform(base);
    rt->SetDpi(old_dx, old_dy);
    return false;
  }
  auto fill = [&](const NovaUIBox& b, NovaUIColor color) {
    brush->SetColor(ColorOf(theme, color));
    D2D1_RECT_F r = D2D1::RectF((float)b.rect.x, (float)b.rect.y,
                                (float)(b.rect.x + b.rect.width),
                                (float)(b.rect.y + b.rect.height));
    if (b.radius > 0)
      rt->FillRoundedRectangle(
          D2D1::RoundedRect(r, (float)b.radius, (float)b.radius), brush.Get());
    else
      rt->FillRectangle(r, brush.Get());
  };

  const bool skinned = d.skin && d.skin->api->paint(d.skin->handle, rt);
  if (!skinned && d.regions && d.regions->has_backdrop) {
    NovaUIBox card = {d.regions->backdrop_rect,
                      nova_ui_style_corner_radius(&d.ui), NOVA_COLOR_CARD};
    fill(card, NOVA_COLOR_CARD);
  } else if (!skinned && v.card) {
    NovaUIBox card = {{0, 0, v.width, v.height},
                      nova_ui_style_corner_radius(&d.ui),
                      NOVA_COLOR_CARD};
    fill(card, NOVA_COLOR_CARD);
  }
  if (d.regions && d.regions->has_divider) {
    const auto& r = *d.regions;
    brush->SetColor(ColorOf(theme, NOVA_COLOR_DIVIDER));
    const float y = float(r.divider_y);
    rt->DrawLine(D2D1::Point2F(float(r.divider_left), y),
                 D2D1::Point2F(float(r.divider_right), y), brush.Get(), 1);
  }
  for (int i = 0; i < v.link_count; i++)
    fill(v.links[i], v.links[i].color);

  if (v.path_count > 0) {
    ComPtr<ID2D1Factory> factory;
    rt->GetFactory(&factory);
    ComPtr<ID2D1PathGeometry> geo;
    if (factory && SUCCEEDED(factory->CreatePathGeometry(&geo))) {
      ComPtr<ID2D1GeometrySink> sink;
      if (SUCCEEDED(geo->Open(&sink))) {
        bool open = false;
        for (int i = 0; i < v.path_count; i++) {
          const NovaUIPathSeg& p = v.path[i];
          D2D1_POINT_2F pt = D2D1::Point2F((float)p.x, (float)p.y);
          if (p.kind == NOVA_PATH_MOVE) {
            if (open)
              sink->EndFigure(D2D1_FIGURE_END_OPEN);
            sink->BeginFigure(pt, D2D1_FIGURE_BEGIN_HOLLOW);
            open = true;
          } else if (open) {
            if (p.kind == NOVA_PATH_LINE) {
              sink->AddLine(pt);
            } else {
              sink->AddBezier(D2D1::BezierSegment(
                  D2D1::Point2F((float)p.c1x, (float)p.c1y),
                  D2D1::Point2F((float)p.c2x, (float)p.c2y), pt));
            }
          }
        }
        if (open)
          sink->EndFigure(D2D1_FIGURE_END_OPEN);
        sink->Close();
        brush->SetColor(ColorOf(theme, NOVA_COLOR_BRANCH));
        rt->DrawGeometry(geo.Get(), brush.Get(), 1.0f);
      }
    }
  }

  const NovaUIHit* hovered =
      (hover >= 0 && hover < v.hit_count) ? &v.hits[hover] : nullptr;
  for (int i = 0; i < v.box_count; i++) {
    const NovaUIBox& b = v.boxes[i];
    NovaUIColor color = b.color;
    if (color == NOVA_COLOR_ALT_FILL && hovered &&
        b.rect.x == hovered->rect.x && b.rect.y == hovered->rect.y &&
        b.rect.width == hovered->rect.width &&
        b.rect.height == hovered->rect.height)
      color = NOVA_COLOR_ALT_HOVER;
    fill(b, color);
  }

  Impl& dm = *const_cast<Impl*>(impl_);
  for (int i = 0; i < v.run_count; i++) {
    const NovaUIRun& r = v.runs[i];
    std::wstring w = ToWide(r.text);
    if (w.empty())
      continue;
    auto tl = dm.TextLayout(w, r.font, (float)r.font_size);
    if (!tl)
      continue;
    brush->SetColor(ColorOf(theme, r.color));
    if (r.hl_start >= 0 && r.hl_end > r.hl_start) {
      hl_brush->SetColor(ColorOf(theme, r.hl_color));
      UINT32 start = (UINT32)r.hl_start;
      UINT32 len = (UINT32)(r.hl_end - r.hl_start);
      if (start < w.size()) {
        len = (std::min<UINT32>)(len, (UINT32)w.size() - start);
        tl->SetDrawingEffect(hl_brush.Get(), DWRITE_TEXT_RANGE{start, len});
      }
    }
    DWRITE_LINE_METRICS lm{};
    UINT32 n = 0;
    tl->GetLineMetrics(&lm, 1, &n);
    rt->DrawTextLayout(
        D2D1::Point2F((float)r.x, (float)(r.baseline - lm.baseline)), tl.Get(),
        brush.Get(), D2D1_DRAW_TEXT_OPTIONS_NONE);
  }
  rt->SetTransform(base);
  rt->SetDpi(old_dx, old_dy);
  return !d.skin || skinned;
}

int NovaRenderer::HitTest(double x, double y) const {
  if (!impl_->view)
    return -1;
  x -= left_;
  y -= top_;
  const NovaUILayoutView& v = *impl_->view;
  // first match wins, same as the Mac panel
  for (int i = 0; i < v.hit_count; i++) {
    const NovaUIRect& r = v.hits[i].rect;
    if (x >= r.x && x < r.x + r.width && y >= r.y && y < r.y + r.height)
      return i;
  }
  return -1;
}

bool NovaRenderer::GetHit(int index, NovaUIHit* hit) const {
  if (!impl_->view || index < 0 || index >= impl_->view->hit_count)
    return false;
  *hit = impl_->view->hits[index];
  return true;
}

int NovaRenderer::BlockEnd(int index) const {
  const NovaUIContent* c = impl_->source;
  if (!c || index < 0 || index >= c->block_count)
    return -1;
  return c->blocks[index].to;
}

}  // namespace weasel
