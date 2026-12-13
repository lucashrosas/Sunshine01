/**
 * @file tools/latency/flash-test/flash_test.cpp
 * @brief Sunshine01 input-to-photon test program for the Windows host.
 *
 * Shows a still grey screen. Every button press (gamepad through XInput, Space/Enter, or a
 * left click) replaces the whole screen with a new random tile pattern and presents it at once.
 * Between presses nothing changes, so the encoder sends tiny frames; the frame that carries the
 * new pattern is several times larger. tools/latency/input_to_photon.py uses that jump in
 * host_frames.csv to find, for each press, the first streamed frame that answers it.
 *
 * The program also writes its own log (QueryPerformanceCounter microseconds, the same clock the
 * host latency log names as t0_qpc_us), so the analysis can split "Sunshine injected the press"
 * -> "this program saw it" -> "this program presented the answer" -> "Windows presented it".
 *
 * Exit: Esc, Alt+F4, or hold Back+Start on the gamepad for 2 seconds.
 *
 * Build (MSYS2 UCRT64): see build-flash-test.ps1 next to this file.
 */
#ifndef NOMINMAX
  #define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
  #define WIN32_LEAN_AND_MEAN
#endif
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <d3d11.h>
#include <dxgi1_5.h>
#include <random>
#include <shellapi.h>
#include <string>
#include <vector>
#include <windows.h>
#include <xinput.h>

namespace {

  // ---------------------------------------------------------------- clock and logging

  LARGE_INTEGER g_qpc_freq {};

  /// QueryPerformanceCounter in microseconds since boot (overflow safe).
  std::int64_t qpc_us() {
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    const std::int64_t f = g_qpc_freq.QuadPart;
    return (now.QuadPart / f) * 1000000 + ((now.QuadPart % f) * 1000000) / f;
  }

  struct options_t {
    std::wstring out_dir;  ///< Where the log folder goes; default "<exe folder>\logs".
    int fps = 0;  ///< 0 = react at once (event mode); N = render every frame at N fps like a game.
    bool vsync = false;  ///< Present with sync interval 1 instead of immediately.
    int monitor = -1;  ///< Monitor index; -1 = primary.
    int tile = 16;  ///< Tile size of the random pattern, pixels.
    int poll_us = 500;  ///< Input polling period in event mode.
  };

  FILE *g_log = nullptr;  ///< flash-test.log: human readable, every step.
  FILE *g_csv = nullptr;  ///< flash_events.csv: one row per press.

  void logf(const char *level, const char *fmt, ...) {
    char text[1024];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(text, sizeof(text), fmt, args);
    va_end(args);
    SYSTEMTIME st;
    GetLocalTime(&st);
    char line[1200];
    std::snprintf(line, sizeof(line), "%02d:%02d:%02d.%03d [%s] qpc_us=%lld %s\n", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, level, (long long) qpc_us(), text);
    if (g_log) {
      std::fputs(line, g_log);
      std::fflush(g_log);
    }
    OutputDebugStringA(line);
  }

  std::string narrow(const std::wstring &w) {
    if (w.empty()) {
      return {};
    }
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int) w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int) w.size(), s.data(), n, nullptr, nullptr);
    return s;
  }

  std::string json_escape(const std::string &text) {
    std::string out;
    for (char c : text) {
      if (c == '"' || c == '\\') {
        out += '\\';
        out += c;
      } else if ((unsigned char) c < 0x20) {
        char buf[8];
        std::snprintf(buf, sizeof(buf), "\\u%04x", c);
        out += buf;
      } else {
        out += c;
      }
    }
    return out;
  }

  std::wstring exe_folder() {
    wchar_t path[MAX_PATH];
    const DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH);
    std::wstring p(path, n);
    const auto slash = p.find_last_of(L"\\/");
    return slash == std::wstring::npos ? L"." : p.substr(0, slash);
  }

  bool parse_options(options_t &opt) {
    int argc = 0;
    LPWSTR *argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    for (int i = 1; i < argc; ++i) {
      const std::wstring a = argv[i];
      auto next = [&](void) -> std::wstring {
        return i + 1 < argc ? std::wstring(argv[++i]) : std::wstring();
      };
      if (a == L"--out") {
        opt.out_dir = next();
      } else if (a == L"--fps") {
        opt.fps = std::max(0, _wtoi(next().c_str()));
      } else if (a == L"--vsync") {
        opt.vsync = true;
      } else if (a == L"--monitor") {
        opt.monitor = _wtoi(next().c_str());
      } else if (a == L"--tile") {
        opt.tile = std::clamp(_wtoi(next().c_str()), 2, 256);
      } else if (a == L"--poll-us") {
        opt.poll_us = std::clamp(_wtoi(next().c_str()), 100, 20000);
      } else {
        MessageBoxW(nullptr,
                    L"flash-test.exe [--out <folder>] [--fps <N>] [--vsync] [--monitor <index>] [--tile <px>] [--poll-us <us>]\n\n"
                    L"--fps 0 (default): answer each press at once.\n"
                    L"--fps N: render every frame at N fps and read input once per frame, like a game.",
                    L"Sunshine01 flash test",
                    MB_OK);
        LocalFree(argv);
        return false;
      }
    }
    LocalFree(argv);
    if (opt.out_dir.empty()) {
      opt.out_dir = exe_folder() + L"\\logs";
    }
    return true;
  }

  // ---------------------------------------------------------------- monitors

  struct monitor_t {
    RECT rect {};
    bool primary = false;
    std::wstring name;
  };

  BOOL CALLBACK add_monitor(HMONITOR monitor, HDC, LPRECT, LPARAM user) {
    MONITORINFOEXW info {};
    info.cbSize = sizeof(info);
    if (GetMonitorInfoW(monitor, &info)) {
      auto *list = reinterpret_cast<std::vector<monitor_t> *>(user);
      list->push_back({info.rcMonitor, (info.dwFlags & MONITORINFOF_PRIMARY) != 0, info.szDevice});
    }
    return TRUE;
  }

  // ---------------------------------------------------------------- window

  struct input_flags_t {
    int key_presses = 0;  ///< Space/Enter presses seen by the window since last poll.
    int clicks = 0;  ///< Left clicks since last poll.
    bool quit = false;
  } g_window_input;

  LRESULT CALLBACK window_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
      case WM_KEYDOWN:
        if ((lp & (1 << 30)) == 0) {  // not auto-repeat
          if (wp == VK_ESCAPE) {
            g_window_input.quit = true;
          } else if (wp == VK_SPACE || wp == VK_RETURN) {
            ++g_window_input.key_presses;
          }
        }
        return 0;
      case WM_LBUTTONDOWN:
        ++g_window_input.clicks;
        return 0;
      case WM_SETCURSOR:
        SetCursor(nullptr);
        return TRUE;
      case WM_CLOSE:
      case WM_DESTROY:
        g_window_input.quit = true;
        return 0;
      default:
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
  }

  // ---------------------------------------------------------------- D3D

  template<class T>
  void release(T *&p) {
    if (p) {
      p->Release();
      p = nullptr;
    }
  }

  struct gfx_t {
    ID3D11Device *device = nullptr;
    ID3D11DeviceContext *context = nullptr;
    IDXGISwapChain1 *swapchain = nullptr;
    bool tearing = false;
    std::vector<ID3D11Texture2D *> patterns;  ///< [0] = idle grey, [1..] = random tiles.
    UINT width = 0;
    UINT height = 0;

    ~gfx_t() {
      for (auto *&t : patterns) {
        release(t);
      }
      release(swapchain);
      release(context);
      release(device);
    }
  };

  bool make_texture(gfx_t &g, const std::vector<std::uint32_t> &pixels, ID3D11Texture2D **out) {
    D3D11_TEXTURE2D_DESC desc {};
    desc.Width = g.width;
    desc.Height = g.height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_IMMUTABLE;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA data {};
    data.pSysMem = pixels.data();
    data.SysMemPitch = g.width * 4;
    return SUCCEEDED(g.device->CreateTexture2D(&desc, &data, out));
  }

  bool init_gfx(gfx_t &g, HWND hwnd, const options_t &opt, int pattern_count) {
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    D3D_FEATURE_LEVEL level;
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, nullptr, 0, D3D11_SDK_VERSION, &g.device, &level, &g.context);
    if (FAILED(hr)) {
      logf("ERROR", "D3D11CreateDevice failed hr=0x%08lx", (unsigned long) hr);
      return false;
    }

    IDXGIDevice *dxgi_device = nullptr;
    IDXGIAdapter *adapter = nullptr;
    IDXGIFactory2 *factory = nullptr;
    g.device->QueryInterface(__uuidof(IDXGIDevice), (void **) &dxgi_device);
    dxgi_device->GetAdapter(&adapter);
    adapter->GetParent(__uuidof(IDXGIFactory2), (void **) &factory);
    DXGI_ADAPTER_DESC adesc {};
    adapter->GetDesc(&adesc);
    logf("INFO", "GPU: %s (feature level 0x%x)", narrow(adesc.Description).c_str(), (unsigned) level);

    IDXGIFactory5 *factory5 = nullptr;
    if (SUCCEEDED(factory->QueryInterface(__uuidof(IDXGIFactory5), (void **) &factory5))) {
      BOOL allow = FALSE;
      if (SUCCEEDED(factory5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allow, sizeof(allow)))) {
        g.tearing = allow == TRUE;
      }
      release(factory5);
    }
    if (opt.vsync) {
      g.tearing = false;
    }

    DXGI_SWAP_CHAIN_DESC1 sd {};
    sd.Width = g.width;
    sd.Height = g.height;
    sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = 2;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    sd.Flags = g.tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;
    hr = factory->CreateSwapChainForHwnd(g.device, hwnd, &sd, nullptr, nullptr, &g.swapchain);
    factory->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);
    release(factory);
    release(adapter);
    release(dxgi_device);
    if (FAILED(hr)) {
      logf("ERROR", "CreateSwapChainForHwnd failed hr=0x%08lx", (unsigned long) hr);
      return false;
    }
    logf("INFO", "Swap chain %ux%u flip-discard, tearing %s, vsync %s", g.width, g.height, g.tearing ? "on" : "off", opt.vsync ? "on" : "off");

    // Pattern 0: still mid grey. Others: random coloured tiles, each from its own seed.
    std::vector<std::uint32_t> pixels((size_t) g.width * g.height);
    std::fill(pixels.begin(), pixels.end(), 0xFF404040u);
    g.patterns.assign(pattern_count, nullptr);
    if (!make_texture(g, pixels, &g.patterns[0])) {
      logf("ERROR", "Could not create the grey texture");
      return false;
    }
    const int tile = opt.tile;
    for (int i = 1; i < pattern_count; ++i) {
      std::mt19937 rng(0x5301u + (unsigned) i);
      const UINT tiles_x = (g.width + tile - 1) / tile;
      std::vector<std::uint32_t> row_colors(tiles_x);
      for (UINT y = 0; y < g.height; ++y) {
        if (y % tile == 0) {
          for (auto &c : row_colors) {
            c = 0xFF000000u | (rng() & 0x00FFFFFFu);
          }
        }
        std::uint32_t *row = pixels.data() + (size_t) y * g.width;
        for (UINT x = 0; x < g.width; ++x) {
          row[x] = row_colors[x / tile];
        }
      }
      if (!make_texture(g, pixels, &g.patterns[i])) {
        logf("ERROR", "Could not create pattern texture %d", i);
        return false;
      }
    }
    logf("INFO", "Created %d pattern textures (tile %d px)", pattern_count, tile);
    return true;
  }

  /// Copy one pattern into the back buffer and present. Returns the HRESULT of Present.
  HRESULT show(gfx_t &g, int pattern, bool vsync) {
    ID3D11Texture2D *back = nullptr;
    HRESULT hr = g.swapchain->GetBuffer(0, __uuidof(ID3D11Texture2D), (void **) &back);
    if (FAILED(hr)) {
      return hr;
    }
    g.context->CopyResource(back, g.patterns[pattern]);
    release(back);
    return g.swapchain->Present(vsync ? 1 : 0, g.tearing ? DXGI_PRESENT_ALLOW_TEARING : 0);
  }

  // ---------------------------------------------------------------- polling timer

  struct poll_timer_t {
    HANDLE timer = nullptr;
    bool high_resolution = false;

    poll_timer_t() {
      // CREATE_WAITABLE_TIMER_HIGH_RESOLUTION (Windows 10 1803+); fall back to a normal timer.
      timer = CreateWaitableTimerExW(nullptr, nullptr, 0x00000002, TIMER_ALL_ACCESS);
      high_resolution = timer != nullptr;
      if (!timer) {
        timer = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
      }
    }

    ~poll_timer_t() {
      if (timer) {
        CloseHandle(timer);
      }
    }

    void wait_us(int us) {
      if (!timer) {
        Sleep(1);
        return;
      }
      LARGE_INTEGER due;
      due.QuadPart = -(LONGLONG) us * 10;  // relative, 100 ns units
      SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE);
      WaitForSingleObject(timer, 50);
    }
  };

  // ---------------------------------------------------------------- statistics

  struct gap_stats_t {
    std::vector<std::int64_t> gaps;

    void add(std::int64_t gap) {
      if (gaps.size() < 2000000) {
        gaps.push_back(gap);
      }
    }

    std::string text() {
      if (gaps.empty()) {
        return "no samples";
      }
      std::sort(gaps.begin(), gaps.end());
      auto at = [&](double p) {
        return gaps[std::min(gaps.size() - 1, (size_t) (p / 100.0 * gaps.size()))];
      };
      char buf[200];
      std::snprintf(buf, sizeof(buf), "n=%zu p50=%lld us p99=%lld us max=%lld us", gaps.size(), (long long) at(50), (long long) at(99), (long long) gaps.back());
      return buf;
    }
  };

  const char *button_names(WORD b, char *buf, size_t size) {
    static const struct {
      WORD bit;
      const char *name;
    } names[] = {
      {XINPUT_GAMEPAD_A, "A"},
      {XINPUT_GAMEPAD_B, "B"},
      {XINPUT_GAMEPAD_X, "X"},
      {XINPUT_GAMEPAD_Y, "Y"},
      {XINPUT_GAMEPAD_LEFT_SHOULDER, "LB"},
      {XINPUT_GAMEPAD_RIGHT_SHOULDER, "RB"},
      {XINPUT_GAMEPAD_BACK, "Back"},
      {XINPUT_GAMEPAD_START, "Start"},
      {XINPUT_GAMEPAD_LEFT_THUMB, "LS"},
      {XINPUT_GAMEPAD_RIGHT_THUMB, "RS"},
      {XINPUT_GAMEPAD_DPAD_UP, "Up"},
      {XINPUT_GAMEPAD_DPAD_DOWN, "Down"},
      {XINPUT_GAMEPAD_DPAD_LEFT, "Left"},
      {XINPUT_GAMEPAD_DPAD_RIGHT, "Right"},
    };

    buf[0] = '\0';
    for (const auto &n : names) {
      if (b & n.bit) {
        if (buf[0]) {
          strncat(buf, "+", size - std::strlen(buf) - 1);
        }
        strncat(buf, n.name, size - std::strlen(buf) - 1);
      }
    }
    return buf;
  }
}  // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, PWSTR, int) {
  QueryPerformanceFrequency(&g_qpc_freq);

  options_t opt;
  if (!parse_options(opt)) {
    return 2;
  }

  // Real pixels on scaled displays (the Legion runs 2560x1600 at a scale factor).
  using set_dpi_fn = BOOL(WINAPI *)(HANDLE);
  if (auto fn = reinterpret_cast<set_dpi_fn>(reinterpret_cast<void *>(GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetProcessDpiAwarenessContext")))) {
    fn((HANDLE) -4);  // DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2
  }

  // Log folder: <out>\flash_<YYYYMMDD-HHMMSS>
  wchar_t stamp[32];
  {
    std::time_t now = std::time(nullptr);
    std::tm tm {};
    localtime_s(&tm, &now);
    wcsftime(stamp, 32, L"%Y%m%d-%H%M%S", &tm);
  }
  const std::wstring folder = opt.out_dir + L"\\flash_" + stamp;
  CreateDirectoryW(opt.out_dir.c_str(), nullptr);
  CreateDirectoryW(folder.c_str(), nullptr);
  g_log = _wfopen((folder + L"\\flash-test.log").c_str(), L"w");
  g_csv = _wfopen((folder + L"\\flash_events.csv").c_str(), L"w");
  if (!g_log || !g_csv) {
    MessageBoxW(nullptr, (L"Could not write the log folder:\n" + folder).c_str(), L"Sunshine01 flash test", MB_OK | MB_ICONERROR);
    return 1;
  }
  std::fputs("seq,source,user,buttons,new_buttons,packet,t_seen_qpc_us,t_render_qpc_us,t_present_return_qpc_us,pattern,present_hr,since_last_poll_us\n", g_csv);
  std::fflush(g_csv);
  logf("INFO", "Sunshine01 flash test started, log folder %s", narrow(folder).c_str());
  logf("INFO", "QPC frequency %lld Hz", (long long) g_qpc_freq.QuadPart);

  // Monitor
  std::vector<monitor_t> monitors;
  EnumDisplayMonitors(nullptr, nullptr, add_monitor, (LPARAM) &monitors);
  if (monitors.empty()) {
    logf("ERROR", "No monitor found");
    return 1;
  }
  int chosen = 0;
  for (size_t i = 0; i < monitors.size(); ++i) {
    const auto &m = monitors[i];
    logf("INFO", "Monitor %zu: %s %ldx%ld at %ld,%ld%s", i, narrow(m.name).c_str(), m.rect.right - m.rect.left, m.rect.bottom - m.rect.top, m.rect.left, m.rect.top, m.primary ? " (primary)" : "");
    if (opt.monitor < 0 && m.primary) {
      chosen = (int) i;
    }
  }
  if (opt.monitor >= 0 && opt.monitor < (int) monitors.size()) {
    chosen = opt.monitor;
  }
  const RECT r = monitors[chosen].rect;
  DEVMODEW dm {};
  dm.dmSize = sizeof(dm);
  int refresh_hz = 0;
  if (EnumDisplaySettingsW(monitors[chosen].name.c_str(), ENUM_CURRENT_SETTINGS, &dm)) {
    refresh_hz = (int) dm.dmDisplayFrequency;
  }
  logf("INFO", "Using monitor %d, refresh %d Hz", chosen, refresh_hz);

  // Window: borderless, covering the monitor.
  WNDCLASSW wc {};
  wc.lpfnWndProc = window_proc;
  wc.hInstance = instance;
  wc.lpszClassName = L"Sunshine01FlashTest";
  wc.hCursor = nullptr;
  RegisterClassW(&wc);
  HWND hwnd = CreateWindowExW(WS_EX_APPWINDOW, wc.lpszClassName, L"Sunshine01 flash test", WS_POPUP | WS_VISIBLE, r.left, r.top, r.right - r.left, r.bottom - r.top, nullptr, nullptr, instance, nullptr);
  if (!hwnd) {
    logf("ERROR", "CreateWindowEx failed, error %lu", GetLastError());
    return 1;
  }
  SetForegroundWindow(hwnd);
  ShowCursor(FALSE);

  RECT client {};
  GetClientRect(hwnd, &client);
  gfx_t g;
  g.width = (UINT) (client.right - client.left);
  g.height = (UINT) (client.bottom - client.top);
  const int pattern_count = 9;  // grey + 8 patterns, used in turn so two presses never look alike
  if (!init_gfx(g, hwnd, opt, pattern_count)) {
    MessageBoxW(hwnd, L"Direct3D setup failed. See flash-test.log.", L"Sunshine01 flash test", MB_OK | MB_ICONERROR);
    return 1;
  }

  // session_flash.json: everything the analysis needs to put this log on the host clock.
  {
    FILE *meta = _wfopen((folder + L"\\session_flash.json").c_str(), L"w");
    if (meta) {
      char local[32];
      std::time_t now = std::time(nullptr);
      std::tm tm {};
      localtime_s(&tm, &now);
      std::strftime(local, sizeof(local), "%Y-%m-%dT%H:%M:%S", &tm);
      std::fprintf(meta,
                   "{\n  \"schema\": 1,\n  \"side\": \"flash_test\",\n  \"clock\": \"QueryPerformanceCounter microseconds since boot\",\n"
                   "  \"qpc_frequency\": %lld,\n  \"started_local\": \"%s\",\n  \"started_qpc_us\": %lld,\n"
                   "  \"width\": %u,\n  \"height\": %u,\n  \"refresh_hz\": %d,\n  \"monitor\": \"%s\",\n"
                   "  \"mode\": \"%s\",\n  \"fps\": %d,\n  \"vsync\": %s,\n  \"tearing\": %s,\n  \"poll_us\": %d,\n  \"tile\": %d\n}\n",
                   (long long) g_qpc_freq.QuadPart,
                   local,
                   (long long) qpc_us(),
                   g.width,
                   g.height,
                   refresh_hz,
                   json_escape(narrow(monitors[chosen].name)).c_str(),
                   opt.fps ? "game" : "event",
                   opt.fps,
                   opt.vsync ? "true" : "false",
                   g.tearing ? "true" : "false",
                   opt.poll_us,
                   opt.tile);
      std::fclose(meta);
    }
  }

  // timeBeginPeriod keeps Sleep and the fallback timer at 1 ms.
  using tbp_fn = UINT(WINAPI *)(UINT);
  HMODULE winmm = LoadLibraryW(L"winmm.dll");
  auto time_begin = winmm ? reinterpret_cast<tbp_fn>(reinterpret_cast<void *>(GetProcAddress(winmm, "timeBeginPeriod"))) : nullptr;
  auto time_end = winmm ? reinterpret_cast<tbp_fn>(reinterpret_cast<void *>(GetProcAddress(winmm, "timeEndPeriod"))) : nullptr;
  if (time_begin) {
    time_begin(1);
  }

  HRESULT hr = show(g, 0, opt.vsync);
  logf("INFO", "Grey screen presented (hr=0x%08lx). Mode %s%s. Press a gamepad button, Space, Enter or click.", (unsigned long) hr, opt.fps ? "game at " : "event (answers at once)", opt.fps ? std::to_string(opt.fps).append(" fps").c_str() : "");

  poll_timer_t timer;
  logf("INFO", "Input poll timer: %s, period %d us", timer.high_resolution ? "high resolution" : "normal (1 ms)", opt.poll_us);

  XINPUT_STATE last[XUSER_MAX_COUNT] {};
  bool connected[XUSER_MAX_COUNT] {};
  std::int64_t back_start_since = 0;
  std::int64_t last_poll = qpc_us();
  std::int64_t last_connect_check = 0;
  std::int64_t next_frame = qpc_us();
  const std::int64_t frame_us = opt.fps ? 1000000 / opt.fps : 0;
  int pattern = 0;
  int next_pattern = 1;
  long long seq = 0;
  gap_stats_t poll_gaps;
  gap_stats_t present_us;

  while (!g_window_input.quit) {
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
      TranslateMessage(&msg);
      DispatchMessageW(&msg);
    }
    if (g_window_input.quit) {
      break;
    }

    // Wait for the next poll (event mode) or the next frame (game mode).
    if (frame_us) {
      std::int64_t now = qpc_us();
      while (now < next_frame) {
        const std::int64_t left = next_frame - now;
        if (left > 1500) {
          timer.wait_us((int) (left - 1000));
        } else {
          YieldProcessor();
        }
        now = qpc_us();
      }
      next_frame += frame_us;
      if (now - next_frame > 4 * frame_us) {
        next_frame = now + frame_us;  // fell far behind (window moved, debugger): resync
      }
    } else {
      timer.wait_us(opt.poll_us);
    }

    const std::int64_t poll_time = qpc_us();
    const std::int64_t since_last_poll = poll_time - last_poll;
    poll_gaps.add(since_last_poll);
    last_poll = poll_time;

    struct press_t {
      const char *source;
      int user;
      WORD buttons;
      WORD new_buttons;
      DWORD packet;
    };

    std::vector<press_t> presses;

    // Only poll connected pads every time; probe disconnected ones once a second (XInput is slow on empty slots).
    const bool probe_all = poll_time - last_connect_check > 1000000;
    if (probe_all) {
      last_connect_check = poll_time;
    }
    for (DWORD u = 0; u < XUSER_MAX_COUNT; ++u) {
      if (!connected[u] && !probe_all) {
        continue;
      }
      XINPUT_STATE st {};
      const bool ok = XInputGetState(u, &st) == ERROR_SUCCESS;
      if (ok != connected[u]) {
        logf("INFO", "Gamepad %lu %s", (unsigned long) u, ok ? "connected" : "disconnected");
        connected[u] = ok;
        last[u] = st;
        continue;
      }
      if (!ok) {
        continue;
      }
      const WORD now_b = st.Gamepad.wButtons;
      const WORD new_b = now_b & ~last[u].Gamepad.wButtons;
      if (new_b) {
        presses.push_back({"pad", (int) u, now_b, new_b, st.dwPacketNumber});
      }
      // Back+Start held for 2 s quits.
      const WORD quit_combo = XINPUT_GAMEPAD_BACK | XINPUT_GAMEPAD_START;
      if ((now_b & quit_combo) == quit_combo) {
        if (!back_start_since) {
          back_start_since = poll_time;
        } else if (poll_time - back_start_since > 2000000) {
          logf("INFO", "Back+Start held for 2 s, quitting");
          g_window_input.quit = true;
        }
      } else {
        back_start_since = 0;
      }
      last[u] = st;
    }
    for (; g_window_input.key_presses > 0; --g_window_input.key_presses) {
      presses.push_back({"key", -1, 0, 0, 0});
    }
    for (; g_window_input.clicks > 0; --g_window_input.clicks) {
      presses.push_back({"click", -1, 0, 0, 0});
    }

    const bool pressed = !presses.empty();
    if (pressed) {
      pattern = next_pattern;
      next_pattern = next_pattern % (pattern_count - 1) + 1;
    }

    // Event mode presents only on a press; game mode presents every frame.
    if (pressed || frame_us) {
      const std::int64_t t_render = qpc_us();
      hr = show(g, pattern, opt.vsync);
      const std::int64_t t_present = qpc_us();
      present_us.add(t_present - t_render);
      if (FAILED(hr)) {
        logf("WARN", "Present failed hr=0x%08lx", (unsigned long) hr);
      }
      for (const auto &p : presses) {
        ++seq;
        char names[96];
        char names_new[96];
        std::fprintf(g_csv, "%lld,%s,%d,%s,%s,%lu,%lld,%lld,%lld,%d,0x%08lx,%lld\n", seq, p.source, p.user, button_names(p.buttons, names, sizeof(names)), button_names(p.new_buttons, names_new, sizeof(names_new)), (unsigned long) p.packet, (long long) poll_time, (long long) t_render, (long long) t_present, pattern, (unsigned long) hr, (long long) since_last_poll);
        logf("INFO", "Press %lld from %s %d [%s] -> pattern %d, seen->present return %.3f ms", seq, p.source, p.user, names_new, pattern, (t_present - poll_time) / 1000.0);
      }
      if (pressed) {
        std::fflush(g_csv);
      }
      if (presses.size() > 1) {
        logf("WARN", "%zu presses in one poll; they share one screen change", presses.size());
      }
    }
  }

  logf("INFO", "Quitting after %lld presses", seq);
  logf("INFO", "Poll gaps: %s", poll_gaps.text().c_str());
  logf("INFO", "Copy+Present call time: %s", present_us.text().c_str());
  if (time_end) {
    time_end(1);
  }
  std::fclose(g_csv);
  std::fclose(g_log);
  DestroyWindow(hwnd);
  return 0;
}
