// FFPlayerMon.cpp - 桌面视频壁纸应用程序
//
// 功能：将本地视频文件渲染为 Windows 桌面壁纸（在桌面图标下方播放）
// 技术栈：Media Foundation 解码 + Direct3D 9 渲染 + WorkerW/Progman 嵌入

#include "FFPlayerMon.h"

#include <memory>
#include <thread>

#include <commctrl.h>
#include <dwmapi.h>

#include "D2DPlayer.h"
#include "D3D9Display.h"
#include "framework.h"
#include "shellapi.h"
#include "strsafe.h"
#include "ycwin32.h"

// ============================================================
// 全局状态
// ============================================================

static ctwin32::ctDialog g_dialog;
static std::unique_ptr<D2DPlayer> g_player;
static std::wstring g_video_path;
static std::thread g_play_thread;
static HFONT g_ui_font = nullptr;
static HFONT g_btn_font = nullptr;
static HWND g_hover_btn = nullptr;
static HWND g_label_path = nullptr;
static HWND g_label_status = nullptr;
static HWND g_btn_choose = nullptr;
static HANDLE g_mutex = nullptr;

// ============================================================
// 播放线程
// ============================================================

static void startPlayback(std::wstring path) {
  try {
    if (g_player && path == g_video_path) {
      DBG_LOG("Same video, reusing player");
      g_player->loopToStart();
      return;
    }
    g_player.reset();
    g_video_path = path;
    g_player = std::make_unique<D2DPlayer>(path);
    if (g_label_status) {
      SetWindowText(g_label_status, TEXT("Playing..."));
    }
    HWND desktop_hwnd = D3D9Display::getDesktopHwnd();
    if (!desktop_hwnd) {
      DBG_LOG("Failed to get desktop window handle");
      g_player.reset();
      return;
    }
    g_player->play(desktop_hwnd);
    g_player.reset();
    g_video_path.clear();
    if (g_label_status) {
      SetWindowText(g_label_status, TEXT("Ready"));
    }
  } catch (const std::exception& e) {
    DBG_LOG("Playback error: %s", e.what());
    g_player.reset();
    g_video_path.clear();
    if (g_label_status) {
      SetWindowText(g_label_status, TEXT("Error - playback failed"));
    }
  }
}

// ============================================================
// 同步退出/重置（主线程调用：通知线程 → 等待 → 销毁窗口 → 恢复桌面）
// ============================================================

static void syncShutdown() {
  DBG_LOG("syncShutdown: enter");

  if (g_player) {
    g_player->setQuit();
  }

  // 等待线程结束（边等边处理消息，避免"未响应"）
  if (g_play_thread.joinable()) {
    HANDLE hThread = reinterpret_cast<HANDLE>(g_play_thread.native_handle());
    while (MsgWaitForMultipleObjects(
        1, &hThread, FALSE, INFINITE, QS_ALLINPUT) == (WAIT_OBJECT_0 + 1)) {
        MSG msg;
        while (PeekMessage(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                PostQuitMessage(static_cast<int>(msg.wParam));
                break;
            }
            TranslateMessage(&msg);
            DispatchMessage(&msg);
        }
    }
    
    g_play_thread.join();
  }

  if (g_player) {
    g_player->close();
  }
  g_player.reset();

  D3D9Display::cleanupDesktop();

  g_video_path.clear();
  if (g_label_path) {
    SetWindowText(g_label_path, TEXT("No file selected"));
  }
  if (g_label_status) {
    SetWindowText(g_label_status, TEXT("Ready - Select a video to start"));
  }

  DBG_LOG("syncShutdown: done");
}

// ============================================================
// UI 回调
// ============================================================

static int CALLBACK onChooseClick(HWND, DWORD) {
  ctwin32::String file = g_dialog.chooseFile();
  if (file.length() > 0) {
    std::wstring display = file;
    size_t pos = display.find_last_of(L'\\');
    if (pos != std::wstring::npos && display.length() > 30) {
      display.insert(pos + 1, L"\n");
    }
    SetWindowText(g_label_path, display.c_str());
    if (g_play_thread.joinable()) {
      g_play_thread.detach();
    }
    g_play_thread = std::thread(startPlayback, static_cast<std::wstring>(file));
    ::EnableWindow(g_btn_choose, FALSE);
    return 1;
  }
  return 0;
}

static int CALLBACK onResetClick(HWND, DWORD) {
  ::EnableWindow(g_btn_choose, FALSE);
  if (g_label_status) {
    SetWindowText(g_label_status, TEXT("Resetting..."));
  }

  syncShutdown();

  ::EnableWindow(g_btn_choose, TRUE);
  return 0;
}

// ============================================================
// 对话框子类（按钮绘制 + hover + 手型光标）
// ============================================================

static LRESULT CALLBACK dlgSubclass(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam, UINT_PTR,
                                    DWORD_PTR) {
  switch (msg) {

  case WM_DRAWITEM: {
    DRAWITEMSTRUCT* ds = reinterpret_cast<DRAWITEMSTRUCT*>(lParam);
    if (ds->CtlType != ODT_BUTTON) {
      break;
    }

    HDC hdc = ds->hDC;
    RECT rc = ds->rcItem;
    bool pressed = (ds->itemState & ODS_SELECTED);
    bool hovered = (ds->hwndItem == g_hover_btn);
    bool disabled = (ds->itemState & ODS_DISABLED);

    COLORREF bg;
    if (disabled) {
      bg = RGB(60, 58, 140);
    } else if (pressed) {
      bg = RGB(65, 63, 170);
    } else if (hovered) {
      bg = RGB(88, 86, 210);
    } else {
      bg = RGB(80, 78, 200);
    }

    HBRUSH brush = CreateSolidBrush(bg);
    HPEN pen = CreatePen(PS_SOLID, 1, RGB(60, 58, 160));
    SelectObject(hdc, brush);
    SelectObject(hdc, pen);
    RoundRect(hdc, rc.left, rc.top, rc.right, rc.bottom, 6, 6);
    SelectObject(hdc, GetStockObject(NULL_BRUSH));
    SelectObject(hdc, GetStockObject(NULL_PEN));
    DeleteObject(pen);
    DeleteObject(brush);

    TCHAR btn_text[64] = {};
    GetWindowText(ds->hwndItem, btn_text, _countof(btn_text));
    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, disabled ? RGB(120, 120, 130) : RGB(240, 240, 245));
    HFONT old_font = (HFONT)SelectObject(hdc, g_btn_font);
    DrawText(hdc, btn_text, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    SelectObject(hdc, old_font);
    return TRUE;
  }

  case WM_MOUSEMOVE: {
    TRACKMOUSEEVENT tme = {sizeof(tme), TME_LEAVE, hWnd, 0};
    TrackMouseEvent(&tme);

    POINT pt = {LOWORD(lParam), HIWORD(lParam)};
    HWND child = ChildWindowFromPoint(hWnd, pt);

    // 只跟踪按钮，非按钮一律视为无 hover
    TCHAR cls[32] = {};
    if (child) {
      GetClassName(child, cls, _countof(cls));
    }
    bool is_button = (child && _wcsicmp(cls, L"button") == 0);
    HWND new_hover = is_button ? child : nullptr;

    if (new_hover != g_hover_btn) {
      HWND old = g_hover_btn;
      g_hover_btn = new_hover;
      if (old) {
        InvalidateRect(old, NULL, FALSE);
      }
      if (new_hover) {
        InvalidateRect(new_hover, NULL, FALSE);
      }
    }
    break;
  }

  case WM_MOUSELEAVE:
    if (g_hover_btn) {
      HWND old = g_hover_btn;
      g_hover_btn = nullptr;
      InvalidateRect(old, NULL, FALSE);
    }
    break;

  case WM_SETCURSOR: {
    HWND target = reinterpret_cast<HWND>(wParam);
    TCHAR hc[32] = {};
    GetClassName(target, hc, _countof(hc));
    if (_wcsicmp(hc, L"button") == 0) {
      SetCursor(LoadCursor(nullptr, IDC_HAND));
      return TRUE;
    }
    break;
  }

  case WM_CTLCOLORBTN: {
    HDC hdc = reinterpret_cast<HDC>(wParam);
    static HBRUSH br = CreateSolidBrush(RGB(80, 78, 200));
    SetBkColor(hdc, RGB(80, 78, 200));
    SetTextColor(hdc, RGB(240, 240, 245));
    return reinterpret_cast<LRESULT>(br);
  }

  case WM_CTLCOLOREDIT: {
    HDC hdc = reinterpret_cast<HDC>(wParam);
    static HBRUSH br = CreateSolidBrush(RGB(45, 46, 55));
    SetBkColor(hdc, RGB(45, 46, 55));
    SetTextColor(hdc, RGB(230, 230, 240));
    return reinterpret_cast<LRESULT>(br);
  }

  case WM_CTLCOLORSTATIC: {
    HDC hdc = reinterpret_cast<HDC>(wParam);
    HWND ctrl = reinterpret_cast<HWND>(lParam);
    SetBkMode(hdc, TRANSPARENT);
    if (ctrl == g_label_path) {
      SetTextColor(hdc, RGB(160, 160, 170));
    }
    break;
  }

  case WM_CLOSE:
    break;

  case WM_NCDESTROY:
    RemoveWindowSubclass(hWnd, dlgSubclass, 1);
    break;
  }
  return DefSubclassProc(hWnd, msg, wParam, lParam);
}

// ============================================================
// 主窗口
// ============================================================

static void setDialogFont(HWND parent, HFONT font) {
  EnumChildWindows(
      parent,
      [](HWND child, LPARAM lp) -> BOOL {
        SendMessage(child, WM_SETFONT, (WPARAM)lp, TRUE);
        return TRUE;
      },
      (LPARAM)font);
}

static void initMainDialog(HINSTANCE hInstance) {
  const int W = 420, H = 230;
  g_dialog.createMainDialog(W, H);

  g_ui_font =
      CreateFontW(-13, 0, 0, 0, FW_NORMAL, 0, 0, 0, 0, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
  g_btn_font =
      CreateFontW(-13, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, 0, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");

  // DWM 深色标题栏
  HWND dlg = g_dialog.hMainDlg;
  BOOL use_dark = TRUE;
  HMODULE dwm = GetModuleHandleW(L"dwmapi.dll");
  if (dwm) {
    typedef HRESULT(WINAPI * DwmSetAttr)(HWND, DWORD, LPCVOID, DWORD);
    auto p = reinterpret_cast<DwmSetAttr>(GetProcAddress(dwm, "DwmSetWindowAttribute"));
    if (p) {
      p(dlg, 20, &use_dark, sizeof(use_dark));
    }
    typedef BOOL(WINAPI * DwmExtend)(HWND, const MARGINS*);
    auto p2 = reinterpret_cast<DwmExtend>(GetProcAddress(dwm, "DwmExtendFrameIntoClientArea"));
    if (p2) {
      MARGINS m = {1, 1, 1, 1};
      p2(dlg, &m);
    }
  }

  const COLORREF BG_BASE = RGB(32, 33, 40);
  const COLORREF BG_FOOTER = RGB(24, 25, 30);
  const COLORREF TEXT_WHITE = RGB(230, 230, 240);
  const COLORREF TEXT_DIM = RGB(110, 112, 125);

  g_dialog.setbgcolor(BG_BASE);
  RECT footer_rt = {0, 148, W, H};
  g_dialog.setForecolor(BG_FOOTER, footer_rt);

  g_dialog.setFontColor(TEXT_WHITE);
  g_dialog.createText(TEXT("FFPLAYERMON"), 20, 12, 300, 32, 28);

  g_dialog.setFontColor(TEXT_DIM);
  g_dialog.createText(TEXT("Desktop Video Wallpaper"), 20, 40, 200, 16, 0);

  // 文件路径（两行，小字体）
  g_dialog.setFontColor(TEXT_WHITE);
  g_dialog.createText(TEXT("No file selected"), 20, 74, 288, 40, 0, TEXT("label_path"));
  g_label_path = g_dialog.getWnd(TEXT("label_path"));

  g_dialog.createPart(TEXT("button"), TEXT("Browse..."), BS_OWNERDRAW | WS_TABSTOP, W - 110, 76, 90,
                      26, TEXT("button_choose"), onChooseClick);
  g_btn_choose = g_dialog.getWnd(TEXT("button_choose"));

  // 状态文字
  g_dialog.setFontColor(TEXT_DIM);
  g_dialog.createText(TEXT("Ready - Select a video to start"), 20, 120, 420, 18, 0,
                      TEXT("label_status"));
  g_label_status = g_dialog.getWnd(TEXT("label_status"));

  g_dialog.createPart(TEXT("button"), TEXT("Reset"), BS_OWNERDRAW | WS_TABSTOP, W - 110, 154, 90,
                      28, TEXT("button_reset"), onResetClick);

  SetWindowSubclass(dlg, dlgSubclass, 1, 0);
  setDialogFont(dlg, g_ui_font);

  // 覆盖特定控件字体（必须在 setDialogFont 之后）
  HFONT title_font =
      CreateFontW(-20, 0, 0, 0, FW_BOLD, 0, 0, 0, 0, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
  HFONT path_font =
      CreateFontW(-10, 0, 0, 0, FW_NORMAL, 0, 0, 0, 0, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
  HWND title_hwnd = GetDlgItem(dlg, 100);
  if (title_hwnd) {
    SendMessage(title_hwnd, WM_SETFONT, (WPARAM)title_font, TRUE);
  }
  if (g_label_path) {
    SendMessage(g_label_path, WM_SETFONT, (WPARAM)path_font, TRUE);
  }

  NOTIFYICONDATA nid = {};
  nid.cbSize = sizeof(nid);
  nid.hWnd = dlg;
  nid.uID = IDI_SMALL;
  nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
  nid.uCallbackMessage = WM_ICON_MSG;
  LoadIconMetric(hInstance, MAKEINTRESOURCE(IDI_SMALL), LIM_SMALL, &nid.hIcon);
  Shell_NotifyIcon(NIM_ADD, &nid);

  g_dialog.showMainDialog();
}

// ============================================================
// 入口点
// ============================================================

static void activateExistingWindow() {
  HWND existing = FindWindow(TEXT("ycWizard"), TEXT("WallPaper"));
  if (existing) {
    ShowWindow(existing, SW_RESTORE);
    SetForegroundWindow(existing);
  }
}

int APIENTRY wWinMain(_In_ HINSTANCE hInstance, _In_opt_ HINSTANCE, _In_ LPWSTR lpCmdLine,
                      _In_ int) {
  g_mutex = CreateMutex(nullptr, TRUE, TEXT("FFPlayerMon_SingleInstance"));
  if (GetLastError() == ERROR_ALREADY_EXISTS) {
    activateExistingWindow();
    return 0;
  }

  if (lpCmdLine && wcslen(lpCmdLine) > 0) {
    std::wstring path = lpCmdLine;
    if (path.front() == L'"' && path.back() == L'"') {
      path = path.substr(1, path.size() - 2);
    }
    startPlayback(path);
    return 0;
  }

  initMainDialog(hInstance);

  if (g_mutex) {
    ReleaseMutex(g_mutex);
    CloseHandle(g_mutex);
  }
  return 1;
}
