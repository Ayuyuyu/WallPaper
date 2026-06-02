#pragma once
// D3D9Display.h - Direct3D 9 渲染器 + 桌面窗口管理
//
// 负责：
// 1. 查找/创建桌面背景窗口（WorkerW 或 Progman 子窗口）
// 2. D3D9 设备管理和纹理渲染
// 3. 视频帧 BGRA -> GPU 纹理传输

#include <cstdint>

#include <d3d9.h>
#include <windows.h>

class D3D9Display {
public:
  D3D9Display(HWND hwnd, UINT32 video_width, UINT32 video_height);
  ~D3D9Display();

  // 渲染一帧 BGRA 数据到窗口，返回是否成功
  bool render(const uint8_t* bgra_data, UINT32 stride);

  // 查找桌面背景窗口句柄（根据系统架构自动选择方案）
  // - Raised Desktop (Win11 24H2+): WS_EX_LAYERED 子窗口嵌入 Progman
  // - 标准桌面: 子窗口嵌入 WorkerW
  static HWND getDesktopHwnd();

  // 恢复桌面状态（重置时调用）
  static void cleanupDesktop();

private:
  bool initDevice(HWND hwnd);
  void releaseDevice();
  bool resetDevice();

  HWND hwnd_;                // 渲染目标窗口
  UINT32 video_w_, video_h_; // 视频分辨率
  int screen_w_, screen_h_;  // 屏幕分辨率（用于缩放计算）

  // D3D9 资源
  IDirect3D9* d3d_ = nullptr;
  IDirect3DDevice9* device_ = nullptr;
  IDirect3DTexture9* texture_ = nullptr;
  UINT32 tex_w_, tex_h_; // 纹理尺寸
  int frame_count_ = 0;
};
