#pragma once
// D2DPlayer.h - 视频解码器 + 播放器
//
// 基于 Media Foundation 的视频解码器，支持：
// - H.264/H.265 硬件加速解码
// - NV12/YV12/RGB32/BGRA 等格式自动转换
// - 时长检测 + 自动循环
// - 精确帧率控制（微秒级）

#include <atomic>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <windows.h>

#include <gdiplus.h>

class D3D9Display;

#ifdef _DEBUG
#define DBG_LOG(fmt, ...)                                                                          \
  do {                                                                                             \
    FILE* _f = fopen("wallpaper_debug.log", "a");                                                  \
    if (_f) {                                                                                      \
      fprintf(_f, "[WallPaper] " fmt "\n", ##__VA_ARGS__);                                         \
      fclose(_f);                                                                                  \
    }                                                                                              \
  } while (0)
#else
#define DBG_LOG(fmt, ...) ((void)0)
#endif

class D2DPlayer {
public:
  explicit D2DPlayer(const std::wstring& file_path);
  ~D2DPlayer();

  // 启动播放循环（阻塞直到 quit_ 被设置）
  void play(HWND render_hwnd);

  // 停止播放
  void setQuit();

  // Seek 到视频开头（用于循环或重复播放同一视频）
  void loopToStart();

  // 视频信息
  int width() const { return width_; }
  int height() const { return height_; }

  // 关闭渲染窗口（主线程调用，join 后安全 DestroyWindow）
  void close();

private:
  // 一帧解码数据
  struct FrameData {
    const uint8_t* data = nullptr;
    UINT32 stride = 0;
    LONGLONG timestamp = -1; // PTS（100ns 单位，-1 表示无）
    bool valid = false;
    bool eof = false;
  };

  bool openSource(const std::wstring& filePath);
  void configureOutput();
  FrameData readFrameData();
  void releaseFrame();

  // GIF 播放（GDI+ 解码，独立路径）
  static bool isGifFile(const std::wstring& path);
  void playGif(HWND render_hwnd);

  // Media Foundation 资源
  IMFSourceReader* reader_ = nullptr;
  IMFMediaBuffer* cur_buffer_ = nullptr; // 当前锁定的缓冲区
  IMFSample* cur_sample_ = nullptr;      // 当前样本
  LONGLONG prev_timestamp_ = -1;         // 上一帧 PTS（用于动态帧率）

  // 视频参数
  int width_ = 0;
  int height_ = 0;
  LONGLONG avg_time_per_frame_ = 0; // 每帧时长（100ns 单位）
  LONGLONG duration_ = 0;           // 视频总时长（100ns 单位）
  GUID native_subtype_ = GUID_NULL;
  bool need_conversion_ = false; // 是否需要软件格式转换

  std::vector<uint8_t> bgra_buffer_; // 软件转换缓冲区
  std::atomic<bool> quit_{false};    // 停止信号
  HWND render_hwnd_ = nullptr;       // 渲染窗口句柄（主线程负责销毁）
  ULONG_PTR gdiplus_token_ = 0;      // GDI+ 初始化 token
  std::wstring file_path_;           // 源文件路径（GIF 播放用）
};
