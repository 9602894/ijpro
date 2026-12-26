# ijkplayer-win —— ijkplayer 架构的 Windows 直播内核

## 为什么有这个东西

ijkplayer（Bilibili）官方只有 Android/iOS 版，没有 Windows 版；社区的
ijkplayer-windows 移植停留在 2018 年的老 FFmpeg。ijkplayer 的核心
`ijkmedia` 本质是 ffplay 的分叉：demux 线程 → packet queue → 音视频解码
线程 → frame queue → 音频时钟同步 → framedrop → packet-buffering 缓冲状态。

本目录按这套架构在**现代 FFmpeg（≥7）+ SDL2** 上重新实现了一个 Windows
原生程序 `ijkplayer-win.exe`，专供直播使用；点播仍走原有 mpv 内核，不受影响。

## 与 ijkplayer-windows 仓库的对应关系

参照 [harlanc/ijkplayer-windows](https://github.com/harlanc/ijkplayer-windows)
（ijkplayer 0.8.8 的 Windows 移植，2018 年，FFmpeg n3.4 时代）的分层与概念，
单文件内以注释分区对位：

| ijkplayer-windows | 本实现 |
|---|---|
| `ijkmedia/ijkplayer/windows/ijkplayer_win.c` 的 `ijkmp_windows_create()` | `main()` + `player_start_url()`（建播放器、挂 vout/aout） |
| `ijkmedia/ijkplayer/ff_ffplay.c` 解复用/解码/同步核心 | demux/视频解码/音频解码线程 + `display_step()`，用现代 avcodec send/receive API |
| `ijkmedia/ijkplayer/windows/pipeline/ffpipeline_windows.c` | `open_decoder()` 的管线选择：d3d11va 硬解节点 vs 软解节点（对应 Android 的 MediaCodec 节点） |
| `ijkmedia/ijksdl/windows/ijksdl_vout_win_nativewindows.c`（EGL/GLES2 渲染到 HWND） | `render_frame()`：SDL 渲染器 + IYUV 纹理渲染到 `--wid` 的 HWND（对应 `SDL_VoutWindows_SetWindowsSurface`） |
| `ijkmedia/ijksdl/windows/ijksdl_aout_win_openal.c`（OpenAL 拉取式音频） | `audio_callback()`：SDL 音频设备回调拉取 PCM，同一拉取模型 |
| `FFP_MSG_*` 消息循环（`ijkmp_get_msg`） | 命名管道 JSON 状态事件（`send_state`），Electron 消费 |
| `ijkmp_set_data_source/prepare_async/start/pause/set_option` | 同名 `ijkmp_*` 包装函数，由管道命令驱动 |

借鉴的是**架构分层、选项语义和嵌入方式**（HWND 子窗口渲染、packet queue
背压、packet-buffering、framedrop、音频时钟同步）。

为什么不直接编译那个仓库：它依赖 FFmpeg 3.4 时代的 API
（`avcodec_decode_video2` 等早已删除）、ANGLE 的 EGL/GLES2 与 OpenAL 二进制、
autotools/MinGW 构建，且没有 release 和构建说明；硬复活等于随包分发
2018 年的编解码与 TLS 面，安全性和兼容性都不可接受。本实现保留架构与
选项，跑在持续维护的 FFmpeg + SDL2 上。

## 架构

```
Electron 主进程 ──命名管道 JSON 行──► ijkplayer-win.exe
                                      ├─ pipe 线程（命令入站/状态出站）
                                      ├─ demux 线程（av_read_frame，队列满背压）
                                      ├─ 视频解码线程（d3d11va 硬解优先，失败回软解）
                                      ├─ 音频解码线程（swresample → S16 立体声 48kHz）
                                      ├─ SDL 音频回调（音频时钟 = 已播 pts）
                                      └─ 主线程渲染（SDL_CreateWindowFrom(HWND)
                                         + IYUV 纹理，HTML 覆盖层在上）
```

ijkplayer 风格选项的对应实现：

| ijkplayer 选项 | 本实现 |
|---|---|
| `framedrop=1` | 视频帧落后音频时钟 >120ms 直接丢弃 |
| `packet-buffering=1` | 起播先攒约 3 秒缓存；播放中缓存 <0.4 秒暂停出画/出声，攒够约 2 秒恢复 |
| `max-buffer-size` | packet 队列总量上限约 64MB，满则 demux 阻塞形成背压 |
| `infbuf` | demux 持续超前读，直到队列字节上限 |
| `reconnect` | FFmpeg http 重连；`reconnect_streamed` 只对 TS/FLV 开，HLS 不开（分片是有限文件，开了每个分片结束都会退避） |
| `skip_loop_filter` | 设为 16（跳过 bidir 帧环路滤波，省 CPU） |
| `analyzeduration/probesize` | 2 秒 / 1MB，直播快速起播 |
| `mediacodec`（Android 硬解） | Windows 对应 d3d11va；协商或打开失败自动回软解 |
| EOF/断流 | 自动重开直播地址，退避 1/2/5 秒，连续失败超过 6 次上报 error |

## 命令行

```
ijkplayer-win.exe --wid=<HWND十进制> --pipe=\\.\pipe\<name> [--volume=0..100]
                  [--url=<直播地址>] [--user-agent=<ua>] [--referer=<url>]
```

- `--wid`：Electron 播放器窗口 HWND，SDL 把画面渲染进该窗口（与现有 mpv
  `--wid` 嵌入同理，窗口需 transparent、播放区页面透明，HTML 覆盖层在上）。
  不传则开独立窗口（单机调试用）。
- `--pipe`：命名管道名。**本程序是管道服务端**，Electron 连接后发命令；
  启动后先 idle，等 `loadfile`。也可以用 `--url` 直接起播。
- 日志打 stderr，`[ijk]` 前缀。

## 管道协议（JSON 行，UTF-8，每行一条）

入站命令（Electron → exe）：

```json
{"cmd":"loadfile","url":"http://.../live.m3u8"}
{"cmd":"play"}
{"cmd":"pause"}
{"cmd":"volume","value":0.8}
{"cmd":"fit","value":"contain"}
{"cmd":"quit"}
```

`fit` 取值：`contain|fill|cover|r169|r43|none`。`volume` 为 0..1。

出站事件（exe → Electron，每 200ms 或状态变化时一行）：

```json
{"event":"state","time":123.456,"duration":null,"paused":false,
 "buffering":false,"loaded":true,"live":true,"playbackStarted":true,
 "error":null,"videoW":1920,"videoH":1080,"cacheKbps":5120.0,
 "cacheTime":8.5,"exited":false}
```

字段与主进程现有 `MpvKernelState` 对齐，Electron 侧控制器可按 mpv 的
同款方式消费。`time`/`cacheTime` 未知时为 `null`；`error` 为字符串或
`null`。管道断开（Electron 退出）时本进程自动退出，不留孤儿。

## 构建

前置：CMake ≥ 3.20、Visual Studio 2022（C++ 工作负载）。

```powershell
powershell -ExecutionPolicy Bypass -File native\ijkplayer-win\build.ps1
```

脚本会（幂等，已下载则跳过）：

1. 下载 FFmpeg win64 GPL shared 包（BtbN
   `ffmpeg-master-latest-win64-gpl-shared.zip`，需要 FFmpeg ≥7 的 API：
   `swr_alloc_set_opts2`、`av_image_copy` 返回值）到 `third_party/ffmpeg`；
2. 下载 SDL2 2.30.9 VC 开发包到 `third_party/sdl2`；
3. CMake 配置 + Release 构建；
4. 把 `ijkplayer-win.exe` 及所需 DLL（FFmpeg shared 库 + `SDL2.dll`）
   拷到 `resources/ijkplayer/`，随包分发（与 `resources/mpv/` 同级）。

手动构建：设 `FFMPEG_DIR`（含 `include/`、`lib/`）、`SDL2_DIR`
（含 `include/`、`lib/x64/`）后 `cmake -S . -B build -A x64` 再构建。
`build.ps1` 支持 `-OutputDir <目录>` 参数化输出（默认 `resources/ijkplayer/`），
无交互、无需管理员，本地 Windows 与 CI 都能跑。

## 上传 GitHub 构建

仓库根目录有工作流 `.github/workflows/build-ijkplayer-win.yml`：

1. 把本目录（`native/ijkplayer-win/`）和该工作流文件提交并 push 到 GitHub
   的 `main` 分支；push 触及 `native/ijkplayer-win/**` 或工作流自身时自动
   触发，也可在 Actions 页手动 `workflow_dispatch` 触发。
2. 工作流在 `windows-latest` runner 上运行 `build.ps1 -OutputDir dist/ijkplayer`
   （自动下载 FFmpeg win64 shared dev + SDL2-devel、CMake 构建），构建日志
   在 Actions 的 run 页面逐步可见，失败步骤会直接标红。
3. 构建成功后，在该 run 页面底部的 **Artifacts** 区下载 `ijkplayer-win`
   （即 `ijkplayer-win.zip`）。
4. 解压到仓库的 `resources/ijkplayer/`，里面应有 `ijkplayer-win.exe`、
   FFmpeg 的 `av*.dll`/`sw*.dll` 和 `SDL2.dll`，随包分发即可。

## 已知限制

- **未在 Windows 实机验证**：开发机为 Linux、无 FFmpeg/SDL2 dev 头文件与
  mingw，只用自写桩头文件做了 gcc/clang 语法检查（含 Win32 管道路径）。
  首次在 Windows 上构建/运行可能需要修小问题（链接库、SDL 渲染器后端等）。
- 硬解帧经 `av_hwframe_transfer_data` 回读到系统内存再转 YUV420P 上传
  纹理，不是零拷贝；4K 高码率时 CPU 占用高于 mpv 的纯 GPU 路径。
- 只处理一路视频 + 一路音频；无字幕、无弹幕、无倍速、无 seek（直播不需要）。
- 音频固定重采样到 S16 立体声 48kHz 输出。
- `fit=none` 为 1:1 居中，超出窗口部分由渲染器裁剪。
- 许可证：FFmpeg GPL shared 构建 + 本代码随包分发时注意 GPL/LGPL 义务
  （与现有随包 ffmpeg/mpv 同口径处理）。
