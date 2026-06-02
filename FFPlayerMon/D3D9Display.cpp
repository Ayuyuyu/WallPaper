// D3D9Display.cpp - Direct3D 9 渲染器 + 桌面窗口管理
//
// - Windows 11 24H2 使用 "Raised Desktop" 架构
// - Progman 有 WS_EX_NOREDIRECTIONBITMAP 标志
// - 需要创建 WS_EX_LAYERED 子窗口嵌入 Progman，用 SetLayeredWindowAttributes(bAlpha=255)
// - D3D 通过 Present() 渲染到该窗口，DWM 负责合成

#include "D3D9Display.h"

#include "D2DPlayer.h" // for DBG_LOG macro

#pragma comment(lib, "d3d9.lib")

// D3D 顶点格式：位置 + 纹理坐标
struct Vertex {
  float x, y, z, rhw; // 屏幕坐标（已变换）
  float u, v;         // 纹理坐标
};
#define D3DFVF_VERTEX (D3DFVF_XYZRHW | D3DFVF_TEX1)

// ============================================================
// 构造 / 析构
// ============================================================

D3D9Display::D3D9Display(HWND hwnd, UINT32 video_width, UINT32 video_height)
    : hwnd_(hwnd), video_w_(video_width), video_h_(video_height), screen_w_(0), screen_h_(0),
      tex_w_(video_width), tex_h_(video_height) {
  DBG_LOG("D3D9Display ctor: hwnd=%p, %ux%u", hwnd, video_width, video_height);
  screen_w_ = GetSystemMetrics(SM_CXSCREEN);
  screen_h_ = GetSystemMetrics(SM_CYSCREEN);
  initDevice(hwnd);
}

D3D9Display::~D3D9Display() {
  DBG_LOG("D3D9Display dtor, hwnd=%p", hwnd_);
  releaseDevice();
  // 不在此处 DestroyWindow：窗口由 D2DPlayer 存储句柄，主线程负责销毁
}

// ============================================================
// D3D9 设备管理
// ============================================================

bool D3D9Display::initDevice(HWND hwnd) {
  d3d_ = Direct3DCreate9(D3D_SDK_VERSION);
  if (!d3d_)
    return false;

  // 后缓冲使用屏幕分辨率（顶点坐标直接对应像素）
  D3DPRESENT_PARAMETERS pp = {};
  pp.Windowed = TRUE;
  pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
  pp.hDeviceWindow = hwnd;
  pp.BackBufferFormat = D3DFMT_X8R8G8B8;
  pp.BackBufferWidth = screen_w_;
  pp.BackBufferHeight = screen_h_;
  pp.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE; // 不等待垂直同步

  // 优先硬件顶点处理，失败则回退到软件
  HRESULT hr = d3d_->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, hwnd,
                                  D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, &device_);
  DBG_LOG("CreateDevice(HW): 0x%08X", hr);

  if (FAILED(hr)) {
    hr = d3d_->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, hwnd,
                            D3DCREATE_SOFTWARE_VERTEXPROCESSING, &pp, &device_);
    DBG_LOG("CreateDevice(SW): 0x%08X", hr);
  }
  if (FAILED(hr))
    return false;

  // 创建动态纹理（D3DPOOL_DEFAULT + D3DUSAGE_DYNAMIC = GPU 直写，LockRect 快）
  hr = device_->CreateTexture(tex_w_, tex_h_, 1, D3DUSAGE_DYNAMIC, D3DFMT_X8R8G8B8, D3DPOOL_DEFAULT,
                              &texture_, nullptr);
  DBG_LOG("CreateTexture(%ux%u): 0x%08X", tex_w_, tex_h_, hr);
  return SUCCEEDED(hr);
}

void D3D9Display::releaseDevice() {
  if (texture_) {
    texture_->Release();
    texture_ = nullptr;
  }
  if (device_) {
    device_->Release();
    device_ = nullptr;
  }
  if (d3d_) {
    d3d_->Release();
    d3d_ = nullptr;
  }
}

// 设备丢失后重置（D3DPOOL_DEFAULT 资源需要重建）
bool D3D9Display::resetDevice() {
  if (texture_) {
    texture_->Release();
    texture_ = nullptr;
  }

  D3DPRESENT_PARAMETERS pp = {};
  pp.Windowed = TRUE;
  pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
  pp.hDeviceWindow = hwnd_;
  pp.BackBufferFormat = D3DFMT_X8R8G8B8;
  pp.BackBufferWidth = screen_w_;
  pp.BackBufferHeight = screen_h_;
  pp.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;

  HRESULT hr = device_->Reset(&pp);
  DBG_LOG("Device Reset: 0x%08X", hr);
  if (FAILED(hr))
    return false;

  // 重建纹理
  hr = device_->CreateTexture(tex_w_, tex_h_, 1, D3DUSAGE_DYNAMIC, D3DFMT_X8R8G8B8, D3DPOOL_DEFAULT,
                              &texture_, nullptr);
  return SUCCEEDED(hr);
}

// ============================================================
// 渲染
// ============================================================

bool D3D9Display::render(const uint8_t* bgra_data, UINT32 stride) {
  if (!device_ || !texture_)
    return false;

  // 锁定纹理，写入像素数据（D3DLOCK_DISCARD = 丢弃旧内容，避免 GPU 等待）
  D3DLOCKED_RECT lr;
  HRESULT hr = texture_->LockRect(0, &lr, nullptr, D3DLOCK_DISCARD);
  if (FAILED(hr))
    return false;

  const uint8_t* src = bgra_data;
  uint8_t* dst = static_cast<uint8_t*>(lr.pBits);
  UINT32 row_bytes = video_w_ * 4;
  for (UINT32 y = 0; y < video_h_; y++) {
    memcpy(dst, src, row_bytes);
    src += stride;
    dst += lr.Pitch;
  }
  texture_->UnlockRect(0);

  // 铺满屏幕（max 缩放，超出部分居中裁剪）
  float scale_x = static_cast<float>(screen_w_) / video_w_;
  float scale_y = static_cast<float>(screen_h_) / video_h_;
  float scale = (scale_x > scale_y) ? scale_x : scale_y;

  // 计算裁剪区域（超出屏幕的视频部分被裁掉）
  float crop_w = screen_w_ / scale;
  float crop_h = screen_h_ / scale;
  float uv_start_x = (video_w_ - crop_w) / 2.0f / video_w_;
  float uv_start_y = (video_h_ - crop_h) / 2.0f / video_h_;
  float uv_end_x = 1.0f - uv_start_x;
  float uv_end_y = 1.0f - uv_start_y;

  // 全屏矩形，UV 只取视频中间部分
  Vertex verts[4] = {
      {0, 0, 0, 1, uv_start_x, uv_start_y},
      {static_cast<float>(screen_w_), 0, 0, 1, uv_end_x, uv_start_y},
      {0, static_cast<float>(screen_h_), 0, 1, uv_start_x, uv_end_y},
      {static_cast<float>(screen_w_), static_cast<float>(screen_h_), 0, 1, uv_end_x, uv_end_y},
  };

  // 清屏 -> 绑定纹理 -> 绘制 -> 提交
  device_->Clear(0, nullptr, D3DCLEAR_TARGET, D3DCOLOR_XRGB(0, 0, 0), 1.0f, 0);

  hr = device_->BeginScene();
  if (SUCCEEDED(hr)) {
    device_->SetTexture(0, texture_);
    device_->SetFVF(D3DFVF_VERTEX);
    device_->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, verts, sizeof(Vertex));
    device_->EndScene();
  }

  hr = device_->Present(nullptr, nullptr, hwnd_, nullptr);
  frame_count_++;

  // 设备丢失恢复
  if (hr == D3DERR_DEVICELOST) {
    DBG_LOG("D3DERR_DEVICELOST");
    if (device_->TestCooperativeLevel() == D3DERR_DEVICENOTRESET) {
      if (resetDevice())
        return true;
    }
    return false;
  }

  return SUCCEEDED(hr);
}

// ============================================================
// 桌面窗口管理（参考 Lively Wallpaper 实现）
// ============================================================

// 查找 WorkerW 窗口（通过 EnumWindows 枚举顶级窗口）
static BOOL CALLBACK enumFindWorkerW(HWND top_handle, LPARAM lParam) {
  HWND shell_view = FindWindowEx(top_handle, nullptr, TEXT("SHELLDLL_DefView"), nullptr);
  if (shell_view) {
    // top_handle 包含 SHELLDLL_DefView，它后面的 WorkerW 就是目标
    HWND* result = reinterpret_cast<HWND*>(lParam);
    *result = FindWindowEx(nullptr, top_handle, TEXT("WorkerW"), nullptr);
    return FALSE; // 找到了，停止枚举
  }
  return TRUE;
}

HWND D3D9Display::getDesktopHwnd() {
  HWND progman = FindWindow(TEXT("Progman"), nullptr);
  if (!progman)
    return nullptr;

  int screen_w = GetSystemMetrics(SM_CXSCREEN);
  int screen_h = GetSystemMetrics(SM_CYSCREEN);

  // 检测 "Raised Desktop" 架构（Win11 24H2+，HDR 桌面）
  LONG progman_ex = GetWindowLong(progman, GWL_EXSTYLE);
  bool is_raised = (progman_ex & WS_EX_NOREDIRECTIONBITMAP) != 0;
  DBG_LOG("Progman exStyle=0x%08X, raised=%d", progman_ex, is_raised ? 1 : 0);

  // 发送未公开消息 0x052C，触发 Explorer 创建 WorkerW 窗口
  DWORD_PTR result = 0;
  SendMessageTimeout(progman, 0x052C, 0, 0, SMTO_NORMAL, 1000, &result);

  // 使用进程 ID 生成唯一窗口类名（避免重复注册冲突）
  TCHAR cls_name[64];
  wsprintf(cls_name, TEXT("FFPW_%lu"), GetCurrentProcessId());

  WNDCLASSEX wc = {};
  wc.cbSize = sizeof(WNDCLASSEX);
  wc.lpfnWndProc = DefWindowProc;
  wc.hInstance = GetModuleHandle(NULL);
  wc.lpszClassName = cls_name;
  RegisterClassEx(&wc);

  HWND hwnd = nullptr;

  if (is_raised) {
    // ---- Raised Desktop 方案 ----
    // 微软文档："创建 WS_EX_LAYERED 子窗口嵌入 Progman，
    // 位于 SHELLDLL_DefView 下方、WorkerW 上方"
    // SetLayeredWindowAttributes(bAlpha=255) 让 DWM 正确合成 D3D 输出

    HWND shell_view = FindWindowEx(progman, nullptr, TEXT("SHELLDLL_DefView"), nullptr);

    // 先创建 popup，再 SetParent 到 Progman（避免 CreateWindowEx 直接创建子窗口报错）
    hwnd = CreateWindowEx(WS_EX_LAYERED | WS_EX_TOOLWINDOW, cls_name, TEXT(""), WS_POPUP, 0, 0,
                          screen_w, screen_h, nullptr, nullptr, GetModuleHandle(NULL), nullptr);
    if (!hwnd)
      return nullptr;

    SetParent(hwnd, progman);

    // 转换为 WS_CHILD（保留 WS_EX_LAYERED）
    LONG style = GetWindowLong(hwnd, GWL_STYLE);
    style = (style & ~WS_POPUP) | WS_CHILD | WS_VISIBLE;
    SetWindowLong(hwnd, GWL_STYLE, style);

    // 设置全不透明（D3D blt 所需，DWM 合成关键）
    SetLayeredWindowAttributes(hwnd, 0, 255, LWA_ALPHA);

    // 定位到 SHELLDLL_DefView 下方
    if (shell_view) {
      SetWindowPos(hwnd, shell_view, 0, 0, screen_w, screen_h, SWP_NOACTIVATE | SWP_FRAMECHANGED);
    }

    // 确保 WorkerW 在最底层
    HWND child = GetWindow(progman, GW_CHILD);
    while (child) {
      TCHAR cls[64] = {};
      GetClassName(child, cls, _countof(cls));
      if (_wcsicmp(cls, L"WorkerW") == 0) {
        SetWindowPos(child, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOACTIVATE | SWP_NOMOVE | SWP_NOSIZE);
        break;
      }
      child = GetWindow(child, GW_HWNDNEXT);
    }

  } else {
    // ---- 标准桌面方案 ----
    // WorkerW 作为父窗口，直接创建子窗口
    HWND worker_wnd = nullptr;
    EnumWindows(enumFindWorkerW, reinterpret_cast<LPARAM>(&worker_wnd));
    if (!worker_wnd)
      return nullptr;

    hwnd = CreateWindowEx(0, cls_name, TEXT(""), WS_CHILD | WS_VISIBLE, 0, 0, screen_w, screen_h,
                          worker_wnd, nullptr, GetModuleHandle(NULL), nullptr);
    if (!hwnd)
      return nullptr;
  }

  ShowWindow(hwnd, SW_SHOW);
  return hwnd;
}

void D3D9Display::cleanupDesktop() {
  HWND progman = FindWindow(TEXT("Progman"), nullptr);
  if (!progman)
    return;

  // 将 SHELLDLL_DefView 恢复到顶层
  HWND shell_view = FindWindowEx(progman, nullptr, TEXT("SHELLDLL_DefView"), nullptr);
  if (shell_view) {
    SetWindowPos(shell_view, HWND_TOP, 0, 0, 0, 0, SWP_NOACTIVATE | SWP_NOMOVE | SWP_NOSIZE);
  }
  DBG_LOG("cleanupDesktop done");
}
