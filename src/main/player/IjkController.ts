// src/main/player/IjkController.ts
// ★ 直播 IJK 内核的主进程侧 —— 单会话管理（点播仍走 MpvController，互不干扰）。
//
// ijkplayer 官方只有 Android/iOS 版；Windows 版是本项目 native/ijkplayer-win/
// 按 ijkplayer 架构（ffplay 血统：demux→packet queue→解码→frame queue→音频时钟
// 同步→framedrop→packet-buffering→断线重连）在现代 FFmpeg+SDL2 上写的原生程序
// ijkplayer-win.exe。它以 --wid 嵌入播放器窗口子窗口渲染（HTML 覆盖层在上），
// 控制/状态走命名管道 JSON 行协议（见 native/ijkplayer-win/README.md）。
//
// 生命周期与 MpvController 同口径：start 先停旧会话、换频道=新会话、
// 关窗口/退出应用 quit+兜底 kill，绝不留孤儿进程。
import { spawn, type ChildProcess } from 'node:child_process';
import { connect, type Socket } from 'node:net';
import { existsSync } from 'node:fs';
import { join } from 'node:path';
import type { BrowserWindow } from 'electron';
import type { Logger } from '../../shared/types';
import type { IjkCommand, IjkKernelState, IjkStartOptions, IjkStatus } from '../../shared/player';
import { IPC } from '../../shared/ipc-channels';
import { resourcesDir } from '../util/paths';
import { playerSettings } from './playerSettings';
import { hwndOf } from './MpvController';
import { initialKernelState } from './mpvCore';

const CONNECT_TIMEOUT_MS = 15000; // 首次启动 DLL 加载/杀软扫描可能超过 6s
const QUIT_GRACE_MS = 300;

export class IjkController {
  private proc: ChildProcess | null = null;
  private sock: Socket | null = null;
  private state: IjkKernelState = initialKernelState(true);
  private session = 0;
  private target: BrowserWindow | null = null;
  private retiring = new Set<ChildProcess>();
  private pipeSeq = 0;
  private lineBuf = '';
  private startChain: Promise<void> = Promise.resolve();

  constructor(private log: Logger) {}

  /** ijkplayer-win.exe 可用性（配置覆盖 → 随包内置 resources/ijkplayer/） */
  status(): IjkStatus {
    const override = (playerSettings.settings.ijkPath || '').trim();
    if (override && existsSync(override)) {
      return { available: true, path: override, source: 'override', note: '使用自定义路径' };
    }
    const bundled = join(resourcesDir(), 'gstlive', 'gst-live.exe');
    if (existsSync(bundled)) {
      return { available: true, path: bundled, source: 'bundled', note: '使用随包内置构建（安装目录内）' };
    }
    return {
      available: false,
      path: '',
      source: 'none',
      note: '未找到 gst-live.exe：请先运行 native/gst-live/build.ps1',
    };
  }

  get running(): boolean {
    return !!this.proc;
  }

  async start(win: BrowserWindow, opts: IjkStartOptions): Promise<{ session: number; path: string }> {
    // Reuse the running kernel process on channel switch: respawning
    // libVLC each time showed "loading" and stalled the UI.
    if (this.proc && this.sock && this.proc.exitCode === null && this.target === win) {
      this.session += 1;
      const session = this.session;
      this.state = initialKernelState(true);
      if (opts.rect) this.send({ cmd: 'rect', x: opts.rect.x, y: opts.rect.y, w: opts.rect.w, h: opts.rect.h });
      this.send({ cmd: 'loadfile', url: String(opts.url || '') });
      this.log.i(`gst: 换台复用进程（session=${session}）→ ${String(opts.url || '').slice(0, 120)}`);
      return { session, path: this.status().path };
    }
    this.stop();
    const reservation = this.session;
    const run = this.startChain.then(() => this.startInternal(win, opts, reservation));
    this.startChain = run.then(() => undefined, () => undefined);
    return run;
  }

  private async startInternal(
    win: BrowserWindow,
    opts: IjkStartOptions,
    reservation: number,
  ): Promise<{ session: number; path: string }> {
    const st = this.status();
    if (!st.available) throw new Error(st.note);
    const url = String(opts?.url || '').trim();
    if (!url) throw new Error('播放地址为空');
    if (reservation !== this.session || win.isDestroyed()) return { session: reservation, path: st.path };
    await Promise.all([...this.retiring].map((proc) => new Promise<void>((resolve) => {
      if (proc.exitCode !== null || proc.signalCode !== null) { resolve(); return; }
      proc.once('exit', () => resolve());
    })));
    if (reservation !== this.session || win.isDestroyed()) return { session: reservation, path: st.path };

    this.session += 1;
    const session = this.session;
    this.target = win;
    this.state = initialKernelState(true);
    this.lineBuf = '';

    const hwnd = hwndOf(win);
    if (!hwnd) throw new Error('无法取得播放器窗口句柄（ijkplayer 无法嵌入）');
    const pipe = `\\\\.\\pipe\\winbox-ijk-${process.pid}-${++this.pipeSeq}-${Date.now().toString(36)}`;
    const volume = Math.max(0, Math.min(1, opts.volume ?? 1));
    const args = [`--wid=${hwnd}`, `--pipe=${pipe}`, `--volume=${Math.round(volume * 100)}`];
    if (opts.fit) args.push(`--fit=${opts.fit}`);
    if (opts.rect) args.push(`--rect=${Math.round(opts.rect.x)},${Math.round(opts.rect.y)},${Math.round(opts.rect.w)},${Math.round(opts.rect.h)}`);
    this.log.i(`gst: 启动（session=${session}，${st.note}）→ ${url.slice(0, 120)}`);
    const proc = spawn(st.path, args, { windowsHide: true, stdio: ['ignore', 'pipe', 'pipe'], env: { ...process.env, GST_PLUGIN_SYSTEM_PATH: join(resourcesDir(), 'gstlive', 'lib', 'gstreamer-1.0'), GST_REGISTRY_FORK: 'no', GST_REGISTRY: join(resourcesDir(), 'gstlive', 'registry.bin') } });
    this.proc = proc;
    proc.on('error', (e) => {
      this.log.w(`gst: 进程错误 ${e.message}`);
      if (session === this.session) this.markExited();
    });
    proc.on('exit', (code) => {
      this.log.i(`gst: 进程退出 code=${String(code)}`);
      if (session === this.session) this.markExited();
    });
    // 内核 stderr 限流：解码警告可能每秒上百行，逐行同步写日志会堵死主进程（未响应）
    let logWindowStart = 0;
    let logCount = 0;
    let logDropped = 0;
    const onOut = (chunk: Buffer): void => {
      for (const line of String(chunk).split(/\r?\n/)) {
        const s = line.trim();
        if (!s) continue;
        const now = Date.now();
        if (now - logWindowStart >= 1000) {
          if (logDropped > 0) this.log.w(`gst: （省略 ${logDropped} 行内核日志）`);
          logWindowStart = now; logCount = 0; logDropped = 0;
        }
        if (logCount >= 20) { logDropped++; continue; }
        logCount++;
        this.log.w(`gst: ${s.slice(0, 200)}`);
      }
    };
    proc.stdout?.on('data', onOut);
    proc.stderr?.on('data', onOut);

    let sock: Socket;
    try { sock = await this.connectPipe(pipe, CONNECT_TIMEOUT_MS); }
    catch (e) { if (proc === this.proc) this.stop(); throw e; }
    if (session !== this.session || proc !== this.proc) {
      try { sock.destroy(); } catch { /* ignore */ }
      return { session, path: st.path };
    }
    this.sock = sock;
    sock.on('data', (d: Buffer) => this.onSockData(d, session));
    sock.on('error', () => undefined);
    sock.on('close', () => { if (this.sock === sock) this.sock = null; });
    this.send({ cmd: 'loadfile', url });
    if (opts.paused) this.send({ cmd: 'pause' });
    this.send({ cmd: 'volume', value: volume });
    if (opts.fit) this.send({ cmd: 'fit', value: opts.fit });
    return { session, path: st.path };
  }

  /** 控制命令（与 MpvCommand 同形，直播用到的子集翻译成 ijk 管道命令） */
  command(cmd: IjkCommand): boolean {
    if (!this.sock) return false;
    switch (cmd?.type) {
      case 'play': return this.send({ cmd: 'play' });
      case 'pause': return this.send({ cmd: 'pause' });
      case 'volume': return this.send({ cmd: 'volume', value: Math.max(0, Math.min(1, Number(cmd.value) || 0)) });
      case 'fit': return this.send({ cmd: 'fit', value: String(cmd.value || 'contain') });
      case 'rect': return this.send({ cmd: 'rect', x: cmd.value.x, y: cmd.value.y, w: cmd.value.w, h: cmd.value.h });
      // 直播无 seek/倍速/外挂字幕：忽略（返回 true 避免上层误报）
      case 'seek':
      case 'rate':
      case 'sub-add':
      case 'sub-clear':
      case 'sub-font':
      case 'sub-pos':
        return true;
      default:
        return false;
    }
  }

  stop(): void {
    const sock = this.sock;
    const proc = this.proc;
    this.sock = null;
    this.proc = null;
    this.target = null;
    this.session += 1;
    try { sock?.write(JSON.stringify({ cmd: 'quit' }) + '\n'); } catch { /* ignore */ }
    try { sock?.end(); } catch { /* ignore */ }
    if (proc && !proc.killed && proc.exitCode === null && proc.signalCode === null) {
      this.retiring.add(proc);
      const quitTimer = setTimeout(() => { try { proc.kill(); } catch { /* ignore */ } }, QUIT_GRACE_MS);
      proc.once('exit', () => { clearTimeout(quitTimer); this.retiring.delete(proc); });
    }
    this.state = initialKernelState(true);
  }

  dispose(): void {
    this.stop();
  }

  // ---- 内部 ----

  private send(obj: Record<string, unknown>): boolean {
    const sock = this.sock;
    if (!sock) return false;
    try {
      sock.write(JSON.stringify(obj) + '\n');
      return true;
    } catch {
      return false;
    }
  }

  private async connectPipe(pipe: string, timeoutMs: number): Promise<Socket> {
    const deadline = Date.now() + timeoutMs;
    for (;;) {
      const ok = await new Promise<Socket | null>((resolve) => {
        const s = connect(pipe);
        const onErr = (): void => { s.removeListener('connect', onOk); s.destroy(); resolve(null); };
        const onOk = (): void => { s.removeListener('error', onErr); resolve(s); };
        s.once('error', onErr);
        s.once('connect', onOk);
      });
      if (ok) return ok;
      if (Date.now() > deadline) throw new Error('ijkplayer 通信管道连接超时（进程可能启动失败）');
      await new Promise((r) => setTimeout(r, 120));
    }
  }

  private onSockData(d: Buffer, session: number): void {
    if (session !== this.session) return;
    this.lineBuf += String(d);
    const lines = this.lineBuf.split('\n');
    this.lineBuf = lines.pop() || '';
    for (const raw of lines) {
      const line = raw.trim();
      if (!line) continue;
      let msg: Record<string, unknown>;
      try { msg = JSON.parse(line) as Record<string, unknown>; } catch { continue; }
      if (msg.event !== 'state') continue;
      const num = (v: unknown): number | null => (typeof v === 'number' && Number.isFinite(v) ? v : null);
      this.state = {
        time: num(msg.time),
        duration: num(msg.duration),
        paused: !!msg.paused,
        buffering: !!msg.buffering,
        eof: !!msg.eof,
        loaded: !!msg.loaded,
        live: true,
        playbackStarted: !!msg.playbackStarted,
        error: typeof msg.error === 'string' && msg.error ? msg.error : null,
        videoW: num(msg.videoW) ?? 0,
        videoH: num(msg.videoH) ?? 0,
        cacheKbps: num(msg.cacheKbps) ?? 0,
        cacheTime: num(msg.cacheTime),
        exited: !!msg.exited,
      };
      this.pushNow();
    }
  }

  private markExited(): void {
    if (this.state.exited) return;
    this.state.exited = true;
    this.pushNow();
  }

  private pushNow(): void {
    const w = this.target;
    if (!w || w.isDestroyed()) return;
    try {
      w.webContents.send(IPC.IJK_STATE, { session: this.session, state: { ...this.state } });
    } catch { /* 窗口已关：忽略 */ }
  }
}
