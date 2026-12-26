# ijkplayer-win

ijkplayer 架构的 Windows 原生直播播放内核。单文件 C11 实现，基于现代
FFmpeg（≥7 API）+ SDL2，编译出 `ijkplayer-win.exe`，供 Electron 等
宿主程序以子窗口嵌入方式播放直播流（m3u8 / TS / FLV 等）。

## 背景

ijkplayer（Bilibili）官方只有 Android/iOS 版。现有的 Windows 移植
[harlanc/ijkplayer-windows](https://github.com/harlanc/ijkplayer-windows)
是 2018 年基于 FFmpeg 3.4 的代码，所用 API 已被 FFmpeg 删除，且依赖
ANGLE/OpenAL 二进制、无发布包。本仓库参照它的分层结构重写：

| ijkplayer-windows | 本仓库 |
|---|---|
| `ijkmedia/ijkplayer/windows/ijkplayer_win.c` 入口 | `main()` + `player_start_url()` |
| `ijkmedia/ijkplayer/ff_ffplay.c` 核心 | demux/解码线程 + `display_step()`（现代 send/receive API） |
| `windows/pipeline/ffpipeline_windows.c` 硬解选择 | `open_decoder()`：d3d11va 硬解 / 软解 |
| `ijksdl/windows/ijksdl_vout_win_nativewindows.c` | SDL 渲染器 + IYUV 纹理渲染到 `--wid` HWND |
| `ijksdl/windows/ijksdl_aout_win_openal.c` | SDL 音频回调拉取 PCM |
| `FFP_MSG_*` 消息循环 | 命名管道 JSON 状态事件 |

## 特性

- demux 线程 → packet queue（约 64MB 字节限流背压）→ 音视频解码线程
  → frame queue → 音频时钟 A/V 同步
- framedrop：视频落后音频 >120ms 丢帧，不拖慢音频
- packet-buffering：起播先攒约 3 秒；播放中缓存 <0.4 秒暂停出画/出声，
  攒够约 2 秒恢复
- 断线重连：FFmpeg http reconnect；`reconnect_streamed` 只对 TS/FLV 开、
  HLS 不开（分片是有限文件，带了每个分片结束都会退避）；EOF/读错误
  自动重开，退避 1/2/5 秒，连续失败 >6 次上报 error
- d3d11va 硬解（get_format 协商、hw 帧回读转 YUV420P），失败自动软解
- 画面比例 fit：contain / fill / cover / r169 / r43 / none
- 日志打 stderr，`[ijk]` 前缀

## 上传 GitHub 构建（推荐）

本仓库自带 GitHub Actions 工作流，不需要在本地装编译环境：

1. 在 GitHub 新建一个空仓库（不要勾选 README/.gitignore 初始化）。
2. 把本目录全部文件推上去：
   ```bash
   git init
   git add .
   git commit -m "ijkplayer-win: initial commit"
   git branch -M main
   git remote add origin https://github.com/<你的用户名>/<仓库名>.git
   git push -u origin main
   ```
3. 打开仓库的 **Actions** 页，`Build ijkplayer-win` 会自动在
   Windows runner 上构建（也可手动 Run workflow）。
4. 构建成功后，在该 run 页面底部 **Artifacts** 下载 `ijkplayer-win.zip`，
   里面是 `ijkplayer-win.exe` + FFmpeg/SDL2 依赖 DLL。

## 本地构建（Windows）

需要 CMake ≥3.20 + Visual Studio 2022（C++ 工作负载）：

```powershell
powershell -ExecutionPolicy Bypass -File .\build.ps1
```

脚本自动下载依赖到 `third_party/`（FFmpeg BtbN win64 GPL shared、
SDL2 2.30.9 VC 开发包），产物在 `dist/ijkplayer/`。

## 运行

独立窗口测试（不嵌入）：

```powershell
.\dist\ijkplayer\ijkplayer-win.exe --url=https://example.com/live.m3u8
```

嵌入宿主窗口 + 管道控制（Electron 集成方式）：

```
ijkplayer-win.exe --wid=<HWND十进制> --pipe=\\.\pipe\<名字> --volume=0..100
```

进程是命名管道服务端，宿主连接后发 JSON 行命令：

```json
{"cmd":"loadfile","url":"https://example.com/live.m3u8"}
{"cmd":"pause"}
{"cmd":"play"}
{"cmd":"volume","value":0.5}
{"cmd":"fit","value":"contain"}
{"cmd":"quit"}
```

进程每 200ms 或状态变化时回一行状态事件：

```json
{"event":"state","time":12.3,"duration":null,"paused":false,"buffering":false,"loaded":true,"live":true,"playbackStarted":true,"error":null,"videoW":1920,"videoH":1080,"cacheKbps":0,"cacheTime":3.1,"exited":false}
```

`quit` 或管道断开都会干净退出，不留孤儿进程。

## Electron 集成

`electron-integration/` 里是给 Win-Box（bprouse）准备的完整接入代码：
把其中 `src/`、`tests/` 按路径覆盖到该仓库，构建产物解压到
`resources/ijkplayer/`，直播页默认即走 IJK 内核（点播仍走 mpv）。
详见 `electron-integration/说明-直播IJK内核.md`。

## 已知限制

- 尚未在 Windows 实机验证；首次构建/运行可能需要修小问题
  （链接库、SDL 渲染后端等），看 Actions 日志和 stderr 的 `[ijk]` 日志。
- 硬解帧回读非零拷贝；仅一路音视频；无字幕/倍速/seek（直播不需要）。
- 直播延迟约 3 秒起步（预缓冲换流畅）。

## 许可

本仓库代码按 LGPL-2.1-or-later 发布（与 ijkplayer 一致）。
运行时依赖的 FFmpeg 为 BtbN GPL shared 构建，分发时请同时遵守
FFmpeg 的 GPL 条款；SDL2 为 zlib 许可。
