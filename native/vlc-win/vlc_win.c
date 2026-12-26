/* vlc-win: libVLC live kernel, same pipe protocol as ijkplayer-win.
 * Args: --wid=<HWND> --pipe=\\.\pipe\<name> --volume=0..100 --fit=.. --rect=x,y,w,h
 * Inbound JSON lines: loadfile/play/pause/volume/fit/rect/quit
 * Outbound state JSON every 200ms. Hardware decode: d3d11va. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <vlc/vlc.h>
#include <winhttp.h>

static HWND g_child, g_parent;
static libvlc_instance_t *g_vlc;
static libvlc_media_player_t *g_mp;
static HANDLE g_pipe = INVALID_HANDLE_VALUE;
static CRITICAL_SECTION g_pipe_cs;
static int g_rect[4], g_has_rect, g_volume = 100, g_started;
static char g_url[4096];

static void logmsg(const char *m) { fprintf(stderr, "[vlc] %s\n", m); fflush(stderr); }

static void send_state(void) {
    if (g_pipe == INVALID_HANDLE_VALUE) return;
    int playing = g_mp && libvlc_media_player_is_playing(g_mp);
    libvlc_state_t st = g_mp ? libvlc_media_player_get_state(g_mp) : libvlc_NothingSpecial;
    long long t = g_mp ? libvlc_media_player_get_time(g_mp) : -1;
    unsigned vw = 0, vh = 0;
    if (g_mp) libvlc_video_get_size(g_mp, 0, &vw, &vh);
    if (playing) g_started = 1;
    char buf[1024], tb[32];
    if (t >= 0) snprintf(tb, sizeof(tb), "%.3f", t / 1000.0); else snprintf(tb, sizeof(tb), "null");
    int n = snprintf(buf, sizeof(buf),
        "{\"time\":%s,\"duration\":null,\"paused\":%s,\"buffering\":%s,\"eof\":false,"
        "\"loaded\":%s,\"live\":true,\"playbackStarted\":%s,\"error\":%s,"
        "\"videoW\":%u,\"videoH\":%u,\"cacheKbps\":0,\"cacheTime\":null,\"exited\":false}\n",
        tb,
        st == libvlc_Paused ? "true" : "false",
        (st == libvlc_Buffering || st == libvlc_Opening) ? "true" : "false",
        vw ? "true" : "false", g_started ? "true" : "false",
        st == libvlc_Error ? "\"vlc error\"" : "null", vw, vh);
    EnterCriticalSection(&g_pipe_cs);
    DWORD written; WriteFile(g_pipe, buf, n, &written, NULL);
    LeaveCriticalSection(&g_pipe_cs);
}


/* TS relay: VLC's own HTTP access only pulled 3-30KB/s from these
 * sources (stats), while a plain large-buffer download is fast.
 * Feed libVLC via media callbacks backed by WinHTTP. */
typedef struct { HINTERNET ses, con, req; char url[4096]; volatile int stop; } Relay;
static int relay_connect(Relay *r) {
    wchar_t wurl[4096]; MultiByteToWideChar(CP_UTF8,0,r->url,-1,wurl,4096);
    URL_COMPONENTS uc; memset(&uc,0,sizeof(uc)); uc.dwStructSize=sizeof(uc);
    wchar_t host[512],path[3072];
    uc.lpszHostName=host; uc.dwHostNameLength=512;
    uc.lpszUrlPath=path; uc.dwUrlPathLength=3072;
    if (!WinHttpCrackUrl(wurl,0,0,&uc)) return 0;
    r->ses=WinHttpOpen(L"Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36",
        WINHTTP_ACCESS_TYPE_NO_PROXY,NULL,NULL,0);
    if (!r->ses) return 0;
    DWORD bufsz=1048576;
    WinHttpSetOption(r->ses,WINHTTP_OPTION_RECEIVE_BUFFER_SIZE,&bufsz,sizeof(bufsz));
    r->con=WinHttpConnect(r->ses,host,uc.nPort,0);
    if (!r->con) return 0;
    DWORD flags=(uc.nScheme==INTERNET_SCHEME_HTTPS)?WINHTTP_FLAG_SECURE:0;
    r->req=WinHttpOpenRequest(r->con,L"GET",path,NULL,NULL,NULL,flags);
    if (!r->req) return 0;
    if (!WinHttpSendRequest(r->req,WINHTTP_NO_ADDITIONAL_HEADERS,0,NULL,0,0,0)) return 0;
    if (!WinHttpReceiveResponse(r->req,NULL)) return 0;
    return 1;
}
static int relay_open(void *opaque, void **datap, uint64_t *sizep) {
    Relay *r=calloc(1,sizeof(Relay));
    snprintf(r->url,sizeof(r->url),"%s",(const char*)opaque);
    if (!relay_connect(r)) { logmsg("relay connect failed"); free(r); return -1; }
    logmsg("relay connected");
    *datap=r; *sizep=(uint64_t)-1; return 0;
}
static intptr_t relay_read(void *data, unsigned char *buf, size_t len) {
    Relay *r=data; DWORD got=0;
    if (WinHttpReadData(r->req,buf,(DWORD)len,&got) && got>0) return got;
    /* reconnect once */
    logmsg("relay reconnect");
    if (r->req) WinHttpCloseHandle(r->req);
    if (r->con) WinHttpCloseHandle(r->con);
    if (r->ses) WinHttpCloseHandle(r->ses);
    r->req=r->con=r->ses=NULL;
    if (!relay_connect(r)) return 0;
    got=0;
    if (WinHttpReadData(r->req,buf,(DWORD)len,&got)) return got;
    return 0;
}
static int relay_seek(void *data, uint64_t off) { (void)data;(void)off; return -1; }
static void relay_close(void *data) {
    Relay *r=data;
    if (r->req) WinHttpCloseHandle(r->req);
    if (r->con) WinHttpCloseHandle(r->con);
    if (r->ses) WinHttpCloseHandle(r->ses);
    free(r);
}

static void play_url(const char *url) {
    snprintf(g_url, sizeof(g_url), "%s", url);
    g_started = 0;
    libvlc_media_t *m;
    if (!strstr(url, ".m3u8") && strncmp(url, "http", 4) == 0)
        m = libvlc_media_new_callbacks(g_vlc, relay_open, relay_read, relay_seek, relay_close, (void*)g_url);
    else
        m = libvlc_media_new_location(g_vlc, url);
    /* Live profile: hw decode, low caching, no clock sync stalls */
    libvlc_media_add_option(m, ":avcodec-hw=d3d11va");
    if (strstr(url, ".m3u8")) {
        /* HLS: larger cache absorbs segment jitter */
        libvlc_media_add_option(m, ":network-caching=5000");
        libvlc_media_add_option(m, ":live-caching=5000");
    } else {
        /* TS live: big cache + reconnect; source pts are unreliable */
        libvlc_media_add_option(m, ":network-caching=10000");
        libvlc_media_add_option(m, ":live-caching=10000");
        libvlc_media_add_option(m, ":http-reconnect=true");
        libvlc_media_add_option(m, ":ts-seek-percent=true");
        libvlc_media_add_option(m, ":demux=ts");
        libvlc_media_add_option(m, ":clock-jitter=5000");
    }
    libvlc_media_add_option(m, ":clock-jitter=0");
    libvlc_media_add_option(m, ":clock-synchro=0");
    libvlc_media_add_option(m, ":http-user-agent=Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36");
    libvlc_media_player_set_media(g_mp, m);
    libvlc_media_release(m);
    libvlc_media_player_set_hwnd(g_mp, g_child);
    libvlc_audio_set_volume(g_mp, g_volume);
    libvlc_media_player_play(g_mp);
    char b[4200]; snprintf(b, sizeof(b), "loadfile: %s", url); logmsg(b);
}

static const char *json_str(const char *s, const char *key, char *out, size_t cap) {
    char pat[64]; snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(s, pat); if (!p) return NULL;
    p = strchr(p + strlen(pat), ':'); if (!p) return NULL;
    p++; while (*p == ' ') p++;
    if (*p != '"') return NULL;
    p++; size_t i = 0;
    while (*p && *p != '"' && i + 1 < cap) {
        if (*p == '\\' && p[1]) p++;
        out[i++] = *p++;
    }
    out[i] = 0; return out;
}
static int json_int(const char *s, const char *key, int dflt) {
    char pat[64]; snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(s, pat); if (!p) return dflt;
    p = strchr(p + strlen(pat), ':'); if (!p) return dflt;
    return atoi(p + 1);
}

static void handle_cmd(char *line) {
    char cmd[64] = {0};
    /* value may be string or object; cmd field name varies: {"cmd":..} or {"type":..} */
    if (!json_str(line, "cmd", cmd, sizeof(cmd))) json_str(line, "type", cmd, sizeof(cmd));
    if (!strcmp(cmd, "loadfile")) {
        char url[4096] = {0};
        if (json_str(line, "url", url, sizeof(url)) || json_str(line, "value", url, sizeof(url)))
            play_url(url);
    } else if (!strcmp(cmd, "play")) libvlc_media_player_play(g_mp);
    else if (!strcmp(cmd, "pause")) libvlc_media_player_set_pause(g_mp, 1);
    else if (!strcmp(cmd, "volume")) {
        /* value 0..1 float */
        const char *p = strstr(line, "\"value\"");
        double v = p ? atof(strchr(p, ':') + 1) : 1.0;
        g_volume = (int)(v <= 1.0 ? v * 100 : v);
        libvlc_audio_set_volume(g_mp, g_volume);
    } else if (!strcmp(cmd, "rect")) {
        g_rect[0] = json_int(line, "x", g_rect[0]); g_rect[1] = json_int(line, "y", g_rect[1]);
        g_rect[2] = json_int(line, "w", g_rect[2]); g_rect[3] = json_int(line, "h", g_rect[3]);
        g_has_rect = 1;
        SetWindowPos(g_child, HWND_TOP, g_rect[0], g_rect[1], g_rect[2], g_rect[3], SWP_NOACTIVATE | SWP_SHOWWINDOW);
    } else if (!strcmp(cmd, "quit")) {
        if (g_mp) libvlc_media_player_stop(g_mp);
        _exit(0);
    }
    send_state();
}

static DWORD WINAPI pipe_thread(LPVOID arg) {
    char *pipe_name = (char *)arg;
    g_pipe = CreateNamedPipeA(pipe_name, PIPE_ACCESS_DUPLEX,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT, 1, 65536, 65536, 0, NULL);
    if (g_pipe == INVALID_HANDLE_VALUE) { logmsg("pipe create failed"); return 1; }
    char b[512]; snprintf(b, sizeof(b), "pipe listening: %s", pipe_name); logmsg(b);
    if (!ConnectNamedPipe(g_pipe, NULL) && GetLastError() != ERROR_PIPE_CONNECTED) return 1;
    logmsg("pipe connected");
    char buf[8192], line[8192]; int len = 0;
    for (;;) {
        DWORD read = 0;
        if (!ReadFile(g_pipe, buf, sizeof(buf), &read, NULL) || !read) { logmsg("pipe disconnected, exiting"); _exit(0); }
        for (DWORD i = 0; i < read; i++) {
            if (buf[i] == '\n') { line[len] = 0; if (len) handle_cmd(line); len = 0; }
            else if (buf[i] != '\r' && len + 1 < (int)sizeof(line)) line[len++] = buf[i];
        }
    }
}

static LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_ERASEBKGND) {
        RECT rc; GetClientRect(h, &rc);
        FillRect((HDC)w, &rc, (HBRUSH)GetStockObject(BLACK_BRUSH));
        return 1;
    }
    return DefWindowProc(h, m, w, l);
}

int main(int argc, char **argv) {
    InitializeCriticalSection(&g_pipe_cs);
    static char pipe_name[256] = "";
    for (int i = 1; i < argc; i++) {
        if (!strncmp(argv[i], "--wid=", 6)) g_parent = (HWND)(uintptr_t)strtoull(argv[i] + 6, NULL, 10);
        else if (!strncmp(argv[i], "--pipe=", 7)) snprintf(pipe_name, sizeof(pipe_name), "%s", argv[i] + 7);
        else if (!strncmp(argv[i], "--volume=", 9)) g_volume = atoi(argv[i] + 9);
        else if (!strncmp(argv[i], "--rect=", 7)) {
            sscanf(argv[i] + 7, "%d,%d,%d,%d", &g_rect[0], &g_rect[1], &g_rect[2], &g_rect[3]);
            g_has_rect = 1;
        }
    }
    WNDCLASSA wc = {0}; wc.lpfnWndProc = wndproc; wc.hInstance = GetModuleHandle(NULL);
    wc.lpszClassName = "WinBoxVlcChild"; wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    RegisterClassA(&wc);
    int x = g_has_rect ? g_rect[0] : 0, y = g_has_rect ? g_rect[1] : 0;
    int w = g_has_rect ? g_rect[2] : 882, h = g_has_rect ? g_rect[3] : 496;
    g_child = CreateWindowExA(WS_EX_NOACTIVATE, wc.lpszClassName, "",
        WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS, x, y, w, h, g_parent, NULL, wc.hInstance, NULL);
    if (!g_child) { logmsg("child window failed"); return 1; }
    SetWindowPos(g_child, HWND_TOP, x, y, w, h, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    char b[256]; snprintf(b, sizeof(b), "embedded as child window rect %d,%d %dx%d", x, y, w, h); logmsg(b);

    const char *vlc_args[] = {"--no-video-title-show", "--avcodec-hw=d3d11va",
        "--network-caching=3000", "--live-caching=3000", "--clock-jitter=0",
        "--clock-synchro=0", "--quiet"};
    g_vlc = libvlc_new(sizeof(vlc_args) / sizeof(*vlc_args), vlc_args);
    if (!g_vlc) { logmsg("libvlc_new failed"); return 1; }
    g_mp = libvlc_media_player_new(g_vlc);
    libvlc_media_player_set_hwnd(g_mp, g_child);
    logmsg("libvlc ready, hw=d3d11va");

    CreateThread(NULL, 0, pipe_thread, pipe_name, 0, NULL);
    MSG msg; DWORD last_state = 0;
    for (;;) {
        while (PeekMessage(&msg, NULL, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessage(&msg); }
        if (GetTickCount() - last_state >= 200) { last_state = GetTickCount(); send_state(); }
        static DWORD last_stats = 0;
        if (g_mp && GetTickCount() - last_stats >= 5000) {
            last_stats = GetTickCount();
            libvlc_media_t *m = libvlc_media_player_get_media(g_mp);
            if (m) {
                libvlc_media_stats_t st;
                if (libvlc_media_get_stats(m, &st)) {
                    char sb[512];
                    snprintf(sb, sizeof(sb),
                      "stats in %.0fKB/s demux %.0fKB/s read %lldKB displayed %d dropped %d lostA %d",
                      st.f_input_bitrate * 1000, st.f_demux_bitrate * 1000,
                      (long long)(st.i_read_bytes / 1024),
                      st.i_displayed_pictures, st.i_lost_pictures, st.i_lost_abuffers);
                    logmsg(sb);
                }
                libvlc_media_release(m);
            }
        }
        Sleep(5);
    }
}
