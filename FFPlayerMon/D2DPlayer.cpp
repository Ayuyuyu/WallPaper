// D2DPlayer.cpp - 视频解码器 + 播放器
//
// 工作流程：
// 1. MFStartup 初始化 Media Foundation
// 2. MFCreateSourceReaderFromURL 打开视频文件
// 3. 协商输出格式（优先 BGRA，回退 RGB32，最后软件转换 NV12/YV12）
// 4. play() 循环：ReadSample -> 格式转换 -> D3D9Display::render -> 帧率控制
// 5. 循环检测：基于视频时长 + 连续失败 fallback

#include "D2DPlayer.h"

#include <chrono>
#include <cwctype>
#include <stdexcept>
#include <thread>

#include <shlwapi.h>

#include "D3D9Display.h"

#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "winmm.lib") // timeBeginPeriod
#pragma comment(lib, "gdiplus.lib")

// ============================================================
// 像素格式转换（NV12/YV12 -> BGRA，BT.601 标准）
// ============================================================

static void convertNv12ToBgra(const uint8_t* nv12, uint8_t* bgra, int w, int h) {
  int y_size = w * h;
  for (int j = 0; j < h; j++) {
    for (int i = 0; i < w; i++) {
      int y = nv12[j * w + i];
      int u = nv12[y_size + (j / 2) * w + (i & ~1)];
      int v = nv12[y_size + (j / 2) * w + (i & ~1) + 1];

      int c = y - 16, d = u - 128, e = v - 128;
      int r = (298 * c + 409 * e + 128) >> 8;
      int g = (298 * c - 100 * d - 208 * e + 128) >> 8;
      int b = (298 * c + 516 * d + 128) >> 8;

      if (r < 0)
        r = 0;
      else if (r > 255)
        r = 255;
      if (g < 0)
        g = 0;
      else if (g > 255)
        g = 255;
      if (b < 0)
        b = 0;
      else if (b > 255)
        b = 255;

      int idx = (j * w + i) * 4;
      bgra[idx + 0] = static_cast<uint8_t>(b);
      bgra[idx + 1] = static_cast<uint8_t>(g);
      bgra[idx + 2] = static_cast<uint8_t>(r);
      bgra[idx + 3] = 255;
    }
  }
}

static void convertYv12ToBgra(const uint8_t* yv12, uint8_t* bgra, int w, int h) {
  int y_size = w * h;
  int uv_size = (w / 2) * (h / 2);
  const uint8_t* y_plane = yv12;
  const uint8_t* v_plane = yv12 + y_size;
  const uint8_t* u_plane = yv12 + y_size + uv_size;

  for (int j = 0; j < h; j++) {
    for (int i = 0; i < w; i++) {
      int y = y_plane[j * w + i];
      int u = u_plane[(j / 2) * (w / 2) + (i / 2)];
      int v = v_plane[(j / 2) * (w / 2) + (i / 2)];

      int c = y - 16, d = u - 128, e = v - 128;
      int r = (298 * c + 409 * e + 128) >> 8;
      int g = (298 * c - 100 * d - 208 * e + 128) >> 8;
      int b = (298 * c + 516 * d + 128) >> 8;

      if (r < 0)
        r = 0;
      else if (r > 255)
        r = 255;
      if (g < 0)
        g = 0;
      else if (g > 255)
        g = 255;
      if (b < 0)
        b = 0;
      else if (b > 255)
        b = 255;

      int idx = (j * w + i) * 4;
      bgra[idx + 0] = static_cast<uint8_t>(b);
      bgra[idx + 1] = static_cast<uint8_t>(g);
      bgra[idx + 2] = static_cast<uint8_t>(r);
      bgra[idx + 3] = 255;
    }
  }
}

// ============================================================
// 构造 / 析构
// ============================================================

D2DPlayer::D2DPlayer(const std::wstring& file_path) : file_path_(file_path) {
  HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
  if (FAILED(hr) && hr != RPC_E_CHANGED_MODE) {
    throw std::runtime_error("CoInitializeEx failed");
  }

  if (isGifFile(file_path)) {
    // GIF：用 GDI+ 解码，跳过 Media Foundation
    Gdiplus::GdiplusStartupInput input;
    if (Gdiplus::GdiplusStartup(&gdiplus_token_, &input, nullptr) != Gdiplus::Ok) {
      CoUninitialize();
      throw std::runtime_error("GdiplusStartup failed");
    }
    // 读取 GIF 尺寸
    Gdiplus::Bitmap bmp(file_path.c_str());
    if (bmp.GetLastStatus() != Gdiplus::Ok) {
      Gdiplus::GdiplusShutdown(gdiplus_token_);
      CoUninitialize();
      throw std::runtime_error("Failed to open GIF file");
    }
    width_ = static_cast<int>(bmp.GetWidth());
    height_ = static_cast<int>(bmp.GetHeight());
    DBG_LOG("GIF ready: %dx%d", width_, height_);
    return;
  }

  hr = MFStartup(MF_VERSION);
  if (FAILED(hr)) {
    CoUninitialize();
    throw std::runtime_error("MFStartup failed");
  }

  if (!openSource(file_path)) {
    MFShutdown();
    CoUninitialize();
    throw std::runtime_error("Failed to open video source");
  }

  configureOutput();
  DBG_LOG("Player ready: %dx%d, %.2f fps, duration=%.2fs", width_, height_,
          10000000.0 / avg_time_per_frame_, duration_ / 10000000.0);
}

D2DPlayer::~D2DPlayer() {
  if (gdiplus_token_) {
    // GIF 模式：只清理 GDI+，MF 未初始化
    Gdiplus::GdiplusShutdown(gdiplus_token_);
  } else {
    // 视频模式：清理 MF
    if (reader_) {
      reader_->Release();
      reader_ = nullptr;
    }
    MFShutdown();
  }
  CoUninitialize();
}

// ============================================================
// 视频源初始化
// ============================================================

bool D2DPlayer::openSource(const std::wstring& file_path) {
  // 创建 Source Reader 属性
  IMFAttributes* attrs = nullptr;
  HRESULT hr = MFCreateAttributes(&attrs, 1);
  if (FAILED(hr))
    return false;

  // 启用视频处理（格式转换由 MF 自动处理）
  attrs->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);

  // 从 URL 创建 Source Reader
  hr = MFCreateSourceReaderFromURL(file_path.c_str(), attrs, &reader_);
  attrs->Release();
  if (FAILED(hr))
    return false;

  // 读取视频总时长（用于循环检测）
  PROPVARIANT var;
  PropVariantInit(&var);
  hr = reader_->GetPresentationAttribute(MF_SOURCE_READER_MEDIASOURCE, MF_PD_DURATION, &var);
  if (SUCCEEDED(hr) && var.vt == VT_UI8) {
    duration_ = var.hVal.QuadPart;
    DBG_LOG("Duration: %.2fs", duration_ / 10000000.0);
  }
  PropVariantClear(&var);

  return true;
}

void D2DPlayer::configureOutput() {
  // 读取原生格式信息（分辨率、帧率、编码格式）
  IMFMediaType* native_type = nullptr;
  HRESULT hr = reader_->GetNativeMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &native_type);
  if (SUCCEEDED(hr) && native_type) {
    native_type->GetGUID(MF_MT_SUBTYPE, &native_subtype_);

    UINT32 w = 0, h = 0;
    MFGetAttributeSize(native_type, MF_MT_FRAME_SIZE, &w, &h);
    width_ = static_cast<int>(w);
    height_ = static_cast<int>(h);

    // 计算每帧时长（100ns 单位）
    UINT32 num = 0, den = 0;
    hr = MFGetAttributeRatio(native_type, MF_MT_FRAME_RATE, &num, &den);
    if (SUCCEEDED(hr) && den > 0) {
      avg_time_per_frame_ = static_cast<LONGLONG>(10000000.0 / (static_cast<double>(num) / den));
    } else {
      avg_time_per_frame_ = 333333; // 默认 30fps
    }
    native_type->Release();
  }

  // 尝试协商输出格式：BGRA > RGB32 > 软件转换
  IMFMediaType* bgra_type = nullptr;
  MFCreateMediaType(&bgra_type);
  bgra_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
  bgra_type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_ARGB32);
  hr = reader_->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, bgra_type);
  bgra_type->Release();

  if (SUCCEEDED(hr)) {
    // BGRA 直出，无需转换
    need_conversion_ = false;
  } else {
    // 尝试 RGB32
    IMFMediaType* rgb_type = nullptr;
    MFCreateMediaType(&rgb_type);
    rgb_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
    rgb_type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
    hr = reader_->SetCurrentMediaType(MF_SOURCE_READER_FIRST_VIDEO_STREAM, nullptr, rgb_type);
    rgb_type->Release();

    if (SUCCEEDED(hr)) {
      need_conversion_ = false;
    } else {
      // 使用原生格式，软件转换
      need_conversion_ = true;
      bgra_buffer_.resize(width_ * height_ * 4);
      DBG_LOG("Software conversion: native format 0x%08X", native_subtype_.Data1);
    }
  }
}

// ============================================================
// 帧读取
// ============================================================

D2DPlayer::FrameData D2DPlayer::readFrameData() {
  FrameData result = {};

  DWORD stream_flags = 0;
  LONGLONG timestamp = 0;
  IMFSample* sample = nullptr;

  HRESULT hr = reader_->ReadSample(MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, nullptr, &stream_flags,
                                   &timestamp, &sample);

  if (FAILED(hr) || !sample) {
    if (sample)
      sample->Release();
    return result;
  }

  if (stream_flags & MF_SOURCE_READERF_ENDOFSTREAM) {
    sample->Release();
    result.eof = true;
    return result;
  }

  // 提取 PTS（用于 GIF 等变帧率格式）
  LONGLONG pts = 0;
  if (SUCCEEDED(sample->GetSampleTime(&pts)) && pts >= 0) {
    result.timestamp = pts;
  }

  // 提取帧数据
  IMFMediaBuffer* buffer = nullptr;
  hr = sample->ConvertToContiguousBuffer(&buffer);
  if (SUCCEEDED(hr)) {
    BYTE* data = nullptr;
    DWORD max_len = 0, cur_len = 0;
    hr = buffer->Lock(&data, &max_len, &cur_len);
    if (SUCCEEDED(hr)) {
      if (need_conversion_) {
        // 软件格式转换
        if (native_subtype_ == MFVideoFormat_NV12) {
          convertNv12ToBgra(data, bgra_buffer_.data(), width_, height_);
        } else if (native_subtype_ == MFVideoFormat_YV12) {
          convertYv12ToBgra(data, bgra_buffer_.data(), width_, height_);
        } else {
          memcpy(bgra_buffer_.data(), data, min(cur_len, static_cast<DWORD>(bgra_buffer_.size())));
        }
        result.data = bgra_buffer_.data();
        result.stride = static_cast<UINT32>(width_) * 4;
      } else {
        result.data = data;
        result.stride = static_cast<UINT32>(width_) * 4;
      }
      result.valid = true;

      // 保持 buffer 锁定，调用者用完后必须调 releaseFrame()
      cur_buffer_ = buffer;
      cur_sample_ = sample;
      return result;
    }
    buffer->Release();
  }
  sample->Release();
  return result;
}

void D2DPlayer::releaseFrame() {
  if (cur_buffer_) {
    cur_buffer_->Unlock();
    cur_buffer_->Release();
    cur_buffer_ = nullptr;
  }
  if (cur_sample_) {
    cur_sample_->Release();
    cur_sample_ = nullptr;
  }
}

void D2DPlayer::loopToStart() {
  PROPVARIANT var;
  PropVariantInit(&var);
  var.vt = VT_I8;
  var.hVal.QuadPart = 0;
  reader_->SetCurrentPosition(GUID_NULL, var);
  PropVariantClear(&var);

  reader_->Flush(MF_SOURCE_READER_FIRST_VIDEO_STREAM);
  prev_timestamp_ = -1;
  std::this_thread::sleep_for(std::chrono::milliseconds(10)); // 等待 MF 处理 seek
}

void D2DPlayer::setQuit() { quit_ = true; }

void D2DPlayer::close() {
  DBG_LOG("D2DPlayer::close() render_hwnd=%p", render_hwnd_);
  if (render_hwnd_) {
    DestroyWindow(render_hwnd_);
    render_hwnd_ = nullptr;
  }
}

// ============================================================
// GIF 播放（GDI+ 解码）
// ============================================================

bool D2DPlayer::isGifFile(const std::wstring& path) {
  if (path.length() < 4)
    return false;
  std::wstring ext = path.substr(path.length() - 4);
  for (auto& c : ext)
    c = towlower(c);
  return ext == L".gif";
}

void D2DPlayer::playGif(HWND render_hwnd) {
  DBG_LOG("playGif: hwnd=%p, %dx%d", render_hwnd, width_, height_);
  render_hwnd_ = render_hwnd;

  Gdiplus::Bitmap gif_bmp(file_path_.c_str());
  if (gif_bmp.GetLastStatus() != Gdiplus::Ok) {
    DBG_LOG("GIF: failed to load");
    return;
  }

  // 读取帧数和每帧延迟
  UINT frame_count = gif_bmp.GetFrameCount(&Gdiplus::FrameDimensionTime);
  if (frame_count == 0) {
    DBG_LOG("GIF: 0 frames");
    return;
  }

  UINT delay_size = gif_bmp.GetPropertyItemSize(PropertyTagFrameDelay);
  std::vector<uint8_t> delay_buf(delay_size);
  gif_bmp.GetPropertyItem(PropertyTagFrameDelay, delay_size,
                          reinterpret_cast<Gdiplus::PropertyItem*>(delay_buf.data()));
  const long* delays = reinterpret_cast<const long*>(
      reinterpret_cast<Gdiplus::PropertyItem*>(delay_buf.data())->value);
  DBG_LOG("GIF: %u frames", frame_count);

  // BGRA 缓冲区（GDI+ LockBits 输出 BGRA）
  std::vector<uint8_t> bgra_buf(static_cast<size_t>(width_) * height_ * 4);

  D3D9Display display(render_hwnd, static_cast<UINT32>(width_), static_cast<UINT32>(height_));
  timeBeginPeriod(1);

  UINT cur_frame = 0;

  while (!quit_) {
    MSG msg;
    while (PeekMessage(&msg, nullptr, 0, 0, PM_REMOVE)) {
      TranslateMessage(&msg);
      DispatchMessage(&msg);
    }

    auto frame_start = std::chrono::steady_clock::now();

    // 选择当前帧并读取像素
    gif_bmp.SelectActiveFrame(&Gdiplus::FrameDimensionTime, cur_frame);

    Gdiplus::BitmapData bmp_data = {};
    Gdiplus::Rect rc(0, 0, width_, height_);
    if (gif_bmp.LockBits(&rc, Gdiplus::ImageLockModeRead, PixelFormat32bppARGB, &bmp_data) ==
        Gdiplus::Ok) {
      const uint8_t* src = static_cast<const uint8_t*>(bmp_data.Stride > 0 ? bmp_data.Scan0 : nullptr);
      uint8_t* dst = bgra_buf.data();
      UINT32 row_bytes = static_cast<UINT32>(width_) * 4;
      for (int y = 0; y < height_; y++) {
        memcpy(dst, src + y * abs(bmp_data.Stride), row_bytes);
        dst += row_bytes;
      }
      gif_bmp.UnlockBits(&bmp_data);
      display.render(bgra_buf.data(), row_bytes);
    }

    // 帧延迟（GIF 延迟单位：10ms，0 按 100ms 处理）
    DWORD delay_cs = delays[cur_frame];
    if (delay_cs == 0)
      delay_cs = 10;

    cur_frame++;
    if (cur_frame >= frame_count) {
      cur_frame = 0; // GIF 自动循环
    }

    // 等待帧延迟
    auto elapsed = std::chrono::steady_clock::now() - frame_start;
    auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(elapsed);
    DWORD sleep_ms = delay_cs * 10;
    if (elapsed_ms.count() < sleep_ms) {
      Sleep(sleep_ms - static_cast<DWORD>(elapsed_ms.count()));
    }
  }

  timeEndPeriod(1);
  DBG_LOG("playGif exited");
}

// ============================================================
// 播放循环（视频）
// ============================================================

void D2DPlayer::play(HWND render_hwnd) {
  if (isGifFile(file_path_)) {
    playGif(render_hwnd);
    return;
  }

  DBG_LOG("play: hwnd=%p", render_hwnd);
  render_hwnd_ = render_hwnd;
  D3D9Display display(render_hwnd, static_cast<UINT32>(width_), static_cast<UINT32>(height_));

  // 帧间隔（微秒精度）
  auto frame_interval =
      std::chrono::microseconds(static_cast<long long>(avg_time_per_frame_ / 10.0));

  // 提升系统定时器精度到 1ms（Sleep 精度从 15ms 提升到 ~1ms）
  timeBeginPeriod(1);

  int frame_count = 0;
  int fail_count = 0;
  LONGLONG played_time = 0; // 已播放时长（100ns 单位）

  while (!quit_) {
    // 处理窗口消息（防止窗口无响应）
    MSG msg;
    while (PeekMessage(&msg, nullptr, 0, 0, PM_REMOVE)) {
      TranslateMessage(&msg);
      DispatchMessage(&msg);
    }

    auto frame_start = std::chrono::steady_clock::now();

    // ---- 循环检测：基于视频时长 ----
    if (duration_ > 0 && played_time >= duration_) {
      DBG_LOG("Duration reached (%.1fs), looping", played_time / 10000000.0);
      loopToStart();
      frame_count = fail_count = 0;
      played_time = 0;
      continue;
    }

    // ---- 读取一帧 ----
    FrameData frame = readFrameData();

    if (frame.eof) {
      DBG_LOG("EOF at frame %d, looping", frame_count);
      loopToStart();
      frame_count = fail_count = 0;
      played_time = 0;
      continue;
    }

    if (!frame.valid) {
      fail_count++;
      // 接近视频结尾时连续失败 -> 视为 EOF
      if (duration_ > 0 && played_time >= duration_ - avg_time_per_frame_ * 2) {
        loopToStart();
        frame_count = fail_count = 0;
        played_time = 0;
        continue;
      }
      // 连续 5 次失败 -> 异常，尝试重置
      if (fail_count >= 5) {
        DBG_LOG("5 consecutive failures, looping");
        loopToStart();
        frame_count = fail_count = 0;
        played_time = 0;
        continue;
      }
      std::this_thread::sleep_for(std::chrono::microseconds(100));
      continue;
    }
    fail_count = 0;

    // ---- 渲染 ----
    display.render(frame.data, frame.stride);
    releaseFrame();
    frame_count++;
    played_time += avg_time_per_frame_;

    if (frame_count == 1 || frame_count % 600 == 0) {
      DBG_LOG("frame %d: %.1fs played", frame_count, played_time / 10000000.0);
    }

    // ---- 帧率控制（PTS 动态帧率 > 固定帧率 fallback）----
    // GIF 等变帧率格式：用相邻帧 PTS 差值做精确等待
    // 普通视频：PTS 差值约等于 avg_time_per_frame_，结果一致
    auto elapsed = std::chrono::steady_clock::now() - frame_start;

    if (frame.timestamp >= 0 && prev_timestamp_ >= 0) {
      // PTS 可用：用帧间时间差做等待
      LONGLONG pts_delta = frame.timestamp - prev_timestamp_;
      if (pts_delta > 0 && pts_delta < 100000000LL) {
        auto target = std::chrono::microseconds(static_cast<long long>(pts_delta / 10.0));
        auto elapsed_us = std::chrono::duration_cast<std::chrono::microseconds>(elapsed);
        auto sleep_us = target - elapsed_us;
        if (sleep_us.count() > 1500) {
          Sleep(static_cast<DWORD>((sleep_us.count() - 500) / 1000));
        }
      }
    } else {
      // PTS 不可用：用固定帧率
      auto elapsed_us = std::chrono::duration_cast<std::chrono::microseconds>(elapsed);
      auto sleep_us = frame_interval - elapsed_us;
      if (sleep_us.count() > 1500) {
        Sleep(static_cast<DWORD>((sleep_us.count() - 500) / 1000));
      }
    }

    if (frame.timestamp >= 0) {
      prev_timestamp_ = frame.timestamp;
    }
  }

  timeEndPeriod(1);
  DBG_LOG("play exited: %d frames", frame_count);
}
