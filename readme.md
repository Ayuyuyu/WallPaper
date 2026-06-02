# FFPlayerMon

轻量级 Windows 桌面视频壁纸，将本地视频文件渲染为桌面壁纸
Relase版本大小：<100KB

## 功能

- 支持 Windows Media Foundation 原生支持的所有格式（H.264、H.265、VP9、AV1 等）
- 支持 GIF 动画播放（GDI+ 解码，自动循环，逐帧延迟还原）
- 单实例运行，重复启动自动激活已有窗口

## 技术栈

- **Media Foundation** — 视频解码（Windows 内置，无需外部 DLL）
- **GDI+** — GIF 动画解码
- **Direct3D 9** — GPU 渲染
- **Win32 API** — 界面与桌面窗口管理

零外部依赖，Windows 10/11 开箱即用。

## 环境要求

- Windows 10 或更高版本
- Visual Studio 2022（编译用）

## 编译

用 Visual Studio 打开 `FFPlayerMon.vcxproj` 编译，或使用 MSBuild：

```bash
msbuild FFPlayerMon\FFPlayerMon.vcxproj -p:Configuration=Release -p:Platform=x64
```

## 使用方法

1. 运行 `FFPlayerMon.exe`
2. 点击 **Browse** 选择视频文件
3. 视频自动作为桌面壁纸播放
4. 点击 **Reset** 停止播放并恢复桌面
5. 关闭窗口最小化到托盘，右键托盘图标选择退出

命令行直接播放：

```bash
FFPlayerMon.exe "C:\path\to\video.mp4"
```
![test](test.png)

## 许可证

MIT
