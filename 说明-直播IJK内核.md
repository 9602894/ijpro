# 直播改 IJK 内核（ijkplayer Windows 实现）

点播不动（仍是 mpv），只把直播换成 ijkplayer 内核。

## 为什么是自己写 Windows 内核
ijkplayer 官方只有 Android/iOS 版。现有的 ijkplayer-windows 移植
（harlanc/ijkplayer-windows）是 2018 年基于 FFmpeg 3.4 的代码，
用的 API 早已被 FFmpeg 删除，还依赖 ANGLE/OpenAL 二进制，没有发布包。
所以参照它的分层结构（ijkplayer/windows 入口、ijksdl/windows 的
vout/aout 后端、pipeline 硬解选择、FFP_MSG 消息循环），在现代
FFmpeg + SDL2 上重写了 Windows 内核 `ijkplayer-win.exe`：
demux 线程 → packet queue（64MB 限流）→ 音视频解码线程 → frame queue
→ 音频时钟同步 → framedrop → packet-buffering（起播攒约 3 秒、
缓存薄时暂停攒约 2 秒）→ 断线重连（HLS 不带 reconnect_streamed、
TS/FLV 带）→ d3d11va 硬解（失败回软解）→ 子窗口嵌入播放器窗口渲染。

## 文件清单（按路径覆盖/新增到仓库）
原生内核与构建：
- `native/ijkplayer-win/ijkplayer_win.c` 源码（单文件 C11）
- `native/ijkplayer-win/CMakeLists.txt`
- `native/ijkplayer-win/build.ps1` 下载依赖+构建（本地/Actions 通用）
- `native/ijkplayer-win/README.md` 架构/协议/构建说明
- `.github/workflows/build.yml` 原构建工作流（新增一步：打包前编译 ijk 内核进 `resources/ijkplayer/`，随 Win-Box 一起打包，只有一个工作流、一个程序）

Electron 接入（直播专用，点播 mpv 未改）：
- `src/main/player/IjkController.ts`（新增）主进程托管 ijk 进程
- `src/main/ipc/index.ts`、`src/main/preload.ts`、`src/shared/ipc-channels.ts`
- `src/shared/player.ts`（IJK 类型 + ijkPath 设置）
- `src/renderer/api/client.ts`（ijkStatus/ijkStart/ijkCmd/ijkStop/ijkOnState）
- `src/renderer/pages/LivePage.tsx`（含 m3u8 流畅修复 v6 + 内核选择，
  默认 IJK 内核，不可用自动回落内置 hls.js/mpegts.js）
- `src/renderer/pages/PlayerPage.tsx`（直播模式：线路=集数、直连、不写历史）
- `src/renderer/components/VideoPlayer.tsx`（直播走 IJK、点播走 MPV）
- `src/main/player/PlayerWindow.ts`（PlayerInit.live 标记）
- `tests/torrentSidecar.spec.ts`（设置默认值断言同步）

## 使用步骤
1. 这是完整 Win-Box 源码（原程序全部保留，只改直播播放器为
   ijkplayer，点播 mpv 未改）。把全部文件推到新仓库。
2. 原工作流 `build.yml` 自动构建完整程序：打包前先编译 ijk 内核
   到 `resources/ijkplayer/`，再用 electron-builder 打进安装包。
   只有一个工作流、一个程序，不需要单独下载 ijk。
3. 本地开发时先跑 `native/ijkplayer-win/build.ps1` 生成内核到
   `resources/ijkplayer/`，再 `npm run dev`，进直播页默认就是
   IJK 内核；顶栏可切回内置内核。

## 验证状态（如实说明）
- Electron 侧 TS 做了语法检查；原生 C 代码用桩头文件做了
  gcc/clang `-fsyntax-only -Wall -Wextra` 检查（含 Win32 管道路径）。
- 没有在 Windows 实机编译/运行过——第一次 Actions 构建和实机播放
  可能需要修小问题（链接库、SDL 渲染后端等），把 Actions 日志或
  应用日志（ijk: 前缀）发回来即可继续修。
- 已知限制：硬解帧回读非零拷贝；仅一路音视频；无字幕/倍速/seek
  （直播不需要）；直播延迟约 3 秒起步（预缓冲换流畅）。
