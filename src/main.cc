// Virtual Browser — CEF OSR stealth browser (Windows MVP)
//
// Core invariants:
//  - The CEF browser lives in off-screen rendering mode with a virtual
//    viewport equal to the full physical display. No native window is ever
//    given to Chromium for page content.
//  - Page-visible fullscreen, visibility and focus state is owned by CEF and
//    never tied to the host window state.
//  - "Close" and "minimize" are fake: the UI is hidden to the system tray and
//    the OSR browser keeps rendering and running its timers/heartbeats.

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <windowsx.h>
#include <shellapi.h>
#include <commctrl.h>
#include <dwmapi.h>
#include <timeapi.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

// Windows SDK headers define GetNextSibling/GetFirstChild as macros, which
// collide with CefDOMNode methods. CEF headers expect them undefined.
#ifdef GetNextSibling
#undef GetNextSibling
#endif
#ifdef GetFirstChild
#undef GetFirstChild
#endif

#include "include/cef_app.h"
#include "include/cef_browser.h"
#include "include/cef_client.h"
#include "include/cef_command_line.h"
#include "include/cef_display_handler.h"
#include "include/cef_life_span_handler.h"
#include "include/cef_render_handler.h"

#pragma comment(lib, "ws2_32.lib")

namespace {

constexpr wchar_t kWndClass[] = L"VirtualBrowserOsrWindow";
constexpr UINT kTrayMsg = WM_APP + 1;
constexpr UINT kCtlMsg = WM_APP + 2;
constexpr UINT kNavMsg = WM_APP + 3;
constexpr UINT kClickMsg = WM_APP + 4;
constexpr UINT kStatusMsg = WM_APP + 5;
constexpr UINT kFrameMsg = WM_APP + 6;
constexpr UINT_PTR kFrameTimer = 1;
constexpr UINT kTrayId = 1;
constexpr int kCmdGo = 101;
constexpr int kHotkeyToggle = 1;

enum CtlCommand {
  CTL_NONE = 0,
  CTL_HIDE = 1,
  CTL_SHOW = 2,
  CTL_REALQUIT = 3,
};

HWND g_hwnd = nullptr;
HWND g_edit = nullptr;
HWND g_go = nullptr;
HFONT g_ui_font = nullptr;
NOTIFYICONDATAW g_tray{};
bool g_tray_added = false;
bool g_exiting = false;
bool g_ever_hidden_balloon = false;

std::atomic<bool> g_frame_stop{false};
std::atomic<bool> g_frame_posted{false};
std::thread g_frame_thread;

int g_virtual_w = 1920;
int g_virtual_h = 1080;
int g_avail_w = 1920;
int g_avail_h = 1040;
float g_dpi_scale = 1.0f;
RECT g_work_area{0, 0, 1920, 1040};

int g_frame_w = 0;
int g_frame_h = 0;
std::vector<unsigned char> g_frame;

float g_scale = 1.0f;
int g_off_x = 0;
int g_off_y = 0;

std::mutex g_state_mutex;
std::wstring g_current_url = L"https://www.bing.com/";
std::wstring g_current_title = L"Virtual Browser";

CefRefPtr<CefBrowser> g_browser;
CefRefPtr<class BrowserClient> g_client;
CefRefPtr<class BrowserApp> g_app;

std::mutex g_log_mutex;
std::ofstream g_log_file;

void Log(const char* fmt, ...) {
  char buf[2048];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  std::lock_guard<std::mutex> lock(g_log_mutex);
  OutputDebugStringA(buf);
  OutputDebugStringA("\n");
  if (g_log_file.is_open()) {
    SYSTEMTIME st;
    GetLocalTime(&st);
    char prefix[64];
    snprintf(prefix, sizeof(prefix), "%02d:%02d:%02d.%03d ", st.wHour, st.wMinute,
             st.wSecond, st.wMilliseconds);
    g_log_file << prefix << buf << "\n";
    g_log_file.flush();
  }
}

void StartFramePump() {
  if (g_frame_thread.joinable()) return;
  g_frame_stop.store(false);
  g_frame_thread = std::thread([] {
    // A high-resolution waitable timer keeps the external BeginFrame pump at
    // a stable 60Hz; WM_TIMER can be coalesced down to ~40Hz on Windows.
    HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, 0x00000002,
                                          TIMER_ALL_ACCESS);
    if (!timer) {
      timer = CreateWaitableTimerW(nullptr, FALSE, nullptr);
    }
    Log("[pump] frame thread started (high_res=%d)", timer != nullptr);
    while (!g_frame_stop.load() && timer) {
      LARGE_INTEGER due;
      due.QuadPart = -15000LL;  // request slightly ahead of 16.7ms to offset wake/post latency
      if (!SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) break;
      DWORD w = WaitForSingleObject(timer, 100);
      if (g_frame_stop.load()) break;
      if (w == WAIT_OBJECT_0 && g_hwnd) {
        if (!g_frame_posted.exchange(true)) {
          if (!PostMessageW(g_hwnd, kFrameMsg, 0, 0)) {
            g_frame_posted.store(false);
          }
        }
      }
    }
    if (timer) CloseHandle(timer);
  });
}

void StopFramePump() {
  g_frame_stop.store(true);
  if (g_frame_thread.joinable()) g_frame_thread.join();
}

std::wstring ExeDir() {
  wchar_t path[MAX_PATH] = {};
  GetModuleFileNameW(nullptr, path, MAX_PATH);
  std::wstring s(path);
  auto pos = s.find_last_of(L"\\/");
  return pos == std::wstring::npos ? L"." : s.substr(0, pos);
}

std::wstring WidenAscii(const std::string& s) {
  return std::wstring(s.begin(), s.end());
}

std::string Trim(std::string s) {
  while (!s.empty() && (s.back() == '\r' || s.back() == '\n' || s.back() == ' ' ||
                        s.back() == '\t')) {
    s.pop_back();
  }
  size_t i = 0;
  while (i < s.size() && (s[i] == ' ' || s[i] == '\t')) i++;
  return s.substr(i);
}

void ComputeLayout(const RECT& client, int* out_w, int* out_h) {
  int cw = std::max(1, (int)(client.right - client.left));
  int ch = std::max(1, (int)(client.bottom - client.top));
  float sx = (float)cw / (float)g_virtual_w;
  float sy = (float)ch / (float)g_virtual_h;
  g_scale = std::min(sx, sy);
  int dw = (int)(g_virtual_w * g_scale);
  int dh = (int)(g_virtual_h * g_scale);
  g_off_x = (cw - dw) / 2;
  g_off_y = (ch - dh) / 2;
  if (out_w) *out_w = dw;
  if (out_h) *out_h = dh;
}

void UpdateTrayTip() {
  if (!g_tray_added) return;
  std::wstring tip = L"Virtual Browser";
  {
    std::lock_guard<std::mutex> lock(g_state_mutex);
    if (!g_current_title.empty()) tip = L"Virtual Browser - " + g_current_title;
  }
  if (tip.size() > 120) tip = tip.substr(0, 120);
  wcsncpy_s(g_tray.szTip, tip.c_str(), _TRUNCATE);
  g_tray.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
  Shell_NotifyIconW(NIM_MODIFY, &g_tray);
}

void AddTrayIcon(HWND hwnd) {
  if (g_tray_added) return;
  ZeroMemory(&g_tray, sizeof(g_tray));
  g_tray.cbSize = sizeof(g_tray);
  g_tray.hWnd = hwnd;
  g_tray.uID = kTrayId;
  g_tray.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
  g_tray.uCallbackMessage = kTrayMsg;
  g_tray.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
  wcscpy_s(g_tray.szTip, L"Virtual Browser");
  if (Shell_NotifyIconW(NIM_ADD, &g_tray)) {
    g_tray_added = true;
    Log("[tray] added");
  }
}

void RemoveTrayIcon() {
  if (!g_tray_added) return;
  Shell_NotifyIconW(NIM_DELETE, &g_tray);
  g_tray_added = false;
}

void HideToTray(const char* reason) {
  if (g_exiting) return;
  if (IsWindowVisible(g_hwnd)) {
    ShowWindow(g_hwnd, SW_HIDE);
  }
  Log("[lifecycle] host window hidden (%s); CEF WasHidden/focus untouched",
      reason ? reason : "close");
  if (!g_ever_hidden_balloon) {
    g_ever_hidden_balloon = true;
    g_tray.uFlags = NIF_INFO;
    g_tray.uTimeout = 3000;
    g_tray.dwInfoFlags = NIIF_INFO;
    wcscpy_s(g_tray.szInfoTitle, L"Virtual Browser");
    wcscpy_s(g_tray.szInfo, L"窗口已收进托盘，页面与心跳继续运行。双击托盘图标或按 Ctrl+Alt+B 恢复。");
    Shell_NotifyIconW(NIM_MODIFY, &g_tray);
  }
}

void ShowFromTray() {
  if (g_exiting) return;
  if (IsIconic(g_hwnd)) {
    ShowWindow(g_hwnd, SW_RESTORE);
  } else {
    ShowWindow(g_hwnd, SW_SHOW);
  }
  SetForegroundWindow(g_hwnd);
  InvalidateRect(g_hwnd, nullptr, FALSE);
  if (g_browser && g_browser->GetHost()) {
    g_browser->GetHost()->Invalidate(PET_VIEW);
  }
  Log("[lifecycle] host window shown; page state never changed");
}

void SetCurrentUrl(const std::wstring& url) {
  {
    std::lock_guard<std::mutex> lock(g_state_mutex);
    g_current_url = url;
  }
}

std::wstring GetCurrentUrl() {
  std::lock_guard<std::mutex> lock(g_state_mutex);
  return g_current_url;
}

void SetCurrentTitle(const std::wstring& title) {
  {
    std::lock_guard<std::mutex> lock(g_state_mutex);
    g_current_title = title;
  }
  std::wstring wnd_title = L"Virtual Browser";
  if (!title.empty()) wnd_title += L" - " + title;
  if (g_hwnd) SetWindowTextW(g_hwnd, wnd_title.c_str());
  UpdateTrayTip();
}

std::wstring NormalizeUrl(std::wstring input) {
  while (!input.empty() && (input.front() == L' ' || input.front() == L'\t')) input.erase(input.begin());
  while (!input.empty() && (input.back() == L' ' || input.back() == L'\t')) input.pop_back();
  if (input.empty()) return input;
  if (input.find(L"://") != std::wstring::npos || input.rfind(L"about:", 0) == 0 ||
      input.rfind(L"data:", 0) == 0 || input.rfind(L"file:", 0) == 0 ||
      input.rfind(L"chrome:", 0) == 0) {
    return input;
  }
  if (input.size() >= 2 && input[1] == L':' && (input[0] == L'C' || input[0] == L'c' ||
      (input[0] >= L'A' && input[0] <= L'Z') || (input[0] >= L'a' && input[0] <= L'z'))) {
    std::wstring p = input;
    std::replace(p.begin(), p.end(), L'\\', L'/');
    return L"file:///" + p;
  }
  if (input.find(L'.') != std::wstring::npos && input.find(L' ') == std::wstring::npos) {
    return L"https://" + input;
  }
  std::wstring q = L"https://www.bing.com/search?q=" + input;
  return q;
}

void Navigate(const std::wstring& raw) {
  std::wstring url = NormalizeUrl(raw);
  if (url.empty()) return;
  SetCurrentUrl(url);
  if (g_browser && g_browser->GetMainFrame()) {
    CefString cef_url;
    cef_url.FromWString(url);
    Log("[nav] LoadURL");
    g_browser->GetMainFrame()->LoadURL(cef_url);
  }
}

void ShowToolbar(bool show) {
  int cmd = show ? SW_SHOW : SW_HIDE;
  if (g_edit) ShowWindow(g_edit, cmd);
  if (g_go) ShowWindow(g_go, cmd);
  if (show && g_edit) {
    std::wstring url = GetCurrentUrl();
    SetWindowTextW(g_edit, url.c_str());
    SetFocus(g_edit);
    SendMessageW(g_edit, EM_SETSEL, 0, -1);
  } else if (!show && g_hwnd) {
    SetFocus(g_hwnd);
  }
}

void LayoutToolbar(int cw) {
  if (!g_edit || !g_go) return;
  int edit_w = std::max(120, cw - 112);
  MoveWindow(g_edit, 10, 10, edit_w, 30, TRUE);
  MoveWindow(g_go, 10 + edit_w + 8, 10, 84, 30, TRUE);
}

void NavigateFromEdit() {
  if (!g_edit) return;
  wchar_t buf[4096] = {};
  GetWindowTextW(g_edit, buf, 4096);
  std::wstring text = buf;
  ShowToolbar(false);
  if (!text.empty()) Navigate(text);
}

LRESULT CALLBACK EditSubclassProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam,
                                  UINT_PTR, DWORD_PTR) {
  if (msg == WM_KEYDOWN) {
    if (wparam == VK_RETURN) {
      PostMessageW(g_hwnd, WM_COMMAND, MAKEWPARAM(kCmdGo, BN_CLICKED), 0);
      return 0;
    }
    if (wparam == VK_ESCAPE) {
      ShowToolbar(false);
      return 0;
    }
  }
  return DefSubclassProc(hwnd, msg, wparam, lparam);
}

void CreateToolbar(HWND hwnd) {
  HINSTANCE inst = (HINSTANCE)GetWindowLongPtrW(hwnd, GWLP_HINSTANCE);
  g_ui_font = (HFONT)GetStockObject(DEFAULT_GUI_FONT);
  g_edit = CreateWindowExW(0, L"EDIT", L"",
                           WS_CHILD | ES_AUTOHSCROLL,
                           10, 10, 600, 30, hwnd, (HMENU)(INT_PTR)100, inst, nullptr);
  g_go = CreateWindowExW(0, L"BUTTON", L"转到",
                         WS_CHILD | BS_PUSHBUTTON,
                         620, 10, 84, 30, hwnd, (HMENU)(INT_PTR)kCmdGo, inst, nullptr);
  if (g_edit) {
    SendMessageW(g_edit, WM_SETFONT, (WPARAM)g_ui_font, TRUE);
    SetWindowSubclass(g_edit, EditSubclassProc, 0, 0);
  }
  if (g_go) SendMessageW(g_go, WM_SETFONT, (WPARAM)g_ui_font, TRUE);
}

void DrawFrame(HDC dc, const RECT& client) {
  HBRUSH black = (HBRUSH)GetStockObject(BLACK_BRUSH);
  FillRect(dc, &client, black);
  if (g_frame.empty() || g_frame_w <= 0 || g_frame_h <= 0) return;
  int dw = 0, dh = 0;
  ComputeLayout(client, &dw, &dh);
  BITMAPINFO bmi{};
  bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  bmi.bmiHeader.biWidth = g_frame_w;
  bmi.bmiHeader.biHeight = -g_frame_h;
  bmi.bmiHeader.biPlanes = 1;
  bmi.bmiHeader.biBitCount = 32;
  bmi.bmiHeader.biCompression = BI_RGB;
  SetStretchBltMode(dc, COLORONCOLOR);
  SetBrushOrgEx(dc, 0, 0, nullptr);
  StretchDIBits(dc, g_off_x, g_off_y, dw, dh, 0, 0, g_frame_w, g_frame_h,
                g_frame.data(), &bmi, DIB_RGB_COLORS, SRCCOPY);
}

uint32_t CurrentModifiers() {
  uint32_t mods = 0;
  if (GetKeyState(VK_SHIFT) & 0x8000) mods |= EVENTFLAG_SHIFT_DOWN;
  if (GetKeyState(VK_CONTROL) & 0x8000) mods |= EVENTFLAG_CONTROL_DOWN;
  if (GetKeyState(VK_MENU) & 0x8000) mods |= EVENTFLAG_ALT_DOWN;
  return mods;
}

CefMouseEvent MakeMouseEvent(int client_x, int client_y) {
  RECT rc{};
  GetClientRect(g_hwnd, &rc);
  ComputeLayout(rc, nullptr, nullptr);
  int vx = (int)((client_x - g_off_x) / g_scale);
  int vy = (int)((client_y - g_off_y) / g_scale);
  vx = std::clamp(vx, 0, g_virtual_w - 1);
  vy = std::clamp(vy, 0, g_virtual_h - 1);
  CefMouseEvent ev;
  ev.x = vx;
  ev.y = vy;
  ev.modifiers = 0;
  return ev;
}

void SendVirtualClick(int vx, int vy) {
  if (!g_browser || !g_browser->GetHost()) return;
  CefMouseEvent ev;
  ev.x = std::clamp(vx, 0, g_virtual_w - 1);
  ev.y = std::clamp(vy, 0, g_virtual_h - 1);
  ev.modifiers = 0;
  g_browser->GetHost()->SendMouseMoveEvent(ev, false);
  g_browser->GetHost()->SendMouseClickEvent(ev, MBT_LEFT, false, 1);
  g_browser->GetHost()->SendMouseClickEvent(ev, MBT_LEFT, true, 1);
  Log("[ctl] synthetic left click at %d,%d", ev.x, ev.y);
}

void RequestRealExit() {
  if (g_exiting) return;
  g_exiting = true;
  Log("[lifecycle] REAL EXIT requested");
  HideToTray("real-exit");
  RemoveTrayIcon();
  if (g_browser && g_browser->GetHost()) {
    g_browser->GetHost()->CloseBrowser(true);
  } else {
    CefQuitMessageLoop();
  }
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
  switch (msg) {
    case WM_ERASEBKGND:
      return 1;

    case WM_SIZE:
      LayoutToolbar(LOWORD(lparam));
      if ((wparam == SIZE_RESTORED || wparam == SIZE_MAXIMIZED) && g_browser &&
          g_browser->GetHost()) {
        // A real minimize/restore changes the host window only; refresh the
        // cached OSR frame so the page reappears immediately.
        g_browser->GetHost()->Invalidate(PET_VIEW);
      }
      InvalidateRect(hwnd, nullptr, FALSE);
      return 0;

    case WM_PAINT: {
      PAINTSTRUCT ps;
      HDC dc = BeginPaint(hwnd, &ps);
      RECT rc{};
      GetClientRect(hwnd, &rc);
      int bw = std::max(1, (int)(rc.right - rc.left));
      int bh = std::max(1, (int)(rc.bottom - rc.top));
      // Compose the black letterbox + scaled page into an off-screen bitmap
      // and present it with a single BitBlt. Drawing directly to the window DC
      // (FillRect then a ~15MB StretchDIBits) lets DWM show a black/partial
      // frame mid-paint, which looks like page flicker.
      static HDC back_dc = nullptr;
      static HBITMAP back_bmp = nullptr;
      static HGDIOBJ back_old = nullptr;
      static int back_w = 0, back_h = 0;
      if (!back_dc) back_dc = CreateCompatibleDC(dc);
      if (!back_dc) {
        DrawFrame(dc, rc);
        EndPaint(hwnd, &ps);
        return 0;
      }
      if (back_w != bw || back_h != bh || !back_bmp) {
        if (back_bmp) {
          SelectObject(back_dc, back_old);
          DeleteObject(back_bmp);
          back_bmp = nullptr;
        }
        back_bmp = CreateCompatibleBitmap(dc, bw, bh);
        back_old = SelectObject(back_dc, back_bmp);
        back_w = bw;
        back_h = bh;
      }
      DrawFrame(back_dc, rc);
      BitBlt(dc, 0, 0, bw, bh, back_dc, 0, 0, SRCCOPY);
      EndPaint(hwnd, &ps);
      return 0;
    }

    case kFrameMsg:
      g_frame_posted.store(false);
      if (g_browser && g_browser->GetHost() && !g_exiting) {
        g_browser->GetHost()->SendExternalBeginFrame();
      }
      return 0;

    case WM_SETFOCUS:
      // Deliberately do not alter the OSR browser's focus state.
      return 0;

    case WM_KILLFOCUS:
      // Host window losing focus must not notify the page. CEF focus stays true.
      return 0;

    case WM_MOUSEMOVE: {
      if (!g_browser || !g_browser->GetHost()) return 0;
      TRACKMOUSEEVENT tme{};
      tme.cbSize = sizeof(tme);
      tme.dwFlags = TME_LEAVE;
      tme.hwndTrack = hwnd;
      TrackMouseEvent(&tme);
      CefMouseEvent ev = MakeMouseEvent(GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam));
      g_browser->GetHost()->SendMouseMoveEvent(ev, false);
      return 0;
    }

    case WM_MOUSELEAVE: {
      if (g_browser && g_browser->GetHost()) {
        CefMouseEvent ev = MakeMouseEvent(-10000, -10000);
        ev.x = 0;
        ev.y = 0;
        g_browser->GetHost()->SendMouseMoveEvent(ev, true);
      }
      return 0;
    }

    case WM_LBUTTONDOWN:
    case WM_LBUTTONUP:
    case WM_RBUTTONDOWN:
    case WM_RBUTTONUP: {
      if (!g_browser || !g_browser->GetHost()) return 0;
      CefMouseEvent ev = MakeMouseEvent(GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam));
      cef_mouse_button_type_t btn = (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONUP) ? MBT_LEFT : MBT_RIGHT;
      bool up = (msg == WM_LBUTTONUP || msg == WM_RBUTTONUP);
      if (msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN) SetCapture(hwnd);
      if (up) ReleaseCapture();
      g_browser->GetHost()->SendMouseClickEvent(ev, btn, up, 1);
      return 0;
    }

    case WM_MOUSEWHEEL: {
      if (!g_browser || !g_browser->GetHost()) return 0;
      int delta = GET_WHEEL_DELTA_WPARAM(wparam);
      if (GET_KEYSTATE_WPARAM(wparam) & MK_CONTROL) {
        if (delta > 0) g_browser->GetHost()->Zoom(CEF_ZOOM_COMMAND_IN);
        else g_browser->GetHost()->Zoom(CEF_ZOOM_COMMAND_OUT);
        return 0;
      }
      POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
      ScreenToClient(hwnd, &pt);
      CefMouseEvent ev = MakeMouseEvent(pt.x, pt.y);
      g_browser->GetHost()->SendMouseWheelEvent(ev, 0, -delta);
      return 0;
    }

    case WM_KEYDOWN:
    case WM_KEYUP:
    case WM_SYSKEYDOWN:
    case WM_SYSKEYUP: {
      bool is_down = (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN);
      // Browser shortcuts.
      if (is_down && (GetKeyState(VK_CONTROL) & 0x8000)) {
        if (wparam == 'L') {
          ShowToolbar(true);
          return 0;
        }
        if (wparam == 'R') {
          if (g_browser) g_browser->Reload();
          return 0;
        }
        if (wparam == '0') {
          if (g_browser && g_browser->GetHost()) g_browser->GetHost()->Zoom(CEF_ZOOM_COMMAND_RESET);
          return 0;
        }
        if (wparam == VK_OEM_PLUS || wparam == VK_ADD || wparam == '=') {
          if (g_browser && g_browser->GetHost()) g_browser->GetHost()->Zoom(CEF_ZOOM_COMMAND_IN);
          return 0;
        }
        if (wparam == VK_OEM_MINUS || wparam == VK_SUBTRACT) {
          if (g_browser && g_browser->GetHost()) g_browser->GetHost()->Zoom(CEF_ZOOM_COMMAND_OUT);
          return 0;
        }
      }
      if (is_down && wparam == VK_F5) {
        if (g_browser) g_browser->Reload();
        return 0;
      }
      if (is_down && (GetKeyState(VK_MENU) & 0x8000)) {
        if (wparam == VK_LEFT) {
          if (g_browser && g_browser->CanGoBack()) g_browser->GoBack();
          return 0;
        }
        if (wparam == VK_RIGHT) {
          if (g_browser && g_browser->CanGoForward()) g_browser->GoForward();
          return 0;
        }
      }
      if (!g_browser || !g_browser->GetHost()) return 0;
      CefKeyEvent ev{};
      ev.type = is_down ? KEYEVENT_RAWKEYDOWN : KEYEVENT_KEYUP;
      ev.modifiers = CurrentModifiers();
      ev.windows_key_code = (int)wparam;
      ev.native_key_code = (lparam >> 16) & 0xFF;
      ev.is_system_key = (msg == WM_SYSKEYDOWN || msg == WM_SYSKEYUP);
      ev.focus_on_editable_field = 0;
      g_browser->GetHost()->SendKeyEvent(ev);
      return 0;
    }

    case WM_CHAR: {
      if (!g_browser || !g_browser->GetHost()) return 0;
      if (wparam == 0) return 0;
      CefKeyEvent ev{};
      ev.type = KEYEVENT_CHAR;
      ev.modifiers = 0;
      ev.windows_key_code = (int)wparam;
      ev.native_key_code = 0;
      ev.character = (char16_t)wparam;
      ev.unmodified_character = (char16_t)wparam;
      ev.focus_on_editable_field = 0;
      g_browser->GetHost()->SendKeyEvent(ev);
      return 0;
    }

    case WM_COMMAND: {
      int id = LOWORD(wparam);
      if (id == kCmdGo) {
        NavigateFromEdit();
        return 0;
      }
      break;
    }

    case WM_SYSCOMMAND: {
      UINT sc = wparam & 0xFFF0;
      if (sc == SC_CLOSE) {
        // Keep the session alive: the X button parks the window in the tray,
        // while the tray menu's "真正退出" terminates the process.
        HideToTray("sysclose");
        return 0;
      }
      // SC_MINIMIZE/SC_MAXIMIZE/SC_RESTORE are handled natively so the window
      // behaves like a standard Windows window; CEF is never told about it.
      break;
    }

    case WM_CLOSE:
      HideToTray("close");
      return 0;

    case kTrayMsg: {
      UINT ev = LOWORD(lparam);
      if (ev == WM_LBUTTONDBLCLK || ev == WM_LBUTTONUP) {
        ShowFromTray();
      } else if (ev == WM_RBUTTONUP || ev == WM_CONTEXTMENU) {
        HMENU menu = CreatePopupMenu();
        AppendMenuW(menu, MF_STRING, 1, L"显示 Virtual Browser");
        AppendMenuW(menu, MF_STRING, 2, L"隐藏到托盘（保活）");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, 3, L"真正退出（中断会话）");
        POINT pt{};
        GetCursorPos(&pt);
        SetForegroundWindow(hwnd);
        UINT cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_NONOTIFY,
                                  pt.x, pt.y, 0, hwnd, nullptr);
        DestroyMenu(menu);
        PostMessageW(hwnd, WM_NULL, 0, 0);
        if (cmd == 1) ShowFromTray();
        else if (cmd == 2) HideToTray("tray-menu");
        else if (cmd == 3) RequestRealExit();
      }
      return 0;
    }

    case WM_HOTKEY:
      if (wparam == kHotkeyToggle) {
        if (IsWindowVisible(hwnd)) HideToTray("hotkey");
        else ShowFromTray();
      }
      return 0;

    case kCtlMsg: {
      switch (wparam) {
        case CTL_HIDE: HideToTray("ctl-hide"); break;
        case CTL_SHOW: ShowFromTray(); break;
        case CTL_REALQUIT: RequestRealExit(); break;
      }
      return 0;
    }

    case kNavMsg: {
      const wchar_t* url = reinterpret_cast<const wchar_t*>(lparam);
      if (url) Navigate(url);
      return 0;
    }

    case kClickMsg: {
      int x = (int)(lparam & 0xFFFF);
      int y = (int)((lparam >> 16) & 0xFFFF);
      SendVirtualClick(x, y);
      return 0;
    }

    case kStatusMsg: {
      int bits = 0;
      if (IsWindowVisible(hwnd)) bits |= 1;
      if (g_browser) bits |= 2;
      if (g_exiting) bits |= 4;
      return bits;
    }

    case WM_DESTROY:
      RemoveTrayIcon();
      PostQuitMessage(0);
      return 0;
  }
  return DefWindowProcW(hwnd, msg, wparam, lparam);
}

// ---------------------------------------------------------------------------
// CEF handlers

class OsrRenderHandler : public CefRenderHandler {
 public:
  void GetViewRect(CefRefPtr<CefBrowser> browser, CefRect& rect) override {
    rect = CefRect(0, 0, g_virtual_w, g_virtual_h);
  }

  bool GetScreenInfo(CefRefPtr<CefBrowser> browser, CefScreenInfo& info) override {
    // Match the real display's DPI scale: CSS viewport is in DIPs (e.g.
    // 1707x1067 at 150%) and CEF paints a full-resolution DPI-scaled buffer
    // (e.g. 2560x1600), so text is the same physical size as in Chrome.
    info.device_scale_factor = g_dpi_scale;
    info.depth = 32;
    info.depth_per_component = 8;
    info.is_monochrome = false;
    info.rect = CefRect(0, 0, g_virtual_w, g_virtual_h);
    info.available_rect = CefRect(0, 0, g_avail_w, g_avail_h);
    return true;
  }

  bool GetScreenPoint(CefRefPtr<CefBrowser> browser, int viewX, int viewY,
                      int& screenX, int& screenY) override {
    // View coordinates are DIPs; screen coordinates are device pixels.
    screenX = (int)std::lround(viewX * g_dpi_scale);
    screenY = (int)std::lround(viewY * g_dpi_scale);
    return true;
  }

  void OnPaint(CefRefPtr<CefBrowser> browser, PaintElementType type,
               const RectList& dirtyRects, const void* buffer, int width,
               int height) override {
    if (type != PET_VIEW || !buffer || width <= 0 || height <= 0) return;
    // When the host UI is hidden the frame has no consumer. Acknowledge the
    // paint immediately without a 16-64MB copy so the renderer keeps its
    // full 60fps cadence while parked in the tray.
    if (g_hwnd && (!IsWindowVisible(g_hwnd) || IsIconic(g_hwnd))) return;
    size_t bytes = (size_t)width * (size_t)height * 4;
    if (g_frame_w != width || g_frame_h != height || g_frame.size() != bytes) {
      g_frame_w = width;
      g_frame_h = height;
      g_frame.resize(bytes);
    }
    memcpy(g_frame.data(), buffer, bytes);
    if (g_hwnd) InvalidateRect(g_hwnd, nullptr, FALSE);
  }

  void OnPopupShow(CefRefPtr<CefBrowser> browser, bool show) override {}
  void OnPopupSize(CefRefPtr<CefBrowser> browser, const CefRect& rect) override {}

 private:
  IMPLEMENT_REFCOUNTING(OsrRenderHandler);
};

class OsrDisplayHandler : public CefDisplayHandler {
 public:
  void OnTitleChange(CefRefPtr<CefBrowser> browser, const CefString& title) override {
    std::wstring t = title.ToWString();
    SetCurrentTitle(t);
  }

  void OnAddressChange(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame,
                       const CefString& url) override {
    if (frame && frame->IsMain()) {
      SetCurrentUrl(url.ToWString());
    }
  }

  void OnFullscreenModeChange(CefRefPtr<CefBrowser> browser, bool fullscreen) override {
    // Logical fullscreen is native inside Chromium. We deliberately ignore any
    // host-window transition: the OSR viewport is already the virtual screen.
    Log("[fullscreen] native mode changed -> %s (host window unchanged)",
        fullscreen ? "ENTER" : "EXIT");
  }

 private:
  IMPLEMENT_REFCOUNTING(OsrDisplayHandler);
};

class OsrLifeSpanHandler : public CefLifeSpanHandler {
 public:
  void OnAfterCreated(CefRefPtr<CefBrowser> browser) override {
    Log("[cef] OnAfterCreated, viewport=%dx%d", g_virtual_w, g_virtual_h);
    g_browser = browser;
    browser->GetHost()->SetWindowlessFrameRate(60);
    browser->GetHost()->WasHidden(false);
    browser->GetHost()->SetFocus(true);
    StartFramePump();
  }

  bool OnBeforePopup(CefRefPtr<CefBrowser> browser, CefRefPtr<CefFrame> frame,
                     int popup_id, const CefString& target_url,
                     const CefString& target_frame_name,
                     WindowOpenDisposition target_disposition, bool user_gesture,
                     const CefPopupFeatures& popupFeatures, CefWindowInfo& windowInfo,
                     CefRefPtr<CefClient>& client, CefBrowserSettings& settings,
                     CefRefPtr<CefDictionaryValue>& extra_info,
                     bool* no_javascript_access) override {
    if (frame && !target_url.empty()) {
      frame->LoadURL(target_url);
    }
    return true;
  }

  bool DoClose(CefRefPtr<CefBrowser> browser) override {
    Log("[cef] DoClose");
    return false;
  }

  void OnBeforeClose(CefRefPtr<CefBrowser> browser) override {
    Log("[cef] OnBeforeClose");
    if (g_hwnd) KillTimer(g_hwnd, kFrameTimer);
    if (g_browser && g_browser->IsSame(browser)) g_browser = nullptr;
    CefQuitMessageLoop();
  }

 private:
  IMPLEMENT_REFCOUNTING(OsrLifeSpanHandler);
};

class BrowserClient : public CefClient {
 public:
  BrowserClient()
      : render_handler_(new OsrRenderHandler()),
        display_handler_(new OsrDisplayHandler()),
        life_span_handler_(new OsrLifeSpanHandler()) {}

  CefRefPtr<CefRenderHandler> GetRenderHandler() override { return render_handler_; }
  CefRefPtr<CefDisplayHandler> GetDisplayHandler() override { return display_handler_; }
  CefRefPtr<CefLifeSpanHandler> GetLifeSpanHandler() override { return life_span_handler_; }

 private:
  CefRefPtr<OsrRenderHandler> render_handler_;
  CefRefPtr<OsrDisplayHandler> display_handler_;
  CefRefPtr<OsrLifeSpanHandler> life_span_handler_;
  IMPLEMENT_REFCOUNTING(BrowserClient);
};

class BrowserApp : public CefApp {
 public:
  void OnBeforeCommandLineProcessing(const CefString& process_type,
                                     CefRefPtr<CefCommandLine> command_line) override {
    if (!process_type.empty()) return;
    command_line->AppendSwitch("disable-background-timer-throttling");
    command_line->AppendSwitch("disable-renderer-backgrounding");
    command_line->AppendSwitch("disable-backgrounding-occluded-windows");
    command_line->AppendSwitch("disable-ipc-flooding-protection");
    command_line->AppendSwitchWithValue(
        "disable-features",
        "CalculateNativeWinOcclusion,IntensiveWakeUpThrottling,BackForwardCache");
  }

 private:
  IMPLEMENT_REFCOUNTING(BrowserApp);
};

// ---------------------------------------------------------------------------
// Local control channel (used by acceptance tests; disabled unless
// --control-port is passed).

std::string HandleControlLine(const std::string& line) {
  std::string cmd = Trim(line);
  if (cmd.empty()) return "ERR empty\n";
  if (cmd == "HIDE") {
    SendMessageW(g_hwnd, kCtlMsg, CTL_HIDE, 0);
    return "OK\n";
  }
  if (cmd == "SHOW") {
    SendMessageW(g_hwnd, kCtlMsg, CTL_SHOW, 0);
    return "OK\n";
  }
  if (cmd == "MINIMIZE" || cmd == "CLOSE") {
    std::string reason = "ctl-" + cmd;
    SendMessageW(g_hwnd, kCtlMsg, CTL_HIDE, 0);
    Log("[ctl] %s -> fake hide-to-tray", cmd.c_str());
    return "OK\n";
  }
  if (cmd == "REALQUIT") {
    SendMessageW(g_hwnd, kCtlMsg, CTL_REALQUIT, 0);
    return "OK\n";
  }
  if (cmd.rfind("NAV ", 0) == 0) {
    std::wstring url = WidenAscii(Trim(cmd.substr(4)));
    SendMessageW(g_hwnd, kNavMsg, 0, (LPARAM)url.c_str());
    return "OK\n";
  }
  if (cmd.rfind("CLICK ", 0) == 0) {
    int x = 0, y = 0;
    if (sscanf_s(cmd.c_str() + 6, "%d %d", &x, &y) == 2) {
      LPARAM packed = (LPARAM)((x & 0xFFFF) | ((y & 0xFFFF) << 16));
      SendMessageW(g_hwnd, kClickMsg, 0, packed);
      return "OK\n";
    }
    return "ERR click\n";
  }
  if (cmd == "STATUS") {
    int bits = (int)SendMessageW(g_hwnd, kStatusMsg, 0, 0);
    std::wstring url = GetCurrentUrl();
    std::string url_a(url.begin(), url.end());
    char buf[2048];
    snprintf(buf, sizeof(buf), "OK visible=%d browser=%d exiting=%d url=%s\n",
             (bits & 1) ? 1 : 0, (bits & 2) ? 1 : 0, (bits & 4) ? 1 : 0,
             url_a.c_str());
    return buf;
  }
  return "ERR unknown\n";
}

void ControlServerMain(int port) {
  WSADATA wsa{};
  if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
    Log("[ctl] WSAStartup failed");
    return;
  }
  SOCKET ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (ls == INVALID_SOCKET) {
    Log("[ctl] socket failed");
    return;
  }
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons((u_short)port);
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (bind(ls, (sockaddr*)&addr, sizeof(addr)) != 0) {
    Log("[ctl] bind failed on %d", port);
    closesocket(ls);
    return;
  }
  if (listen(ls, 8) != 0) {
    Log("[ctl] listen failed");
    closesocket(ls);
    return;
  }
  Log("[ctl] listening on 127.0.0.1:%d", port);
  while (true) {
    SOCKET c = accept(ls, nullptr, nullptr);
    if (c == INVALID_SOCKET) break;
    std::string acc;
    char buf[1024];
    while (acc.find('\n') == std::string::npos) {
      int n = recv(c, buf, sizeof(buf), 0);
      if (n <= 0) break;
      acc.append(buf, n);
      if (acc.size() > 8192) break;
    }
    std::string resp = HandleControlLine(acc);
    send(c, resp.c_str(), (int)resp.size(), 0);
    closesocket(c);
  }
  closesocket(ls);
  WSACleanup();
}

// ---------------------------------------------------------------------------
// Startup

std::wstring GetArgumentValue(const std::wstring& arg, const std::wstring& prefix) {
  if (arg.rfind(prefix, 0) == 0) return arg.substr(prefix.size());
  return L"";
}

}  // namespace

int APIENTRY wWinMain(HINSTANCE hInstance, HINSTANCE, LPWSTR, int) {
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

  std::wstring exe_dir = ExeDir();

  // CEF subprocesses must exit inside CefExecuteProcess. Do this before
  // opening the browser-process log so child processes cannot truncate it.
  CefMainArgs main_args(hInstance);
  int sub_exit = CefExecuteProcess(main_args, nullptr, nullptr);
  if (sub_exit >= 0) return sub_exit;

  {
    std::wstring log_path = exe_dir + L"\\virtual_browser.log";
    g_log_file.open(log_path, std::ios::out | std::ios::trunc);
  }

  int argc = 0;
  LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
  std::wstring start_url;
  int control_port = 0;
  for (int i = 1; i < argc; ++i) {
    std::wstring a = argv[i];
    std::wstring v;
    if ((v = GetArgumentValue(a, L"--control-port=")) != L"") {
      control_port = _wtoi(v.c_str());
    } else if ((v = GetArgumentValue(a, L"--url=")) != L"") {
      start_url = v;
    } else if (!a.empty() && a[0] != L'-') {
      start_url = a;
    }
  }
  if (argv) LocalFree(argv);

  wchar_t profile_env[MAX_PATH] = {};
  DWORD profile_len = GetEnvironmentVariableW(L"VB_USER_DATA", profile_env, MAX_PATH);
  bool custom_profile = (profile_len > 0 && profile_len < MAX_PATH);
  if (!custom_profile) {
    HWND existing = FindWindowW(kWndClass, nullptr);
    if (existing) {
      MessageBoxW(nullptr,
                  L"检测到已有一个 Virtual Browser 正在运行（可能收在托盘里）。\n"
                  L"请先右键托盘图标选择“真正退出”，再启动新版程序。",
                  L"Virtual Browser", MB_OK | MB_ICONINFORMATION);
      return 0;
    }
  }

  // Virtual screen is described in CSS/DIP pixels matching the display's DPI
  // scale (e.g. 1707x1067 at 150% on a 2560x1600 panel) so fonts and layout
  // have normal physical size. CEF paints at device_scale_factor resolution.
  int phys_w = GetSystemMetrics(SM_CXSCREEN);
  int phys_h = GetSystemMetrics(SM_CYSCREEN);
  if (phys_w < 800 || phys_h < 600) {
    phys_w = 1920;
    phys_h = 1080;
  }
  UINT sys_dpi = 96;
  HMODULE user32_mod = GetModuleHandleW(L"user32.dll");
  if (user32_mod) {
    typedef UINT(WINAPI * GetDpiForSystemFn)();
    auto get_dpi = (GetDpiForSystemFn)GetProcAddress(user32_mod, "GetDpiForSystem");
    if (get_dpi) sys_dpi = get_dpi();
  }
  g_dpi_scale = std::clamp((float)sys_dpi / 96.0f, 1.0f, 3.0f);
  g_virtual_w = std::max(1, (int)std::lround((double)phys_w / g_dpi_scale));
  g_virtual_h = std::max(1, (int)std::lround((double)phys_h / g_dpi_scale));
  SystemParametersInfoW(SPI_GETWORKAREA, 0, &g_work_area, 0);
  if (g_work_area.right <= g_work_area.left || g_work_area.bottom <= g_work_area.top) {
    g_work_area = {0, 0, phys_w, phys_h - 48};
  }
  g_avail_w = std::max(1, (int)std::lround((double)(g_work_area.right - g_work_area.left) / g_dpi_scale));
  g_avail_h = std::max(1, (int)std::lround((double)(g_work_area.bottom - g_work_area.top) / g_dpi_scale));
  Log("[startup] physical %dx%d dpi=%.2f -> css viewport %dx%d avail %dx%d; work area %ld,%ld-%ld,%ld; control_port=%d",
      phys_w, phys_h, g_dpi_scale, g_virtual_w, g_virtual_h, g_avail_w, g_avail_h,
      g_work_area.left, g_work_area.top, g_work_area.right, g_work_area.bottom, control_port);

  CefSettings settings;
  settings.no_sandbox = true;
  settings.windowless_rendering_enabled = true;
  settings.multi_threaded_message_loop = false;
  settings.log_severity = LOGSEVERITY_WARNING;
  wchar_t self_path[MAX_PATH] = {};
  GetModuleFileNameW(nullptr, self_path, MAX_PATH);
  CefString(&settings.browser_subprocess_path) = self_path;
  CefString(&settings.log_file) = exe_dir + L"\\cef_debug.log";
  std::wstring cache_path = custom_profile ? std::wstring(profile_env)
                                           : exe_dir + L"\\userdata";
  CefString(&settings.cache_path) = cache_path;
  CefString(&settings.locales_dir_path) = exe_dir + L"\\locales";
  CefString(&settings.resources_dir_path) = exe_dir;

  g_app = new BrowserApp();
  if (!CefInitialize(main_args, settings, g_app.get(), nullptr)) {
    Log("[startup] CefInitialize FAILED code=%d", CefGetExitCode());
    return 1;
  }
  Log("[startup] CEF initialized");

  WNDCLASSEXW wc{};
  wc.cbSize = sizeof(wc);
  wc.lpfnWndProc = WndProc;
  wc.hInstance = hInstance;
  wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
  wc.hIconSm = wc.hIcon;
  wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
  wc.lpszClassName = kWndClass;
  RegisterClassExW(&wc);

  int ww = g_work_area.right - g_work_area.left;
  int wh = g_work_area.bottom - g_work_area.top;
  // Standard overlapped window with native title bar and min/max/close
  // buttons. Its outer rect fits the desktop work area so the taskbar stays
  // visible; the page viewport remains the full virtual screen.
  g_hwnd = CreateWindowExW(WS_EX_APPWINDOW, kWndClass, L"Virtual Browser",
                           WS_OVERLAPPEDWINDOW | WS_VISIBLE, g_work_area.left,
                           g_work_area.top, ww, wh, nullptr, nullptr, hInstance, nullptr);
  if (!g_hwnd) {
    Log("[startup] CreateWindow FAILED");
    CefShutdown();
    return 2;
  }
  // Ensure the outer frame (including title bar and borders) fits exactly in
  // the work area instead of overflowing past the taskbar.
  SetWindowPos(g_hwnd, nullptr, g_work_area.left, g_work_area.top, ww, wh,
               SWP_NOZORDER | SWP_NOACTIVATE);
  BOOL dark_title = TRUE;
  DwmSetWindowAttribute(g_hwnd, 20 /*DWMWA_USE_IMMERSIVE_DARK_MODE*/,
                        &dark_title, sizeof(dark_title));
  RECT init_client{};
  GetClientRect(g_hwnd, &init_client);
  CreateToolbar(g_hwnd);
  LayoutToolbar(init_client.right - init_client.left);
  AddTrayIcon(g_hwnd);
  RegisterHotKey(g_hwnd, kHotkeyToggle, MOD_CONTROL | MOD_ALT, 'B');

  // First frame will be scaled into the work-area window. Page viewport stays virtual.
  CefWindowInfo window_info;
  window_info.SetAsWindowless(g_hwnd);
  window_info.external_begin_frame_enabled = 1;
  window_info.shared_texture_enabled = 0;
  window_info.bounds = {0, 0, g_virtual_w, g_virtual_h};

  CefBrowserSettings browser_settings;
  browser_settings.windowless_frame_rate = 60;
  browser_settings.background_color = 0xFFFFFFFF;

  std::wstring url = start_url.empty() ? L"https://www.bing.com/" : NormalizeUrl(start_url);
  SetCurrentUrl(url);
  g_client = new BrowserClient();
  CefString cef_url;
  cef_url.FromWString(url);
  if (!CefBrowserHost::CreateBrowser(window_info, g_client.get(), cef_url,
                                     browser_settings, nullptr, nullptr)) {
    Log("[startup] CreateBrowser FAILED");
    RemoveTrayIcon();
    CefShutdown();
    return 3;
  }
  Log("[startup] CreateBrowser requested for %ls", url.c_str());

  ShowToolbar(false);

  if (control_port > 0) {
    std::thread(ControlServerMain, control_port).detach();
  }

  // Default Windows timer resolution (~15.6ms, often coalesced to ~25ms)
  // would throttle the OSR frame pump to ~40Hz. 1ms resolution keeps the
  // 16ms frame timer at a stable 60Hz for requestAnimationFrame.
  timeBeginPeriod(1);
  CefRunMessageLoop();
  StopFramePump();
  timeEndPeriod(1);
  Log("[shutdown] CEF loop exited");
  RemoveTrayIcon();
  UnregisterHotKey(g_hwnd, kHotkeyToggle);
  if (g_hwnd && IsWindow(g_hwnd)) DestroyWindow(g_hwnd);
  g_hwnd = nullptr;
  g_browser = nullptr;
  g_client = nullptr;
  g_app = nullptr;
  CefShutdown();
  if (g_log_file.is_open()) g_log_file.close();
  return 0;
}