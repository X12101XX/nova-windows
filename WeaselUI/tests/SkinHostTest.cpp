#include <NovaTheme.h>
#include <wincodec.h>

#include <cmath>
#include <cstring>
#include <iostream>
#include <stdexcept>

#include "../../NovaSkinRenderer/Api.h"
#include "../NovaRenderer.h"
using Microsoft::WRL::ComPtr;
using weasel::NovaRenderer;
namespace fs = std::filesystem;
#define REQUIRE(test)                  \
  do {                                 \
    if (!(test))                       \
      throw std::runtime_error(#test); \
  } while (false)
namespace {

NovaRenderer::Style style(const fs::path& path) {
  NovaRenderer::Style s;
  s.theme_path = fs::absolute(path / "theme.yaml");
  s.theme.reset(nova_ui_theme_load(s.theme_path.u8string().c_str()),
                nova_ui_theme_free);
  REQUIRE(s.theme);
  std::string parse = nova_ui_theme_problems(s.theme.get());
  std::string check = nova_ui_theme_check(s.theme.get());
  std::cout << path.filename() << " parse=" << parse << " contrast=" << check
            << '\n';
  // Contrast advice is reported separately from invalid theme syntax.
  REQUIRE(parse.empty());
  return s;
}

struct Graphics {
  ComPtr<IDWriteFactory> dw;
  ComPtr<IWICImagingFactory> wic;
  ComPtr<ID2D1Factory> d2d;
  int draws = 0;
  Graphics() {
    REQUIRE(SUCCEEDED(DWriteCreateFactory(
        DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
        reinterpret_cast<IUnknown**>(dw.GetAddressOf()))));
    REQUIRE(
        SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr,
                                   CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))));
    REQUIRE(SUCCEEDED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED,
                                        d2d.GetAddressOf())));
  }
  std::vector<BYTE> draw(NovaRenderer& r, float scale, bool checkLamp = true) {
    const UINT w = UINT(std::ceil(scale * r.width())),
               h = UINT(std::ceil(scale * r.height()));
    ComPtr<IWICBitmap> bitmap;
    ComPtr<ID2D1RenderTarget> target;
    REQUIRE(SUCCEEDED(wic->CreateBitmap(w, h, GUID_WICPixelFormat32bppPBGRA,
                                        WICBitmapCacheOnLoad, &bitmap)));
    REQUIRE(SUCCEEDED(d2d->CreateWicBitmapRenderTarget(
        bitmap.Get(), D2D1::RenderTargetProperties(), &target)));
    target->BeginDraw();
    target->Clear(D2D1::ColorF(0, 0.0f));
    REQUIRE(r.Paint(target.Get(), scale, -1));
    REQUIRE(SUCCEEDED(target->EndDraw()));
    std::vector<BYTE> pix(w * h * 4);
    REQUIRE(SUCCEEDED(
        bitmap->CopyPixels(nullptr, w * 4, UINT(pix.size()), pix.data())));
    int visible = 0, outside = 0;
    for (UINT i = 0; i < w * h; ++i)
      if (pix[i * 4 + 3] > 16) {
        ++visible;
        if (r.has_skin() &&
            i % w >= std::ceil(scale * (r.content_left() +
                                        r.skin_layout()->frame.right)))
          ++outside;
      }
    REQUIRE(visible > 50);
    if (r.has_skin() && checkLamp)
      REQUIRE(outside > 0);
    ++draws;
    return pix;
  }
};

void compare(NovaRenderer& plain, NovaRenderer& image) {
  REQUIRE(plain.content_width() == image.content_width() &&
          plain.content_height() == image.content_height());
  NovaUIHit p{}, q{};
  int n = 0;
  for (; plain.GetHit(n, &p); ++n) {
    REQUIRE(image.GetHit(n, &q) && p.action == q.action && p.value == q.value);
    auto a = p.rect, b = q.rect;
    REQUIRE(a.x == b.x && a.y == b.y && a.width == b.width &&
            a.height == b.height);
    double x = a.x + a.width * .5, y = a.y + a.height * .5;
    REQUIRE(plain.HitTest(x, y) == n);
    REQUIRE(image.HitTest(x + image.content_left(), y + image.content_top()) ==
            n);
  }
  REQUIRE(n >= 2 && !image.GetHit(n, &q));
  if (image.has_skin()) {
    REQUIRE(image.HitTest(0, 0) == -1);
    REQUIRE(image.HitTest(image.width() - 1, image.height() / 2) == -1);
  } else
    REQUIRE(image.width() == plain.width() && image.height() == plain.height());
}

void test_async(Graphics& g,
                const fs::path& dll,
                NovaRenderer::Style base,
                NovaRenderer::Style full,
                const NovaUIContent& list) {
  using nova_theme::kTimeout;
  using nova_theme::lookups;
  using nova_theme::Request;
  using nova_theme::submissions;
  const auto build = [&](NovaRenderer& host, const NovaRenderer::Style& s) {
    REQUIRE(host.BuildContent(g.dw.Get(), &list, s, 600, false));
  };
  NovaRenderer plain;
  build(plain, base);
  const auto fallback = g.draw(plain, 1.f);
  std::vector<BYTE> skinned;
  {
    NovaRenderer image;
    build(image, full);
    REQUIRE(image.has_skin());
    skinned = g.draw(image, 1.f);
  }
  const auto window = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0,
                                      HWND_MESSAGE, nullptr, nullptr, nullptr);
  REQUIRE(window);
  base.skin_window = full.skin_window = window;
  const auto message = [&](bool expected) {
    MSG msg{};
    const auto id = NovaRenderer::kSkinReady;
    if (expected) {
      REQUIRE(PeekMessageW(&msg, window, id, id, PM_REMOVE));
      REQUIRE(msg.message == id && msg.wParam == 0 && msg.lParam == 0);
    }
    REQUIRE(!PeekMessageW(&msg, window, id, id, PM_REMOVE));
  };
  const auto start = [&](NovaRenderer& host, const NovaRenderer::Style& s,
                         const fs::path& file) {
    const unsigned attempts = lookups, jobs = submissions;
    auto request = std::make_shared<Request>(file);
    REQUIRE(request->entered && request->proceed && request->finished);
    nova_theme::next = request;
    build(host, s);
    REQUIRE(submissions == jobs + 1);
    REQUIRE(WaitForSingleObject(request->entered, kTimeout) == WAIT_OBJECT_0);
    REQUIRE(lookups == attempts + 1 && !request->timed_out);
    REQUIRE(!host.SkinReady() && !host.has_skin());
    return request;
  };
  const auto resume = [](const std::shared_ptr<Request>& request) {
    REQUIRE(SetEvent(request->proceed));
    REQUIRE(WaitForSingleObject(request->finished, kTimeout) == WAIT_OBJECT_0);
    REQUIRE(!request->timed_out);
  };
  const auto finish = [&](const std::shared_ptr<Request>& request, bool ready) {
    resume(request);
    message(ready);
  };
  {
    NovaRenderer host;
    const NovaUIContent empty{};
    auto gap = [&](const NovaRenderer::Style& style, bool retained) {
      REQUIRE(!host.BuildContent(g.dw.Get(), &empty, style, 600, false));
      REQUIRE(host.WaitingForContent() == retained);
      REQUIRE(!host.has_skin() && !host.skin_layout());
      REQUIRE(host.width() == 0 && host.height() == 0);
      REQUIRE(host.HitTest(0, 0) == -1 && host.BlockEnd(0) == -1);
    };
    gap(full, false);
    auto request = start(host, full, dll);
    const unsigned jobs = submissions, attempts = lookups;
    compare(plain, host);
    REQUIRE(g.draw(host, 1.f) == fallback);
    build(host, full);
    REQUIRE(!host.has_skin() && !host.SkinReady());
    message(false);
    gap(full, true);
    finish(request, true);
    REQUIRE(host.SkinReady() && !host.has_skin());
    build(host, full);
    REQUIRE(!host.SkinReady() && host.has_skin());
    compare(plain, host);
    REQUIRE(g.draw(host, 1.f) == skinned);
    gap(full, true);
    gap(full, true);
    build(host, full);
    REQUIRE(host.has_skin() && submissions == jobs && lookups == attempts);
    REQUIRE(!host.WaitingForContent() && g.draw(host, 1.f) == skinned);
    gap(base, false);
    build(host, base);
    REQUIRE(!host.has_skin());
  }
  {
    // With no test request staged, Submit returns FALSE without dispatching.
    NovaRenderer host;
    const unsigned jobs = submissions, attempts = lookups;
    nova_theme::next.reset();
    build(host, full);
    build(host, full);
    REQUIRE(submissions == jobs + 1 && lookups == attempts);
    REQUIRE(!host.has_skin() && !host.SkinReady());
    REQUIRE(g.draw(host, 1.f) == fallback);
    message(false);
  }
  for (auto file : {fs::current_path() / L"missing" / L"missing.dll",
                    fs::current_path() / L"Incompatible.dll"}) {
    NovaRenderer host;
    auto request = start(host, full, file);
    const unsigned jobs = submissions, attempts = lookups;
    host.ClearContent(full);
    REQUIRE(host.WaitingForContent());
    finish(request, false);
    REQUIRE(!host.SkinReady() && !host.WaitingForContent());
    build(host, full);
    build(host, full);
    REQUIRE(!host.has_skin() && submissions == jobs && lookups == attempts);
    REQUIRE(g.draw(host, 1.f) == fallback);
    // Component installation resets the host even if the theme is unchanged.
    host.Reset();
    finish(start(host, full, dll), true);
    build(host, full);
    REQUIRE(host.has_skin() && g.draw(host, 1.f) == skinned);
  }
  {
    NovaRenderer host;
    auto obsolete = start(host, full, dll);
    const unsigned attempts = lookups;
    auto regular = std::make_shared<Request>(dll);
    nova_theme::next = regular;
    build(host, base);
    finish(regular, false);
    REQUIRE(lookups == attempts);
    finish(obsolete, false);
    REQUIRE(!host.SkinReady() && !host.has_skin());
    REQUIRE(g.draw(host, 1.f) == fallback);
  }
  {
    NovaRenderer host;
    auto obsolete = start(host, full, dll);
    host.Reset();
    finish(obsolete, false);
    REQUIRE(!host.SkinReady() && !host.has_skin());
  }
  // A fresh metadata object at the same path replaces the previous job.
  auto updated = style(full.theme_path.parent_path());
  updated.skin_window = window;
  enum class Order { PostedBeforeSwitch, ObsoleteFirst, CurrentFirst };
  for (auto order :
       {Order::PostedBeforeSwitch, Order::ObsoleteFirst, Order::CurrentFirst}) {
    NovaRenderer host;
    auto obsolete = start(host, full, dll);
    if (order == Order::PostedBeforeSwitch) {
      // Leave the notification queued until the new theme is active.
      resume(obsolete);
      REQUIRE(host.SkinReady());
    }
    auto current = start(host, updated, dll);
    if (order == Order::PostedBeforeSwitch)
      message(true);
    if (order == Order::ObsoleteFirst)
      finish(obsolete, false);
    REQUIRE(!host.SkinReady() && !host.has_skin());
    build(host, updated);
    REQUIRE(g.draw(host, 1.f) == fallback);
    finish(current, true);
    REQUIRE(host.SkinReady());
    build(host, updated);
    if (order == Order::CurrentFirst)
      finish(obsolete, false);
    REQUIRE(!host.SkinReady() && host.has_skin());
    REQUIRE(g.draw(host, 1.f) == skinned);
  }
  {
    // Two callbacks are blocked. Only the latest queued revision should run
    // when the first callback becomes available, with no further submission.
    auto third = style(full.theme_path.parent_path());
    auto latest = style(full.theme_path.parent_path());
    third.skin_window = latest.skin_window = window;
    NovaRenderer host;
    const unsigned jobs = submissions, attempts = lookups;
    auto first = start(host, full, dll);
    auto second = start(host, updated, dll);
    build(host, third);
    build(host, latest);
    REQUIRE(submissions == jobs + 2 && lookups == attempts + 2);
    REQUIRE(!host.SkinReady() && !host.has_skin());
    REQUIRE(g.draw(host, 1.f) == fallback);
    message(false);
    finish(first, true);
    REQUIRE(WaitForSingleObject(second->finished, 0) == WAIT_TIMEOUT);
    REQUIRE(submissions == jobs + 2 && lookups == attempts + 3);
    REQUIRE(host.SkinReady());
    build(host, latest);
    finish(second, false);
    REQUIRE(submissions == jobs + 2 && lookups == attempts + 3);
    REQUIRE(!host.SkinReady() && host.has_skin());
    REQUIRE(g.draw(host, 1.f) == skinned);
  }
  REQUIRE(!GetModuleHandleW(dll.c_str()));
  {
    auto host = std::make_unique<NovaRenderer>();
    auto obsolete = start(*host, full, dll);
    host.reset();
    finish(obsolete, false);
  }
  REQUIRE(!GetModuleHandleW(dll.c_str()));
  REQUIRE(DestroyWindow(window));
  std::cout << "PASS async fallback, notification, cache, cancellation, "
               "coalescing and destruction\n";
}

void run(const fs::path& dll, const fs::path& root, const fs::path& exported) {
  const auto base = style(root / "grid-lamp-base"),
             full = style(root / "grid-lamp-static");
  NovaUICandidate items[] = {{"1", "灯", ""}, {"2", "等", ""}};
  NovaUIContent list{};
  list.candidates = items;
  list.candidate_count = 2;
  list.preedit = "deng";
  list.sel_location = -1;
  NovaUIChoice alts[] = {{"等"}, {"登"}};
  NovaUIBlock block{};
  block.word.text = "灯";
  block.to = 4;
  block.focused = 1;
  block.alts = alts;
  block.alt_count = 2;
  NovaUIContent tree{};
  tree.blocks = &block;
  tree.block_count = 1;
  tree.letters = "deng";
  tree.cursor = 4;
  Graphics g;
  {
    NovaRenderer host;
    auto state = [&](const NovaRenderer::Style& s, bool expected,
                     unsigned count) {
      REQUIRE(host.BuildContent(g.dw.Get(), &list, s, 600, false));
      REQUIRE(host.has_skin() == expected);
      REQUIRE((GetModuleHandleW(dll.c_str()) != nullptr) == expected);
      REQUIRE(nova_theme::lookups == count);
    };
    state(base, false, 0);
    nova_theme::component = fs::current_path() / L"missing" / L"missing.dll";
    state(full, false, 1);
    // Simulate an installation. Cache misses are retried only after the
    // theme metadata poll returns a fresh theme object.
    nova_theme::component = dll;
    state(full, false, 1);
    const auto updated = style(root / "grid-lamp-static");
    state(updated, true, 2);
    // Exercise the actual Windows content-assembly entry point as well.
    weasel::Context ctx;
    ctx.nova.on = true;
    ctx.nova.input = L"deng";
    ctx.preedit.str = ctx.nova.input;
    ctx.cinfo.candies = {weasel::Text(L"灯"), weasel::Text(L"等")};
    for (bool upward : {false, true}) {
      REQUIRE(host.Build(g.dw.Get(), ctx, updated, 600, upward));
      REQUIRE(host.has_skin() && nova_theme::lookups == 2);
      host.FitMargins(5, 7, 50, 50, 1.25);
      REQUIRE(host.content_left() * 1.25 == 6 &&
              host.content_top() * 1.25 == 9);
      g.draw(host, 1.25f);
    }
    state(updated, true, 2);
    state(base, false, 2);
    state(full, true, 3);
    host.DisableSkin();
    state(full, false, 3);
    host.Reset();
    state(full, true, 4);
    host.Reset();
    nova_theme::component = fs::current_path() / L"Incompatible.dll";
    state(full, false, 5);
    REQUIRE(!GetModuleHandleW(L"Incompatible.dll"));
    state(full, false, 5);
    nova_theme::component = dll;
    if (!exported.empty()) {
      state(style(exported), true, 6);
      for (float scale : {1.f, 1.25f, 1.5f, 2.f})
        g.draw(host, scale, false);
      std::cout << "PASS Studio export\n";
    }
    std::cout
        << "PASS optional component, incompatible ABI, cache and unload\n";
    host.Reset();
    REQUIRE(!host.has_skin() && !GetModuleHandleW(dll.c_str()));
  }
  for (auto c : {&list, &tree})
    for (bool up : {false, true}) {
      NovaRenderer plain, image;
      REQUIRE(plain.BuildContent(g.dw.Get(), c, base, 600, up) &&
              !plain.has_skin());
      REQUIRE(image.BuildContent(g.dw.Get(), c, full, 600, up) &&
              image.has_skin());
      compare(plain, image);
      if (c == &tree) {
        NovaUIHit a{};
        double focus = -1, pin = -1;
        for (int i = 0; image.GetHit(i, &a); ++i) {
          if (a.action == NOVA_ACTION_FOCUS)
            focus = a.rect.y;
          if (a.action == NOVA_ACTION_PIN)
            pin = a.rect.y;
        }
        REQUIRE(focus >= 0 && pin >= 0 && (focus > pin) == up);
      }
      std::cout << (c == &tree ? "tree" : "list") << (up ? " up " : " down ")
                << plain.width() << 'x' << plain.height() << " -> "
                << image.width() << 'x' << image.height();
      std::vector<BYTE> fullPixels;
      for (float scale : {1.f, 1.25f, 1.5f, 2.f}) {
        g.draw(plain, scale);
        fullPixels = g.draw(image, scale);
      }
      const double right =
          image.skin_layout()->frame.right - image.content_width() + 5;
      if (c == &tree && !up) {
        const UINT stride = UINT(2 * image.width()) * 4;
        image.FitMargins(8, 8, right, 8);
        REQUIRE(image.content_left() == 8 && image.content_top() == 8);
        REQUIRE(image.width() == plain.width() + right + 8 &&
                image.height() == plain.height() + 16);
        compare(plain, image);
        // At 192 DPI the retained pixels should be identical, not stretched.
        const auto crop = g.draw(image, 2.f);
        const UINT row = UINT(2 * image.width()) * 4;
        REQUIRE(stride == row + 14 * 4);
        for (UINT y = 0; y < image.height() * 2; ++y)
          REQUIRE(memcmp(&fullPixels[y * stride], &crop[y * row], row) == 0);
      }
      image.FitMargins(2, 3, right, 4);
      REQUIRE(image.content_left() == 2 && image.content_top() == 3);
      REQUIRE(image.width() == plain.width() + right + 2 &&
              image.height() == plain.height() + 7);
      compare(plain, image);
      for (float scale : {1.f, 1.25f, 1.5f, 2.f})
        g.draw(image, scale);
      std::cout << " -> clipped " << image.width() << 'x' << image.height()
                << '\n';
    }
  for (std::string missing : {"frame.png", "lamp.png", "glow.png"}) {
    auto tmp =
        fs::current_path() /
        ("missing-" + std::to_string(GetCurrentProcessId()) + "-" + missing);
    REQUIRE(fs::create_directory(tmp));
    for (std::string name : {"theme.yaml", "skin.yaml", "manifest.yaml",
                             "frame.png", "lamp.png", "glow.png"})
      if (name != missing)
        fs::copy_file(full.theme_path.parent_path() / name, tmp / name);
    auto bad = style(tmp);
    NovaRenderer plain, fallback;
    REQUIRE(plain.BuildContent(g.dw.Get(), &list, base, 600, false));
    REQUIRE(fallback.BuildContent(g.dw.Get(), &list, bad, 600, false) &&
            !fallback.has_skin());
    compare(plain, fallback);
    g.draw(fallback, 1.f);
    for (std::string name : {"theme.yaml", "skin.yaml", "manifest.yaml",
                             "frame.png", "lamp.png", "glow.png"})
      if (name != missing)
        REQUIRE(fs::remove(tmp / name));
    REQUIRE(fs::remove(tmp));
  }
  test_async(g, dll, base, full, list);
  std::cout << "PASS " << g.draws << " D2D/WIC draws\n";
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
  if (argc != 4)
    return 2;
  if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED)))
    return 2;
  int status = 0;
  try {
    run(argv[1], argv[2], argv[3]);
  } catch (const std::exception& e) {
    std::cerr << "FAILED " << e.what() << '\n';
    status = 1;
  }
  CoUninitialize();
  return status;
}
