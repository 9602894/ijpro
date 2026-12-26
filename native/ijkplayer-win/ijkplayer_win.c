/*
 * ijkplayer_win.c - ijkplayer architecture, Windows native kernel for live streams.
 *
 * ijkplayer (Bilibili) has no official Windows build; its core (ijkmedia) is a
 * fork of ffplay: demux thread -> packet queues -> decode threads -> frame
 * queues -> audio-clock A/V sync -> framedrop -> packet-buffering states.
 * This program re-implements that architecture on modern FFmpeg (>= 6.0) +
 * SDL2 for Windows, so the Electron live page can use an ijkplayer-style
 * kernel instead of mpv. VOD playback is untouched (still mpv).
 *
 * Embedding: Electron creates a transparent player BrowserWindow and passes
 * its HWND via --wid. SDL_CreateWindowFrom wraps that HWND; the video is
 * rendered into it and the HTML overlay (controls) draws above, exactly like
 * the existing mpv --wid embedding.
 *
 * Control: named pipe, JSON lines (UTF-8). This process is the pipe server;
 * Electron connects and sends commands. See README.md for the protocol.
 *
 * Correspondence with harlanc/ijkplayer-windows (the 2018 Windows port of
 * ijkplayer 0.8.8, FFmpeg n3.4 era) - same layering, modern implementation:
 *   ijkmedia/ijkplayer/windows/ijkplayer_win.c  ijkmp_windows_create()
 *       -> main() + player_start_url() here (create player, attach vout/aout)
 *   ijkmedia/ijkplayer/ff_ffplay.c              demux/decode/sync core
 *       -> demux_thread / video_decode_thread / audio_decode_thread /
 *          display_step() here, on the modern avcodec send/receive API
 *   ijkmedia/ijkplayer/windows/pipeline/ffpipeline_windows.c
 *       -> open_decoder() here (pipeline node choice: d3d11va hw vs software,
 *          the Windows counterpart of the Android MediaCodec node)
 *   ijkmedia/ijksdl/windows/ijksdl_vout_win_nativewindows.c (EGL/GLES2)
 *       -> render_frame() here (SDL renderer + IYUV texture into the HWND;
 *          SDL_VoutWindows_SetWindowsSurface(hwnd) == --wid)
 *   ijkmedia/ijksdl/windows/ijksdl_aout_win_openal.c (OpenAL)
 *       -> audio_callback() here (SDL audio device, same pull model)
 *   FFP_MSG_* message loop (ijkmp_get_msg)
 *       -> named-pipe JSON state events (send_state), consumed by Electron
 *   ijkmp_set_data_source / ijkmp_prepare_async / ijkmp_start / ijkmp_pause
 *       -> the ijkmp_* wrappers below, driven by pipe commands
 * The 2018 port itself is not compiled: it needs FFmpeg 3.4-era APIs
 * (avcodec_decode_video2, removed long ago), ANGLE EGL/GLES2 and OpenAL
 * binaries, and an autotools/MinGW build with no releases or instructions.
 * Rebuilding that stack today would ship a 2018 codec/TLS surface; this
 * file keeps the architecture and options, on maintained FFmpeg + SDL2.
 *
 * ijkplayer-style options used here (names match ijkplayer/TVBox configs):
 *   framedrop=1            drop late video frames instead of delaying audio
 *   packet-buffering=1     pause output while the packet cache is too thin,
 *                          resume after ~3 s of cache (initial prebuffer too)
 *   max-buffer-size        packet queues capped at ~64 MB total (backpressure)
 *   infbuf (partial)       demux keeps reading ahead until the byte cap
 *   reconnect              FFmpeg http reconnect; reconnect_streamed is only
 *                          enabled for TS/FLV style streamed connections,
 *                          never for HLS (segments are finite files; treating
 *                          each segment end as a drop causes seconds of stall)
 *   skip_loop_filter=16    skip loop filter on bidir frames (CPU saving)
 *   analyzeduration/probesize  small values for fast live startup
 *   mediacodec (Android) -> d3d11va hardware decode on Windows, soft fallback
 */

#define SDL_MAIN_HANDLED
#include <SDL.h>  /* SDL2 VC package: include/SDL.h (not SDL2/SDL.h) */

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavformat/avio.h>
#include <libavutil/avutil.h>
#include <libavutil/channel_layout.h>
#include <libavutil/hwcontext.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libavutil/time.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#define strncasecmp _strnicmp
#define strtok_r strtok_s
#else
#include <strings.h>
typedef void *HWND; /* syntax-check stub on non-Windows */
#endif

#define LOGI(...) do { fprintf(stderr, "[ijk] " __VA_ARGS__); fputc('\n', stderr); fflush(stderr); } while (0)
#define LOGW(...) do { fprintf(stderr, "[ijk] WARN " __VA_ARGS__); fputc('\n', stderr); fflush(stderr); } while (0)
#define LOGE(...) do { fprintf(stderr, "[ijk] ERROR " __VA_ARGS__); fputc('\n', stderr); fflush(stderr); } while (0)

#define AUDIO_SAMPLE_RATE 48000
#define AUDIO_CHANNELS 2
#define AUDIO_BYTES_PER_SEC (AUDIO_SAMPLE_RATE * AUDIO_CHANNELS * 2) /* S16 */
#define PACKET_QUEUE_MAX_BYTES (64 * 1024 * 1024) /* infbuf=1 (ku9 profile) */ /* max-buffer-size */
#define VIDEO_FRAME_QUEUE_MAX 24
#define PREBUFFER_SECONDS 2.5   /* packet-buffering: initial cache target */
#define REBUFFER_SECONDS 2.0    /* packet-buffering: resume threshold */
#define MAX_RECONNECT_FAILURES 6

/* ------------------------------------------------------------------ */
/* Packet queue (demux -> decoder), byte-capped for backpressure      */
/* ------------------------------------------------------------------ */

typedef struct PacketNode {
    AVPacket *pkt;
    struct PacketNode *next;
} PacketNode;

typedef struct PacketQueue {
    PacketNode *head, *tail;
    int nb_packets;
    int64_t bytes;
    double duration; /* sum of packet durations, seconds */
    int abort;
    SDL_mutex *mutex;
    SDL_cond *cond;
} PacketQueue;

static void packet_queue_init(PacketQueue *q)
{
    memset(q, 0, sizeof(*q));
    q->mutex = SDL_CreateMutex();
    q->cond = SDL_CreateCond();
}

static void packet_queue_flush(PacketQueue *q)
{
    SDL_LockMutex(q->mutex);
    PacketNode *n = q->head;
    while (n) {
        PacketNode *next = n->next;
        av_packet_free(&n->pkt);
        free(n);
        n = next;
    }
    q->head = q->tail = NULL;
    q->nb_packets = 0;
    q->bytes = 0;
    q->duration = 0;
    SDL_UnlockMutex(q->mutex);
}

static void packet_queue_destroy(PacketQueue *q)
{
    packet_queue_flush(q);
    SDL_DestroyCond(q->cond);
    SDL_DestroyMutex(q->mutex);
}

static void packet_queue_abort(PacketQueue *q)
{
    SDL_LockMutex(q->mutex);
    q->abort = 1;
    SDL_CondBroadcast(q->cond);
    SDL_UnlockMutex(q->mutex);
}

/* Takes ownership of pkt on success. Returns -1 if aborted (caller frees). */
static int packet_queue_push(PacketQueue *q, AVPacket *pkt, double pkt_duration)
{
    PacketNode *node = (PacketNode *)malloc(sizeof(PacketNode));
    if (!node)
        return -1;
    node->pkt = pkt;
    node->next = NULL;
    SDL_LockMutex(q->mutex);
    if (q->abort) {
        SDL_UnlockMutex(q->mutex);
        free(node);
        return -1;
    }
    if (q->tail)
        q->tail->next = node;
    else
        q->head = node;
    q->tail = node;
    q->nb_packets++;
    q->bytes += pkt->size;
    q->duration += pkt_duration;
    SDL_CondSignal(q->cond);
    SDL_UnlockMutex(q->mutex);
    return 0;
}

/* Blocking pop. Returns 1 with packet, -1 on abort. pkt_duration may be NULL. */
static int packet_queue_pop(PacketQueue *q, AVPacket **out, double *pkt_duration, AVRational tb)
{
    SDL_LockMutex(q->mutex);
    for (;;) {
        if (q->abort) {
            SDL_UnlockMutex(q->mutex);
            return -1;
        }
        PacketNode *node = q->head;
        if (node) {
            q->head = node->next;
            if (!q->head)
                q->tail = NULL;
            q->nb_packets--;
            q->bytes -= node->pkt->size;
            double d = node->pkt->duration > 0 ? node->pkt->duration * av_q2d(tb) : 0;
            q->duration -= d;
            if (q->duration < 0)
                q->duration = 0;
            if (pkt_duration)
                *pkt_duration = d;
            *out = node->pkt;
            free(node);
            SDL_UnlockMutex(q->mutex);
            return 1;
        }
        SDL_CondWait(q->cond, q->mutex);
    }
}

static int64_t packet_queue_bytes(PacketQueue *q)
{
    SDL_LockMutex(q->mutex);
    int64_t b = q->bytes;
    SDL_UnlockMutex(q->mutex);
    return b;
}

/* ------------------------------------------------------------------ */
/* Video frame queue (decoder -> renderer)                            */
/* ------------------------------------------------------------------ */

typedef struct VideoFrame {
    AVFrame *frame; /* YUV420P, owned */
    double pts;     /* seconds */
} VideoFrame;

typedef struct FrameQueue {
    VideoFrame frames[VIDEO_FRAME_QUEUE_MAX];
    int rindex, windex, size;
    int abort;
    SDL_mutex *mutex;
    SDL_cond *cond;
} FrameQueue;

static void frame_queue_init(FrameQueue *q)
{
    memset(q, 0, sizeof(*q));
    q->mutex = SDL_CreateMutex();
    q->cond = SDL_CreateCond();
}

static void frame_queue_flush(FrameQueue *q)
{
    SDL_LockMutex(q->mutex);
    for (int i = 0; i < VIDEO_FRAME_QUEUE_MAX; i++)
        av_frame_free(&q->frames[i].frame);
    q->rindex = q->windex = q->size = 0;
    SDL_UnlockMutex(q->mutex);
}

static void frame_queue_destroy(FrameQueue *q)
{
    frame_queue_flush(q);
    SDL_DestroyCond(q->cond);
    SDL_DestroyMutex(q->mutex);
}

static void frame_queue_abort(FrameQueue *q)
{
    SDL_LockMutex(q->mutex);
    q->abort = 1;
    SDL_CondBroadcast(q->cond);
    SDL_UnlockMutex(q->mutex);
}

/* Blocking push; takes ownership on success. */
static int frame_queue_push(FrameQueue *q, AVFrame *frame, double pts)
{
    SDL_LockMutex(q->mutex);
    while (q->size >= VIDEO_FRAME_QUEUE_MAX && !q->abort)
        SDL_CondWait(q->cond, q->mutex);
    if (q->abort) {
        SDL_UnlockMutex(q->mutex);
        return -1;
    }
    q->frames[q->windex].frame = frame;
    q->frames[q->windex].pts = pts;
    q->windex = (q->windex + 1) % VIDEO_FRAME_QUEUE_MAX;
    q->size++;
    SDL_CondSignal(q->cond);
    SDL_UnlockMutex(q->mutex);
    return 0;
}

/* Peek head frame without removing. Returns NULL if empty. Caller must not
 * free; valid until frame_queue_pop_head() from the same thread. */
static VideoFrame *frame_queue_peek(FrameQueue *q)
{
    SDL_LockMutex(q->mutex);
    VideoFrame *f = q->size > 0 ? &q->frames[q->rindex] : NULL;
    SDL_UnlockMutex(q->mutex);
    return f;
}

static VideoFrame *frame_queue_peek_next(FrameQueue *q)
{
    SDL_LockMutex(q->mutex);
    VideoFrame *f = q->size > 1 ? &q->frames[(q->rindex + 1) % VIDEO_FRAME_QUEUE_MAX] : NULL;
    SDL_UnlockMutex(q->mutex);
    return f;
}

static void frame_queue_pop_head(FrameQueue *q)
{
    SDL_LockMutex(q->mutex);
    if (q->size > 0) {
        av_frame_free(&q->frames[q->rindex].frame);
        q->rindex = (q->rindex + 1) % VIDEO_FRAME_QUEUE_MAX;
        q->size--;
        SDL_CondSignal(q->cond);
    }
    SDL_UnlockMutex(q->mutex);
}

static int frame_queue_size(FrameQueue *q)
{
    SDL_LockMutex(q->mutex);
    int s = q->size;
    SDL_UnlockMutex(q->mutex);
    return s;
}

/* ------------------------------------------------------------------ */
/* Audio PCM queue (decoder -> SDL audio callback), S16 stereo 48 kHz */
/* ------------------------------------------------------------------ */

typedef struct AudioChunk {
    uint8_t *data;
    int size;   /* bytes */
    int offset; /* consumed bytes */
    double pts; /* pts of first sample, seconds */
    struct AudioChunk *next;
} AudioChunk;

typedef struct AudioQueue {
    AudioChunk *head, *tail;
    int64_t bytes;
    int abort;
    SDL_mutex *mutex;
} AudioQueue;

static void audio_queue_init(AudioQueue *q)
{
    memset(q, 0, sizeof(*q));
    q->mutex = SDL_CreateMutex();
}

static void audio_queue_flush(AudioQueue *q)
{
    SDL_LockMutex(q->mutex);
    AudioChunk *c = q->head;
    while (c) {
        AudioChunk *next = c->next;
        free(c->data);
        free(c);
        c = next;
    }
    q->head = q->tail = NULL;
    q->bytes = 0;
    SDL_UnlockMutex(q->mutex);
}

static void audio_queue_destroy(AudioQueue *q)
{
    audio_queue_flush(q);
    SDL_DestroyMutex(q->mutex);
}

static int audio_queue_push(AudioQueue *q, uint8_t *data, int size, double pts)
{
    AudioChunk *c = (AudioChunk *)calloc(1, sizeof(AudioChunk));
    if (!c) {
        free(data);
        return -1;
    }
    c->data = data;
    c->size = size;
    c->pts = pts;
    SDL_LockMutex(q->mutex);
    if (q->abort) {
        SDL_UnlockMutex(q->mutex);
        free(data);
        free(c);
        return -1;
    }
    if (q->tail)
        q->tail->next = c;
    else
        q->head = c;
    q->tail = c;
    q->bytes += size;
    SDL_UnlockMutex(q->mutex);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Player / session state                                             */
/* ------------------------------------------------------------------ */

typedef struct Session Session;

typedef struct Player {
    /* config */
    uintptr_t wid;
    char pipe_name[256];
    char user_agent[512];
    char referer[1024];

    /* command state (written by pipe thread, read by main loop) */
    SDL_mutex *cmd_mutex;
    char pending_url[4096];
    int has_pending_url;
    volatile int quit;
    volatile int user_paused;
    volatile double volume; /* 0..1 */
    char fit[16];

    /* playback state (main loop + threads) */
    Session *session;
    volatile int buffering;
    volatile int loaded;
    volatile int playback_started;
    char error[256];
    int video_w, video_h;
    double current_time; /* last displayed pts, seconds; -1 unknown */
    int reconnect_failures;
    int64_t restart_at_ms; /* 0 = no restart scheduled */
    char current_url[4096];

    /* audio clock: pts of the sample currently leaving the speakers */
    SDL_mutex *clock_mutex;
    double audio_clock;      /* seconds, -1 unknown */
    double clock_offset;     /* A/V pts epoch rebase (some TS sources) */
    long frames_rendered;
    long frames_decoded;
    long render_ms_max;
    int64_t audio_clock_wall_ms;
    double wall_clock_start; /* for streams without audio */
    int64_t wall_clock_start_ms;

    /* cache speed estimate */
    int64_t bytes_read_total;
    int64_t bytes_read_mark;
    int64_t bytes_read_mark_ms;
    double cache_kbps;

    /* SDL objects (main thread) */
    SDL_Window *window;
#ifdef _WIN32
    HWND parent_hwnd; /* host window (--wid), NULL in standalone mode */
    HWND child_hwnd;  /* our WS_CHILD surface inside the host window */
    int has_rect;     /* embedded in main window at rect (above Chromium) */
    volatile int rect_x, rect_y, rect_w, rect_h;
#endif
    SDL_Renderer *renderer;
    SDL_Texture *texture;
    int texture_w, texture_h, texture_fmt;
    SDL_AudioDeviceID audio_dev;

    /* pipe output */
    SDL_mutex *pipe_write_mutex;
#ifdef _WIN32
    HANDLE pipe_handle;
    volatile int pipe_connected;
#endif
} Player;

struct Session {
    Player *player;
    char url[4096];
    volatile int abort;
    volatile int demux_eof;    /* EOF or read error: main loop may reconnect */
    volatile int open_failed;
    char open_error[256];

    AVFormatContext *fmt;
    struct HlsInput *hls;   /* parallel HLS fetcher (HLS only) */
    AVIOContext *avio;      /* custom IO over the fetcher */
    int video_stream, audio_stream;
    AVCodecContext *vdec, *adec;
    AVBufferRef *hw_device_ctx;
    int hw_decode;
    struct SwsContext *sws;
    SwrContext *swr;

    PacketQueue videoq, audioq;
    FrameQueue frameq;
    AudioQueue audio_pcm;

    SDL_Thread *demux_thread, *vdec_thread, *adec_thread;
    int threads_started;

    volatile double last_read_pts; /* max video pts read by demux, seconds */
    double first_pts;              /* pts base of this session */
    int has_first_pts;
};

static int64_t now_ms(void)
{
    return (int64_t)av_gettime_relative() / 1000;
}

static void set_error(Player *p, const char *msg)
{
    if (msg && *msg)
        snprintf(p->error, sizeof(p->error), "%s", msg);
    else
        p->error[0] = '\0';
}

/* Master clock in stream-pts seconds, or -1 when unknown. */
static double master_clock(Player *p, Session *s)
{
    (void)s;
    if (p->wall_clock_start_ms == 0)
        return -1;
    if (p->user_paused || p->buffering)
        return p->wall_clock_start;
    return p->wall_clock_start + (double)(now_ms() - p->wall_clock_start_ms) / 1000.0;
}

static void reset_clocks(Player *p)
{
    SDL_LockMutex(p->clock_mutex);
    p->audio_clock = -1;
    p->wall_clock_start_ms = 0;
    p->clock_offset = 0;
    p->audio_clock_wall_ms = now_ms();
    SDL_UnlockMutex(p->clock_mutex);
    p->wall_clock_start = -1;
    p->wall_clock_start_ms = 0;
    p->current_time = -1;
}

/* Cache ahead of the play head, seconds (demux read pts - current time). */
static double cache_time(Player *p, Session *s)
{
    if (!s || s->last_read_pts < 0)
        return -1;
    double cur = p->current_time >= 0 ? p->current_time : s->first_pts;
    double ahead = s->last_read_pts - cur;
    if (ahead < 0)
        ahead = 0;
    /* Some sources have useless packet pts; queued duration is a floor. */
    SDL_LockMutex(s->videoq.mutex);
    double qdur = s->videoq.duration;
    SDL_UnlockMutex(s->videoq.mutex);
    return ahead > qdur ? ahead : qdur;
}

static int url_is_hls(const char *url)
{
    const char *q = strchr(url, '?');
    size_t len = q ? (size_t)(q - url) : strlen(url);
    return len >= 5 && strncasecmp(url + len - 5, ".m3u8", 5) == 0;
}

/* ------------------------------------------------------------------ */
/* Minimal JSON helpers for the pipe protocol                         */
/* ------------------------------------------------------------------ */

/* Extract a JSON string field value, unescaping into out. Returns 1 if found. */
static int json_get_string(const char *json, const char *key, char *out, size_t out_size)
{
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(json, pat);
    if (!p)
        return 0;
    p += strlen(pat);
    while (*p && (*p == ' ' || *p == '\t' || *p == ':'))
        p++;
    if (*p != '"')
        return 0;
    p++;
    size_t n = 0;
    while (*p && *p != '"') {
        char c = *p++;
        if (c == '\\' && *p) {
            char e = *p++;
            switch (e) {
            case 'n': c = '\n'; break;
            case 't': c = '\t'; break;
            case 'r': c = '\r'; break;
            case 'u': {
                /* \uXXXX: decode BMP to UTF-8 (surrogates become '?') */
                unsigned code = 0;
                int ok = 1;
                for (int i = 0; i < 4; i++) {
                    char h = p[i];
                    code <<= 4;
                    if (h >= '0' && h <= '9') code += (unsigned)(h - '0');
                    else if (h >= 'a' && h <= 'f') code += (unsigned)(h - 'a' + 10);
                    else if (h >= 'A' && h <= 'F') code += (unsigned)(h - 'A' + 10);
                    else { ok = 0; break; }
                }
                if (ok) {
                    p += 4;
                    if (code < 0x80) {
                        if (n + 1 < out_size) out[n++] = (char)code;
                    } else if (code < 0x800) {
                        if (n + 2 < out_size) {
                            out[n++] = (char)(0xC0 | (code >> 6));
                            out[n++] = (char)(0x80 | (code & 0x3F));
                        }
                    } else if (code >= 0xD800 && code <= 0xDFFF) {
                        if (n + 1 < out_size) out[n++] = '?';
                    } else {
                        if (n + 3 < out_size) {
                            out[n++] = (char)(0xE0 | (code >> 12));
                            out[n++] = (char)(0x80 | ((code >> 6) & 0x3F));
                            out[n++] = (char)(0x80 | (code & 0x3F));
                        }
                    }
                    continue;
                }
                c = 'u';
                break;
            }
            default: c = e; break; /* \" \\ \/ etc. */
            }
        }
        if (n + 1 < out_size)
            out[n++] = c;
    }
    out[n] = '\0';
    return 1;
}

static int json_get_double(const char *json, const char *key, double *out)
{
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    const char *p = strstr(json, pat);
    if (!p)
        return 0;
    p += strlen(pat);
    while (*p && (*p == ' ' || *p == '\t' || *p == ':'))
        p++;
    char *end = NULL;
    double v = strtod(p, &end);
    if (end == p)
        return 0;
    *out = v;
    return 1;
}

static void json_escape(const char *in, char *out, size_t out_size)
{
    size_t n = 0;
    for (const char *p = in; *p && n + 2 < out_size; p++) {
        unsigned char c = (unsigned char)*p;
        if (c == '"' || c == '\\') {
            out[n++] = '\\';
            out[n++] = (char)c;
        } else if (c < 0x20) {
            if (n + 6 < out_size)
                n += (size_t)snprintf(out + n, out_size - n, "\\u%04x", c);
        } else {
            out[n++] = (char)c;
        }
    }
    out[n] = '\0';
}

/* Send one line to Electron through the pipe (or stdout when no pipe). */
static void pipe_send_line(Player *p, const char *line)
{
    SDL_LockMutex(p->pipe_write_mutex);
#ifdef _WIN32
    if (p->pipe_handle && p->pipe_handle != INVALID_HANDLE_VALUE && p->pipe_connected) {
        DWORD written = 0;
        WriteFile(p->pipe_handle, line, (DWORD)strlen(line), &written, NULL);
        WriteFile(p->pipe_handle, "\n", 1, &written, NULL);
    }
#else
    (void)p;
    fputs(line, stdout);
    fputc('\n', stdout);
    fflush(stdout);
#endif
    SDL_UnlockMutex(p->pipe_write_mutex);
}

static void send_state(Player *p)
{
    Session *s = p->session;
    double ct = s ? cache_time(p, s) : -1;
    char err_esc[512];
    json_escape(p->error, err_esc, sizeof(err_esc));
    char line[1024];
    char time_buf[32], cache_buf[32];
    if (p->current_time >= 0)
        snprintf(time_buf, sizeof(time_buf), "%.3f", p->current_time);
    else
        snprintf(time_buf, sizeof(time_buf), "null");
    if (ct >= 0)
        snprintf(cache_buf, sizeof(cache_buf), "%.3f", ct);
    else
        snprintf(cache_buf, sizeof(cache_buf), "null");
    snprintf(line, sizeof(line),
             "{\"event\":\"state\",\"time\":%s,\"duration\":null,"
             "\"paused\":%s,\"buffering\":%s,\"loaded\":%s,\"live\":true,"
             "\"playbackStarted\":%s,\"error\":%s%s%s,"
             "\"videoW\":%d,\"videoH\":%d,\"cacheKbps\":%.1f,"
             "\"cacheTime\":%s,\"exited\":false}",
             time_buf,
             p->user_paused ? "true" : "false",
             p->buffering ? "true" : "false",
             p->loaded ? "true" : "false",
             p->playback_started ? "true" : "false",
             p->error[0] ? "\"" : "null", err_esc, p->error[0] ? "\"" : "",
             p->video_w, p->video_h, p->cache_kbps, cache_buf);
    pipe_send_line(p, line);
}

/* ------------------------------------------------------------------ */
/* ijkmp_* control surface (counterpart of ijkplayer.c public API)    */
/* ------------------------------------------------------------------ */

/* ijkmp_set_data_source + ijkmp_prepare_async: queue a URL for the main
 * loop, which tears down the old session and starts a new one. */
static void ijkmp_set_data_source(Player *p, const char *url)
{
    SDL_LockMutex(p->cmd_mutex);
    snprintf(p->pending_url, sizeof(p->pending_url), "%s", url);
    p->has_pending_url = 1;
    SDL_UnlockMutex(p->cmd_mutex);
}

static void ijkmp_start(Player *p) { p->user_paused = 0; }
static void ijkmp_pause(Player *p) { p->user_paused = 1; }

static void ijkmp_set_volume(Player *p, double volume)
{
    p->volume = volume < 0 ? 0 : (volume > 1 ? 1 : volume);
}

/* ijkmp_set_option: string options understood by this kernel ("fit"). */
static void ijkmp_set_option(Player *p, const char *name, const char *value)
{
    if (strcmp(name, "fit") == 0) {
        SDL_LockMutex(p->cmd_mutex);
        snprintf(p->fit, sizeof(p->fit), "%s", value);
        SDL_UnlockMutex(p->cmd_mutex);
    } else {
        LOGW("ijkmp_set_option: unknown option %s", name);
    }
}

/* Handle one inbound command line. Called from the pipe thread. */
static void handle_command(Player *p, const char *line)
{
    char cmd[32] = {0};
    if (!json_get_string(line, "cmd", cmd, sizeof(cmd)))
        return;
    if (strcmp(cmd, "loadfile") == 0) {
        char url[4096] = {0};
        if (json_get_string(line, "url", url, sizeof(url)) && url[0]) {
            ijkmp_set_data_source(p, url);
            LOGI("loadfile: %.160s", url);
        }
    } else if (strcmp(cmd, "play") == 0) {
        ijkmp_start(p);
    } else if (strcmp(cmd, "pause") == 0) {
        ijkmp_pause(p);
    } else if (strcmp(cmd, "volume") == 0) {
        double v;
        if (json_get_double(line, "value", &v))
            ijkmp_set_volume(p, v);
    } else if (strcmp(cmd, "fit") == 0) {
        char fit[16] = {0};
        if (json_get_string(line, "value", fit, sizeof(fit)))
            ijkmp_set_option(p, "fit", fit);
    } else if (strcmp(cmd, "rect") == 0) {
        double x, y, w, h;
        if (json_get_double(line, "x", &x) && json_get_double(line, "y", &y) &&
            json_get_double(line, "w", &w) && json_get_double(line, "h", &h)) {
            p->rect_x = (int)x; p->rect_y = (int)y;
            p->rect_w = (int)w; p->rect_h = (int)h;
            p->has_rect = 1;
        }
    } else if (strcmp(cmd, "quit") == 0) {
        /* Exit immediately: joining demux/decode threads blocked in
         * network reads hung shutdown and kept audio playing after
         * the live page closed. OS reclaims everything. */
        if (p->audio_dev)
            SDL_PauseAudioDevice(p->audio_dev, 1);
        _exit(0);
    } else {
        LOGW("unknown cmd: %s", cmd);
    }
}

/* ------------------------------------------------------------------ */
/* Named pipe server (Electron connects as client)                    */
/* ------------------------------------------------------------------ */

#ifdef _WIN32
static int pipe_thread(void *arg)
{
    Player *p = (Player *)arg;
    HANDLE pipe = CreateNamedPipeA(
        p->pipe_name,
        PIPE_ACCESS_DUPLEX,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
        1, 65536, 65536, 0, NULL);
    if (pipe == INVALID_HANDLE_VALUE) {
        LOGE("CreateNamedPipe failed: %lu", GetLastError());
        return -1;
    }
    p->pipe_handle = pipe;
    LOGI("pipe listening: %s", p->pipe_name);
    BOOL ok = ConnectNamedPipe(pipe, NULL);
    if (!ok && GetLastError() != ERROR_PIPE_CONNECTED) {
        LOGE("ConnectNamedPipe failed: %lu", GetLastError());
        return -1;
    }
    p->pipe_connected = 1;
    LOGI("pipe connected");
    send_state(p);

    char buf[8192];
    char line[8192];
    size_t line_len = 0;
    while (!p->quit) {
        DWORD read = 0;
        BOOL r = ReadFile(pipe, buf, sizeof(buf), &read, NULL);
        if (!r || read == 0) {
            LOGI("pipe disconnected, exiting");
            _exit(0);
        }
        for (DWORD i = 0; i < read; i++) {
            char c = buf[i];
            if (c == '\n') {
                line[line_len] = '\0';
                if (line_len > 0)
                    handle_command(p, line);
                line_len = 0;
            } else if (c != '\r' && line_len + 1 < sizeof(line)) {
                line[line_len++] = c;
            }
        }
    }
    p->pipe_connected = 0;
    p->quit = 1; /* Electron gone -> do not linger as an orphan */
    return 0;
}
#else
/* Non-Windows stub: commands from stdin, state to stdout (syntax check/dev). */
static int pipe_thread(void *arg)
{
    Player *p = (Player *)arg;
    char line[8192];
    while (!p->quit && fgets(line, sizeof(line), stdin))
        handle_command(p, line);
    p->quit = 1;
    return 0;
}
#endif

/* ------------------------------------------------------------------ */
/* Stream open (demux setup)                                          */
/* ------------------------------------------------------------------ */

static int interrupt_cb(void *opaque)
{
    Session *s = (Session *)opaque;
    return s->abort || s->player->quit;
}

#ifdef _WIN32
static enum AVPixelFormat get_hw_format(AVCodecContext *ctx, const enum AVPixelFormat *pix_fmts)
{
    (void)ctx;
    for (const enum AVPixelFormat *p = pix_fmts; *p != AV_PIX_FMT_NONE; p++) {
        if (*p == AV_PIX_FMT_D3D11)
            return *p;
    }
    LOGW("d3d11va format not offered, falling back to software decode");
    return pix_fmts[0];
}
#endif

static AVCodecContext *open_decoder(Session *s, int stream_index, int is_video)
{
    AVStream *st = s->fmt->streams[stream_index];
    const AVCodec *codec = avcodec_find_decoder(st->codecpar->codec_id);
    if (!codec) {
        LOGE("no decoder for codec %d", (int)st->codecpar->codec_id);
        return NULL;
    }
    AVCodecContext *ctx = avcodec_alloc_context3(codec);
    if (!ctx)
        return NULL;
    if (avcodec_parameters_to_context(ctx, st->codecpar) < 0) {
        avcodec_free_context(&ctx);
        return NULL;
    }
    ctx->thread_count = 0; /* auto */
    if (is_video) {
        /* ijkplayer skip_loop_filter: skip loop filter on bidir frames */
        av_opt_set_int(ctx, "skip_loop_filter", 48, 0); /* tvbox09081 profile */
#ifdef _WIN32
        /* mediacodec equivalent: d3d11va; any failure -> software decode */
        AVBufferRef *hw = NULL;
        if (av_hwdevice_ctx_create(&hw, AV_HWDEVICE_TYPE_D3D11VA, NULL, NULL, 0) == 0) {
            ctx->thread_count = 1;
            ctx->hw_device_ctx = av_buffer_ref(hw);
            ctx->get_format = get_hw_format;
            s->hw_device_ctx = hw;
            s->hw_decode = 1;
            LOGI("d3d11va hardware decode enabled");
        } else {
            LOGW("d3d11va unavailable, software decode");
        }
#endif
    }
    if (avcodec_open2(ctx, codec, NULL) < 0) {
        if (is_video && s->hw_decode) {
            /* retry once in software */
            LOGW("hardware decoder open failed, retrying software");
            avcodec_free_context(&ctx);
            av_buffer_unref(&s->hw_device_ctx);
            s->hw_decode = 0;
            ctx = avcodec_alloc_context3(codec);
            if (!ctx)
                return NULL;
            avcodec_parameters_to_context(ctx, st->codecpar);
            ctx->thread_count = 0;
            av_opt_set_int(ctx, "skip_loop_filter", 48, 0); /* tvbox09081 profile */
            if (avcodec_open2(ctx, codec, NULL) < 0) {
                avcodec_free_context(&ctx);
                return NULL;
            }
            return ctx;
        }
        avcodec_free_context(&ctx);
        return NULL;
    }
    return ctx;
}

/* ------------------------------------------------------------------ */
/* Parallel HLS segment fetcher                                       */
/*                                                                    */
/* Many live CDNs throttle each TCP connection (measured on a real    */
/* source: ~66 KB/s single connection vs ~485 KB/s over 5 parallel),  */
/* while the stream itself is 1080p50 at ~8.9 Mbps. FFmpeg's HLS     */
/* demuxer downloads segments sequentially on one connection and can  */
/* never keep up. So for HLS we fetch the playlist ourselves and      */
/* download segments with several workers in parallel, serving the    */
/* concatenated TS bytes to libavformat through a custom AVIO.        */
/* ------------------------------------------------------------------ */

#define HLS_WORKERS 8
#define HLS_WINDOW 16 /* max segments downloading/queued ahead of reader */

typedef struct HlsSeg {
    char *url;
    uint8_t *buf;
    size_t len, cap;
    int started;
    int done;
    int error;
} HlsSeg;

struct HlsInput {
    Player *player;
    Session *session;
    char playlist_url[4096];
    SDL_mutex *mutex;
    SDL_cond *cond;
    HlsSeg **segs;
    int nsegs, capsegs;
    int64_t read_idx; /* segment index the AVIO reader is consuming */
    size_t read_off;
    volatile int abort;
    int playlist_ok;
    SDL_Thread *playlist_thread;
    SDL_Thread *workers[HLS_WORKERS];
};
typedef struct HlsInput HlsInput;

static char *xstrdup(const char *s)
{
    size_t n = strlen(s) + 1;
    char *r = (char *)malloc(n);
    if (r)
        memcpy(r, s, n);
    return r;
}

/* Resolve a possibly-relative segment URI against the playlist URL. */
static void hls_resolve_url(const char *base, const char *rel, char *out, size_t out_size)
{
    if (strncmp(rel, "http://", 7) == 0 || strncmp(rel, "https://", 8) == 0) {
        snprintf(out, out_size, "%s", rel);
        return;
    }
    const char *scheme_end = strstr(base, "://");
    const char *host = scheme_end ? scheme_end + 3 : base;
    const char *path = strchr(host, '/');
    if (rel[0] == '/' && rel[1] == '/') {
        snprintf(out, out_size, "%.*s:%s", (int)(scheme_end - base), base, rel);
        return;
    }
    if (rel[0] == '/') {
        snprintf(out, out_size, "%.*s%s", (int)((path ? path : host + strlen(host)) - base),
                 base, rel);
        return;
    }
    const char *slash = strrchr(base, '/');
    if (slash)
        snprintf(out, out_size, "%.*s/%s", (int)(slash - base), base, rel);
    else
        snprintf(out, out_size, "%s", rel);
}

/* Download a small text resource (the playlist) via libavformat's AVIO. */
static char *hls_fetch_text(HlsInput *h, const char *url)
{
    Player *p = h->player;
    AVDictionary *opts = NULL;
    av_dict_set(&opts, "rw_timeout", "10000000", 0);
    if (p->user_agent[0])
        av_dict_set(&opts, "user_agent", p->user_agent, 0);
    if (p->referer[0]) {
        char headers[1200];
        snprintf(headers, sizeof(headers), "Referer: %s\r\n", p->referer);
        av_dict_set(&opts, "headers", headers, 0);
    }
    AVIOInterruptCB int_cb = {interrupt_cb, h->session};
    AVIOContext *io = NULL;
    int ret = avio_open2(&io, url, AVIO_FLAG_READ, &int_cb, &opts);
    av_dict_free(&opts);
    if (ret < 0)
        return NULL;
    size_t cap = 65536, len = 0;
    char *buf = (char *)malloc(cap);
    if (!buf) {
        avio_closep(&io);
        return NULL;
    }
    for (;;) {
        if (len + 8192 >= cap) {
            cap *= 2;
            char *nb = (char *)realloc(buf, cap);
            if (!nb) {
                free(buf);
                avio_closep(&io);
                return NULL;
            }
            buf = nb;
        }
        int n = avio_read(io, (unsigned char *)buf + len, 8192);
        if (n <= 0)
            break;
        len += (size_t)n;
        if (len > 4 * 1024 * 1024)
            break;
    }
    avio_closep(&io);
    buf[len] = '\0';
    return buf;
}

static int hls_playlist_thread(void *arg)
{
    HlsInput *h = (HlsInput *)arg;
    while (!h->abort && !h->player->quit) {
        char *text = hls_fetch_text(h, h->playlist_url);
        if (text) {
            SDL_LockMutex(h->mutex);
            char *save = NULL;
            for (char *line = strtok_r(text, "\r\n", &save); line;
                 line = strtok_r(NULL, "\r\n", &save)) {
                while (*line == ' ' || *line == '\t')
                    line++;
                if (!*line || *line == '#')
                    continue;
                char abs_url[4096];
                hls_resolve_url(h->playlist_url, line, abs_url, sizeof(abs_url));
                int known = 0;
                for (int i = 0; i < h->nsegs; i++) {
                    if (h->segs[i] && strcmp(h->segs[i]->url, abs_url) == 0) {
                        known = 1;
                        break;
                    }
                }
                if (known)
                    continue;
                if (h->nsegs >= h->capsegs) {
                    int ncap = h->capsegs ? h->capsegs * 2 : 64;
                    HlsSeg **ns = (HlsSeg **)realloc(h->segs, (size_t)ncap * sizeof(HlsSeg *));
                    if (!ns)
                        break;
                    h->segs = ns;
                    h->capsegs = ncap;
                }
                HlsSeg *seg = (HlsSeg *)calloc(1, sizeof(HlsSeg));
                if (!seg)
                    break;
                seg->url = xstrdup(abs_url);
                h->segs[h->nsegs++] = seg;
            }
            if (!h->playlist_ok && h->nsegs > 0) {
                h->playlist_ok = 1;
                /* Start a few segments behind the edge for prebuffer. */
                h->read_idx = h->nsegs > 3 ? h->nsegs - 3 : 0;
                LOGI("hls parallel: playlist ok, %d segments, start at %lld",
                     h->nsegs, (long long)h->read_idx);
            }
            SDL_CondBroadcast(h->cond);
            SDL_UnlockMutex(h->mutex);
            free(text);
        } else {
            LOGW("hls parallel: playlist fetch failed, retrying");
        }
        for (int i = 0; i < 15 && !h->abort; i++)
            SDL_Delay(100);
    }
    return 0;
}

static int hls_worker_thread(void *arg)
{
    HlsInput *h = (HlsInput *)arg;
    Player *p = h->player;
    while (!h->abort && !p->quit) {
        HlsSeg *seg = NULL;
        SDL_LockMutex(h->mutex);
        for (;;) {
            if (h->abort) {
                SDL_UnlockMutex(h->mutex);
                return 0;
            }
            for (int64_t i = h->read_idx; i < h->nsegs && i < h->read_idx + HLS_WINDOW; i++) {
                if (h->segs[i] && !h->segs[i]->started) {
                    seg = h->segs[i];
                    seg->started = 1;
                    break;
                }
            }
            if (seg)
                break;
            SDL_CondWaitTimeout(h->cond, h->mutex, 500);
        }
        SDL_UnlockMutex(h->mutex);

        AVDictionary *opts = NULL;
        av_dict_set(&opts, "rw_timeout", "20000000", 0);
        if (p->user_agent[0])
            av_dict_set(&opts, "user_agent", p->user_agent, 0);
        if (p->referer[0]) {
            char headers[1200];
            snprintf(headers, sizeof(headers), "Referer: %s\r\n", p->referer);
            av_dict_set(&opts, "headers", headers, 0);
        }
        AVIOInterruptCB int_cb = {interrupt_cb, h->session};
        AVIOContext *io = NULL;
        int ret = avio_open2(&io, seg->url, AVIO_FLAG_READ, &int_cb, &opts);
        av_dict_free(&opts);
        if (ret < 0) {
            char buf[128];
            av_strerror(ret, buf, sizeof(buf));
            LOGW("hls parallel: segment open failed: %s", buf);
            SDL_LockMutex(h->mutex);
            seg->error = 1;
            seg->done = 1;
            SDL_CondBroadcast(h->cond);
            SDL_UnlockMutex(h->mutex);
            continue;
        }
        uint8_t chunk[65536];
        for (;;) {
            int n = avio_read(io, chunk, sizeof(chunk));
            if (n <= 0)
                break;
            SDL_LockMutex(h->mutex);
            if (seg->len + (size_t)n > seg->cap) {
                size_t ncap = seg->cap ? seg->cap : 262144;
                while (ncap < seg->len + (size_t)n)
                    ncap *= 2;
                uint8_t *nb = (uint8_t *)realloc(seg->buf, ncap);
                if (!nb) {
                    seg->error = 1;
                    SDL_CondBroadcast(h->cond);
                    SDL_UnlockMutex(h->mutex);
                    break;
                }
                seg->buf = nb;
                seg->cap = ncap;
            }
            memcpy(seg->buf + seg->len, chunk, (size_t)n);
            seg->len += (size_t)n;
            p->bytes_read_total += n;
            SDL_CondBroadcast(h->cond);
            SDL_UnlockMutex(h->mutex);
            if (h->abort)
                break;
        }
        avio_closep(&io);
        SDL_LockMutex(h->mutex);
        seg->done = 1;
        SDL_CondBroadcast(h->cond);
        SDL_UnlockMutex(h->mutex);
    }
    return 0;
}

/* AVIO read callback: serve concatenated segment bytes in order. */
static int hls_read_packet(void *opaque, uint8_t *buf, int buf_size)
{
    HlsInput *h = (HlsInput *)opaque;
    SDL_LockMutex(h->mutex);
    for (;;) {
        if (h->abort || h->player->quit || h->session->abort) {
            SDL_UnlockMutex(h->mutex);
            return AVERROR_EXIT;
        }
        if (h->read_idx < h->nsegs) {
            HlsSeg *seg = h->segs[h->read_idx];
            if (seg && seg->len > h->read_off) {
                size_t avail = seg->len - h->read_off;
                size_t take = avail < (size_t)buf_size ? avail : (size_t)buf_size;
                memcpy(buf, seg->buf + h->read_off, take);
                h->read_off += take;
                SDL_UnlockMutex(h->mutex);
                return (int)take;
            }
            if (seg && seg->done) {
                /* Segment fully consumed (or failed): move on. */
                free(seg->buf);
                free(seg->url);
                free(seg);
                h->segs[h->read_idx] = NULL;
                h->read_idx++;
                h->read_off = 0;
                SDL_CondBroadcast(h->cond);
                continue;
            }
        }
        SDL_CondWaitTimeout(h->cond, h->mutex, 500);
    }
}

static HlsInput *hls_input_create(Player *p, Session *s, const char *url)
{
    HlsInput *h = (HlsInput *)calloc(1, sizeof(HlsInput));
    if (!h)
        return NULL;
    h->player = p;
    h->session = s;
    snprintf(h->playlist_url, sizeof(h->playlist_url), "%s", url);
    h->mutex = SDL_CreateMutex();
    h->cond = SDL_CreateCond();
    h->playlist_thread = SDL_CreateThread(hls_playlist_thread, "ijk-hls-list", h);
    for (int i = 0; i < HLS_WORKERS; i++)
        h->workers[i] = SDL_CreateThread(hls_worker_thread, "ijk-hls-dl", h);
    return h;
}

static void hls_input_destroy(HlsInput *h)
{
    if (!h)
        return;
    h->abort = 1;
    SDL_LockMutex(h->mutex);
    SDL_CondBroadcast(h->cond);
    SDL_UnlockMutex(h->mutex);
    if (h->playlist_thread)
        SDL_WaitThread(h->playlist_thread, NULL);
    for (int i = 0; i < HLS_WORKERS; i++) {
        if (h->workers[i])
            SDL_WaitThread(h->workers[i], NULL);
    }
    for (int i = 0; i < h->nsegs; i++) {
        if (h->segs[i]) {
            free(h->segs[i]->buf);
            free(h->segs[i]->url);
            free(h->segs[i]);
        }
    }
    free(h->segs);
    SDL_DestroyCond(h->cond);
    SDL_DestroyMutex(h->mutex);
    free(h);
}

static int session_open(Session *s)
{
    Player *p = s->player;
    s->fmt = avformat_alloc_context();
    if (!s->fmt)
        return -1;
    s->fmt->interrupt_callback.callback = interrupt_cb;
    s->fmt->interrupt_callback.opaque = s;

    AVDictionary *opts = NULL;
    /* Live startup: probe less than VOD defaults (ijkplayer analyzeduration) */
    av_dict_set(&opts, "analyzeduration", "1000000", 0);
    av_dict_set(&opts, "probesize", "1048576", 0);
    av_dict_set(&opts, "rw_timeout", "15000000", 0); /* 15 s socket timeout */
    av_dict_set(&opts, "buffer_size", "1048576", 0);
    av_dict_set(&opts, "recv_buffer_size", "4194304", 0);
    av_dict_set(&opts, "tcp_nodelay", "1", 0);
    /* ijkplayer live profile (bilibili/ijkplayer community): */
    av_dict_set(&opts, "fflags", "nobuffer+fastseek", 0);
    av_dict_set(&opts, "flush_packets", "1", 0);
    av_dict_set(&opts, "http-detect-range-support", "0", 0);
    av_dict_set(&opts, "reconnect", "1", 0);
    av_dict_set(&opts, "reconnect_delay_max", "5", 0);
    if (!url_is_hls(s->url)) {
        /* TS/FLV streamed connection: server may close early, reconnect
         * transparently. Never for HLS (see header comment). */
        av_dict_set(&opts, "reconnect_streamed", "1", 0);
        av_dict_set(&opts, "reconnect_at_eof", "1", 0);
    }
    if (p->user_agent[0])
        av_dict_set(&opts, "user_agent", p->user_agent, 0);
    if (p->referer[0]) {
        char headers[1200];
        snprintf(headers, sizeof(headers), "Referer: %s\r\n", p->referer);
        av_dict_set(&opts, "headers", headers, 0);
    }

    int ret;
    if (url_is_hls(s->url)) {
        /* Parallel segment download (see HlsInput above): FFmpeg's own
         * HLS demuxer is single-connection and starves on throttled CDNs. */
        s->hls = hls_input_create(p, s, s->url);
        if (!s->hls) {
            av_dict_free(&opts);
            snprintf(s->open_error, sizeof(s->open_error), "out of memory");
            return -1;
        }
        int64_t deadline = now_ms() + 12000;
        while (!s->hls->playlist_ok && !s->abort && !p->quit && now_ms() < deadline)
            SDL_Delay(50);
        if (!s->hls->playlist_ok) {
            av_dict_free(&opts);
            snprintf(s->open_error, sizeof(s->open_error),
                     "playlist fetch failed (network or 403)");
            LOGE("%s (%.160s)", s->open_error, s->url);
            return -1;
        }
        uint8_t *avio_buf = (uint8_t *)av_malloc(65536);
        s->avio = avio_alloc_context(avio_buf, 65536, 0, s->hls,
                                     hls_read_packet, NULL, NULL);
        if (!s->avio) {
            av_dict_free(&opts);
            snprintf(s->open_error, sizeof(s->open_error), "out of memory");
            return -1;
        }
        s->fmt->pb = s->avio;
        s->fmt->flags |= AVFMT_FLAG_CUSTOM_IO;
        const AVInputFormat *iformat = av_find_input_format("mpegts");
        ret = avformat_open_input(&s->fmt, NULL, iformat, &opts);
    } else {
        ret = avformat_open_input(&s->fmt, s->url, NULL, &opts);
    }
    av_dict_free(&opts);
    if (ret < 0) {
        char buf[256];
        av_strerror(ret, buf, sizeof(buf));
        snprintf(s->open_error, sizeof(s->open_error), "open failed: %s", buf);
        LOGE("%s (%.160s)", s->open_error, s->url);
        return -1;
    }
    if (avformat_find_stream_info(s->fmt, NULL) < 0) {
        snprintf(s->open_error, sizeof(s->open_error), "find_stream_info failed");
        LOGE("%s", s->open_error);
        return -1;
    }
    s->video_stream = av_find_best_stream(s->fmt, AVMEDIA_TYPE_VIDEO, -1, -1, NULL, 0);
    s->audio_stream = av_find_best_stream(s->fmt, AVMEDIA_TYPE_AUDIO, -1, s->video_stream, NULL, 0);
    if (s->audio_stream < 0)
        s->audio_stream = -1;
    if (s->video_stream < 0 && s->audio_stream < 0) {
        snprintf(s->open_error, sizeof(s->open_error), "no audio/video stream");
        LOGE("%s", s->open_error);
        return -1;
    }
    if (s->video_stream >= 0) {
        s->vdec = open_decoder(s, s->video_stream, 1);
        if (!s->vdec) {
            snprintf(s->open_error, sizeof(s->open_error), "video decoder open failed");
            return -1;
        }
        p->video_w = s->vdec->width;
        p->video_h = s->vdec->height;
    }
    if (s->audio_stream >= 0) {
        s->adec = open_decoder(s, s->audio_stream, 0);
        if (!s->adec) {
            LOGW("audio decoder open failed, playing video only");
            s->audio_stream = -1;
        }
    }
    LOGI("opened: video=%d audio=%d %dx%d hw=%d",
         s->video_stream, s->audio_stream, p->video_w, p->video_h, s->hw_decode);
    return 0;
}

/* ------------------------------------------------------------------ */
/* ff_ffplay core: demux / decode threads                             */
/* ------------------------------------------------------------------ */

static int demux_thread(void *arg)
{
    Session *s = (Session *)arg;
    Player *p = s->player;
    if (session_open(s) < 0) {
        s->open_failed = 1;
        s->demux_eof = 1;
        /* Surface the reason now instead of spinning on "buffering"
         * through minutes of silent reconnect backoff. */
        set_error(p, s->open_error[0] ? s->open_error : "open failed");
        send_state(p);
        return -1;
    }
    p->loaded = 1;
    set_error(p, NULL);

    while (!s->abort && !p->quit) {
        /* Backpressure: packet queues full -> stop reading (infbuf cap) */
        int64_t queued = packet_queue_bytes(&s->videoq) + packet_queue_bytes(&s->audioq);
        if (queued > PACKET_QUEUE_MAX_BYTES) {
            SDL_Delay(10);
            continue;
        }
        AVPacket *pkt = av_packet_alloc();
        if (!pkt)
            break;
        int ret = av_read_frame(s->fmt, pkt);
        if (ret < 0) {
            av_packet_free(&pkt);
            if (s->abort || p->quit)
                break;
            char buf[128];
            av_strerror(ret, buf, sizeof(buf));
            LOGW("read_frame ended: %s (will reconnect)", buf);
            s->demux_eof = 1;
            break;
        }
        p->bytes_read_total += pkt->size;
        if (pkt->stream_index == s->video_stream) {
            AVRational tb = s->fmt->streams[s->video_stream]->time_base;
            if (pkt->pts != AV_NOPTS_VALUE) {
                double pts = pkt->pts * av_q2d(tb);
                if (pts > s->last_read_pts)
                    s->last_read_pts = pts;
                if (!s->has_first_pts) {
                    s->first_pts = pts;
                    s->has_first_pts = 1;
                }
            }
            double dur = pkt->duration > 0 ? pkt->duration * av_q2d(tb) : 0;
            if (packet_queue_push(&s->videoq, pkt, dur) < 0)
                av_packet_free(&pkt);
        } else if (pkt->stream_index == s->audio_stream) {
            AVRational tb = s->fmt->streams[s->audio_stream]->time_base;
            double dur = pkt->duration > 0 ? pkt->duration * av_q2d(tb) : 0;
            if (packet_queue_push(&s->audioq, pkt, dur) < 0)
                av_packet_free(&pkt);
        } else {
            av_packet_free(&pkt);
        }
    }
    return 0;
}

/* Convert a decoded frame to an owned YUV420P frame (hw frames first
 * transfer to system memory, usually NV12). Returns NULL on failure. */
static AVFrame *convert_to_yuv420p(Session *s, AVFrame *in)
{
    AVFrame *src = in;
    AVFrame *hw_sw = NULL;
    if (in->format == AV_PIX_FMT_D3D11 || in->hw_frames_ctx) {
        hw_sw = av_frame_alloc();
        if (!hw_sw)
            return NULL;
        if (av_hwframe_transfer_data(hw_sw, in, 0) < 0) {
            LOGW("hwframe transfer failed, dropping frame");
            av_frame_free(&hw_sw);
            return NULL;
        }
        hw_sw->pts = in->pts;
        src = hw_sw;
    }
    if (src->format == AV_PIX_FMT_NV12 || src->format == AV_PIX_FMT_YUV420P) {
        /* Renderer uploads NV12/YUV420P directly; no swscale per frame. */
        AVFrame *clone = av_frame_clone(src);
        av_frame_free(&hw_sw);
        return clone;
    }
    AVFrame *out = av_frame_alloc();
    if (!out) {
        av_frame_free(&hw_sw);
        return NULL;
    }
    out->format = AV_PIX_FMT_YUV420P;
    out->width = src->width;
    out->height = src->height;
    if (av_frame_get_buffer(out, 32) < 0) {
        av_frame_free(&out);
        av_frame_free(&hw_sw);
        return NULL;
    }
    if (src->format == AV_PIX_FMT_YUV420P) {
        /* av_image_copy returns void in some FFmpeg versions, int in
         * others; ignore the result either way. */
        av_image_copy(out->data, out->linesize,
                      (const uint8_t *const *)src->data, src->linesize,
                      AV_PIX_FMT_YUV420P, src->width, src->height);
    } else {
        s->sws = sws_getCachedContext(s->sws,
                                      src->width, src->height, (enum AVPixelFormat)src->format,
                                      src->width, src->height, AV_PIX_FMT_YUV420P,
                                      SWS_BILINEAR, NULL, NULL, NULL);
        if (!s->sws || sws_scale(s->sws, (const uint8_t *const *)src->data, src->linesize,
                                 0, src->height, out->data, out->linesize) <= 0) {
            av_frame_free(&out);
            av_frame_free(&hw_sw);
            return NULL;
        }
    }
    av_frame_free(&hw_sw);
    return out;
}

static int video_decode_thread(void *arg)
{
    Session *s = (Session *)arg;
    Player *p = s->player;
    /* Wait until demux opened the stream (or failed). */
    while (!s->abort && !p->quit && !s->vdec && !s->open_failed)
        SDL_Delay(5);
    if (!s->vdec)
        return 0;
    AVRational tb = s->fmt->streams[s->video_stream]->time_base;
    AVFrame *frame = av_frame_alloc();
    double last_pts = -1;
    while (!s->abort && !p->quit) {
        AVPacket *pkt = NULL;
        if (packet_queue_pop(&s->videoq, &pkt, NULL, tb) < 0)
            break;
        int ret = avcodec_send_packet(s->vdec, pkt);
        av_packet_free(&pkt);
        if (ret < 0 && ret != AVERROR(EAGAIN)) {
            LOGW("video send_packet error %d", ret);
            continue;
        }
        while (!s->abort) {
            ret = avcodec_receive_frame(s->vdec, frame);
            if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF)
                break;
            if (ret < 0) {
                LOGW("video receive_frame error %d", ret);
                break;
            }
            double pts;
            if (frame->best_effort_timestamp != AV_NOPTS_VALUE)
                pts = frame->best_effort_timestamp * av_q2d(tb);
            else
                pts = last_pts >= 0 ? last_pts + 0.04 : 0;
            last_pts = pts;
            AVFrame *yuv = convert_to_yuv420p(s, frame);
            av_frame_unref(frame);
            if (!yuv)
                continue;
            s->player->frames_decoded++;
            if (frame_queue_push(&s->frameq, yuv, pts) < 0) {
                av_frame_free(&yuv);
                break;
            }
        }
    }
    av_frame_free(&frame);
    return 0;
}

static int audio_decode_thread(void *arg)
{
    Session *s = (Session *)arg;
    Player *p = s->player;
    while (!s->abort && !p->quit && !s->adec && !s->open_failed)
        SDL_Delay(5);
    if (!s->adec)
        return 0;
    AVRational tb = s->fmt->streams[s->audio_stream]->time_base;

    AVChannelLayout out_layout = AV_CHANNEL_LAYOUT_STEREO;
    int ret = swr_alloc_set_opts2(&s->swr,
                                  &out_layout, AV_SAMPLE_FMT_S16, AUDIO_SAMPLE_RATE,
                                  &s->adec->ch_layout, s->adec->sample_fmt, s->adec->sample_rate,
                                  0, NULL);
    if (ret < 0 || swr_init(s->swr) < 0) {
        LOGE("swresample init failed");
        return -1;
    }

    AVFrame *frame = av_frame_alloc();
    while (!s->abort && !p->quit) {
        /* Cap PCM backlog at 3 s: unbounded PCM lets audio decode race
         * minutes ahead, the audio clock then lags video pts and the
         * display waits on "early" frames (frozen picture, smooth
         * sound). Backpressure here keeps A/V on the same timeline. */
        while (!s->abort && !p->quit &&
               s->audio_pcm.bytes > 3 * AUDIO_BYTES_PER_SEC)
            SDL_Delay(10);
        AVPacket *pkt = NULL;
        if (packet_queue_pop(&s->audioq, &pkt, NULL, tb) < 0)
            break;
        ret = avcodec_send_packet(s->adec, pkt);
        av_packet_free(&pkt);
        if (ret < 0 && ret != AVERROR(EAGAIN))
            continue;
        while (!s->abort) {
            ret = avcodec_receive_frame(s->adec, frame);
            if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF)
                break;
            if (ret < 0)
                break;
            double pts = frame->best_effort_timestamp != AV_NOPTS_VALUE
                             ? frame->best_effort_timestamp * av_q2d(tb)
                             : -1;
            int out_samples = (int)av_rescale_rnd(
                swr_get_delay(s->swr, s->adec->sample_rate) + frame->nb_samples,
                AUDIO_SAMPLE_RATE, s->adec->sample_rate, AV_ROUND_UP);
            uint8_t *buf = (uint8_t *)malloc((size_t)out_samples * AUDIO_CHANNELS * 2);
            if (!buf) {
                av_frame_unref(frame);
                continue;
            }
            uint8_t *out_planes[1] = {buf};
            int converted = swr_convert(s->swr, out_planes, out_samples,
                                        (const uint8_t **)frame->data, frame->nb_samples);
            av_frame_unref(frame);
            if (converted <= 0) {
                free(buf);
                continue;
            }
            int bytes = converted * AUDIO_CHANNELS * 2;
            if (audio_queue_push(&s->audio_pcm, buf, bytes, pts) < 0)
                break; /* aborted; push already freed buf */
        }
    }
    av_frame_free(&frame);
    return 0;
}

/* ijksdl aout (OpenAL counterpart): SDL audio callback pulls PCM,
 * applies volume, advances the audio clock.
 * Silence while paused/buffering so the clock (and video) freeze together. */
static void audio_callback(void *userdata, Uint8 *stream, int len)
{
    Player *p = (Player *)userdata;
    memset(stream, 0, (size_t)len);
    Session *s = p->session;
    if (!s || p->user_paused || p->buffering || p->quit)
        return;
    int done = 0;
    while (done < len) {
        SDL_LockMutex(s->audio_pcm.mutex);
        AudioChunk *c = s->audio_pcm.head;
        if (!c) {
            SDL_UnlockMutex(s->audio_pcm.mutex);
            break;
        }
        int avail = c->size - c->offset;
        int take = avail < len - done ? avail : len - done;
        if (c->pts >= 0) {
            SDL_LockMutex(p->clock_mutex);
            p->audio_clock = c->pts + (double)c->offset / AUDIO_BYTES_PER_SEC;
            p->audio_clock_wall_ms = now_ms();
            SDL_UnlockMutex(p->clock_mutex);
        }
        memcpy(stream + done, c->data + c->offset, (size_t)take);
        c->offset += take;
        s->audio_pcm.bytes -= take;
        done += take;
        if (c->offset >= c->size) {
            s->audio_pcm.head = c->next;
            if (!s->audio_pcm.head)
                s->audio_pcm.tail = NULL;
            free(c->data);
            free(c);
        }
        SDL_UnlockMutex(s->audio_pcm.mutex);
    }
    double vol = p->volume;
    if (vol < 0.999) {
        int16_t *samples = (int16_t *)stream;
        int n = len / 2;
        for (int i = 0; i < n; i++)
            samples[i] = (int16_t)(samples[i] * vol);
    }
}

/* ------------------------------------------------------------------ */
/* Session lifecycle                                                  */
/* ------------------------------------------------------------------ */

static Session *session_create(Player *p, const char *url)
{
    Session *s = (Session *)calloc(1, sizeof(Session));
    if (!s)
        return NULL;
    s->player = p;
    snprintf(s->url, sizeof(s->url), "%s", url);
    s->video_stream = -1;
    s->audio_stream = -1;
    s->last_read_pts = -1;
    s->first_pts = 0;
    packet_queue_init(&s->videoq);
    packet_queue_init(&s->audioq);
    frame_queue_init(&s->frameq);
    audio_queue_init(&s->audio_pcm);
    return s;
}

static void session_start(Session *s)
{
    s->demux_thread = SDL_CreateThread(demux_thread, "ijk-demux", s);
    s->vdec_thread = SDL_CreateThread(video_decode_thread, "ijk-vdec", s);
    s->adec_thread = SDL_CreateThread(audio_decode_thread, "ijk-adec", s);
    s->threads_started = 1;
}

/* Stop threads and free everything. Safe on a half-opened session. */
static void session_destroy(Session *s)
{
    if (!s)
        return;
    s->abort = 1;
    if (s->hls) {
        s->hls->abort = 1;
        SDL_LockMutex(s->hls->mutex);
        SDL_CondBroadcast(s->hls->cond);
        SDL_UnlockMutex(s->hls->mutex);
    }
    packet_queue_abort(&s->videoq);
    packet_queue_abort(&s->audioq);
    frame_queue_abort(&s->frameq);
    SDL_LockMutex(s->audio_pcm.mutex);
    s->audio_pcm.abort = 1;
    SDL_UnlockMutex(s->audio_pcm.mutex);
    if (s->threads_started) {
        /* interrupt_callback makes a blocked av_read_frame return */
        if (s->demux_thread)
            SDL_WaitThread(s->demux_thread, NULL);
        if (s->vdec_thread)
            SDL_WaitThread(s->vdec_thread, NULL);
        if (s->adec_thread)
            SDL_WaitThread(s->adec_thread, NULL);
    }
    if (s->sws)
        sws_freeContext(s->sws);
    if (s->swr)
        swr_free(&s->swr);
    if (s->vdec)
        avcodec_free_context(&s->vdec);
    if (s->adec)
        avcodec_free_context(&s->adec);
    if (s->hw_device_ctx)
        av_buffer_unref(&s->hw_device_ctx);
    if (s->fmt)
        avformat_close_input(&s->fmt);
    if (s->avio) {
        av_freep(&s->avio->buffer);
        avio_context_free(&s->avio);
    }
    if (s->hls)
        hls_input_destroy(s->hls);
    packet_queue_destroy(&s->videoq);
    packet_queue_destroy(&s->audioq);
    frame_queue_destroy(&s->frameq);
    audio_queue_destroy(&s->audio_pcm);
    free(s);
}

/* Detach and destroy the current session; the audio device lock keeps the
 * SDL audio callback out while the session memory goes away. */
static void player_stop_session(Player *p)
{
    if (!p->session)
        return;
    Session *old = p->session;
    if (p->audio_dev)
        SDL_LockAudioDevice(p->audio_dev);
    p->session = NULL;
    if (p->audio_dev)
        SDL_UnlockAudioDevice(p->audio_dev);
    session_destroy(old);
}

static void player_start_url(Player *p, const char *url)
{
    player_stop_session(p);
    snprintf(p->current_url, sizeof(p->current_url), "%s", url);
    set_error(p, NULL);
    p->loaded = 0;
    p->playback_started = 0;
    p->buffering = 1; /* packet-buffering: prebuffer before first output */
    p->restart_at_ms = 0;
    reset_clocks(p);
    p->session = session_create(p, url);
    if (p->session)
        session_start(p->session);
    else
        set_error(p, "out of memory");
    send_state(p);
}

/* ------------------------------------------------------------------ */
/* ijksdl vout: rendering into the HWND (nativewindows counterpart)   */
/* ------------------------------------------------------------------ */

/* Destination rect for the current fit mode. src_rect may be cropped
 * (cover). Returns 0 when the window has no area yet. */
static int compute_rects(Player *p, int win_w, int win_h, int vid_w, int vid_h,
                         SDL_Rect *src, SDL_Rect *dst)
{
    if (win_w <= 0 || win_h <= 0 || vid_w <= 0 || vid_h <= 0)
        return 0;
    char fit[16];
    SDL_LockMutex(p->cmd_mutex);
    snprintf(fit, sizeof(fit), "%s", p->fit);
    SDL_UnlockMutex(p->cmd_mutex);

    src->x = 0; src->y = 0; src->w = vid_w; src->h = vid_h;
    double vid_aspect = (double)vid_w / vid_h;
    if (strcmp(fit, "r169") == 0)
        vid_aspect = 16.0 / 9.0;
    else if (strcmp(fit, "r43") == 0)
        vid_aspect = 4.0 / 3.0;

    if (strcmp(fit, "fill") == 0) {
        dst->x = 0; dst->y = 0; dst->w = win_w; dst->h = win_h;
        return 1;
    }
    if (strcmp(fit, "none") == 0) {
        dst->w = vid_w; dst->h = vid_h;
        dst->x = (win_w - dst->w) / 2;
        dst->y = (win_h - dst->h) / 2;
        return 1;
    }
    if (strcmp(fit, "cover") == 0) {
        double win_aspect = (double)win_w / win_h;
        if (vid_aspect > win_aspect) {
            src->w = (int)(vid_h * win_aspect);
            src->x = (vid_w - src->w) / 2;
        } else {
            src->h = (int)(vid_w / win_aspect);
            src->y = (vid_h - src->h) / 2;
        }
        dst->x = 0; dst->y = 0; dst->w = win_w; dst->h = win_h;
        return 1;
    }
    /* contain (default) / r169 / r43 */
    double win_aspect = (double)win_w / win_h;
    if (vid_aspect > win_aspect) {
        dst->w = win_w;
        dst->h = (int)(win_w / vid_aspect);
    } else {
        dst->h = win_h;
        dst->w = (int)(win_h * vid_aspect);
    }
    dst->x = (win_w - dst->w) / 2;
    dst->y = (win_h - dst->h) / 2;
    return 1;
}

static void render_frame(Player *p, AVFrame *frame)
{
    int64_t render_t0 = now_ms();
    int win_w = 0, win_h = 0;
    SDL_GetWindowSize(p->window, &win_w, &win_h);
    if (win_w <= 0 || win_h <= 0)
        return;
    Uint32 pixfmt = frame->format == AV_PIX_FMT_NV12 ? SDL_PIXELFORMAT_NV12
                                                     : SDL_PIXELFORMAT_IYUV;
    if (!p->texture || p->texture_w != frame->width || p->texture_h != frame->height ||
        p->texture_fmt != (int)pixfmt) {
        if (p->texture)
            SDL_DestroyTexture(p->texture);
        p->texture = SDL_CreateTexture(p->renderer, pixfmt,
                                       SDL_TEXTUREACCESS_STREAMING,
                                       frame->width, frame->height);
        p->texture_w = frame->width;
        p->texture_h = frame->height;
        p->texture_fmt = (int)pixfmt;
        if (!p->texture) {
            LOGE("SDL_CreateTexture failed: %s", SDL_GetError());
            return;
        }
    }
    if (pixfmt == SDL_PIXELFORMAT_NV12)
        SDL_UpdateNVTexture(p->texture, NULL,
                            frame->data[0], frame->linesize[0],
                            frame->data[1], frame->linesize[1]);
    else
        SDL_UpdateYUVTexture(p->texture, NULL,
                             frame->data[0], frame->linesize[0],
                             frame->data[1], frame->linesize[1],
                             frame->data[2], frame->linesize[2]);
    SDL_Rect src, dst;
    SDL_SetRenderDrawColor(p->renderer, 0, 0, 0, 255);
    SDL_RenderClear(p->renderer);
    if (compute_rects(p, win_w, win_h, frame->width, frame->height, &src, &dst))
        SDL_RenderCopy(p->renderer, p->texture, &src, &dst);
    SDL_RenderPresent(p->renderer);
    long rms = (long)(now_ms() - render_t0);
    if (rms > p->render_ms_max)
        p->render_ms_max = rms;
}

/* ------------------------------------------------------------------ */
/* Main loop: buffering policy, A/V sync, reconnect                   */
/* ------------------------------------------------------------------ */

static void update_buffering(Player *p, Session *s)
{
    if (!s || !p->loaded)
        return;
    double ahead = cache_time(p, s);
    if (ahead < 0)
        return;
    if (p->buffering) {
        /* packet-buffering=0 (ku9 profile): start as soon as frames
         * exist, never pause again for cache; framedrop keeps sync. */
        if (frame_queue_size(&s->frameq) > 0 || s->demux_eof) {
            p->buffering = 0;
            LOGI("buffering end (cache %.1fs)", ahead);
            send_state(p);
        }
        return;
    }
    if (0) {
        double target = p->playback_started ? REBUFFER_SECONDS : PREBUFFER_SECONDS;
        /* ijk high-water-mark style: wait for real cache; only force
         * start after 10 s so a realtime-paced source cannot hang. */
        static int64_t buffering_since_ms = 0;
        if (buffering_since_ms == 0)
            buffering_since_ms = now_ms();
        int force = frame_queue_size(&s->frameq) > 0 &&
                    now_ms() - buffering_since_ms > 10000;
        if (ahead >= target || s->demux_eof || force) {
            buffering_since_ms = 0;
            p->buffering = 0;
            LOGI("buffering end (cache %.1fs)", ahead);
            send_state(p);
        }
    }
}

static void maybe_reconnect(Player *p)
{
    Session *s = p->session;
    if (!s || !s->demux_eof || p->quit)
        return;
    /* Play out remaining cache first, unless open failed outright. */
    double ahead = cache_time(p, s);
    if (!s->open_failed && ahead > 0.5 && frame_queue_size(&s->frameq) > 0)
        return;
    int64_t now = now_ms();
    if (p->restart_at_ms == 0) {
        if (!p->playback_started)
            p->reconnect_failures++;
        else
            p->reconnect_failures = 0;
        if (p->reconnect_failures > MAX_RECONNECT_FAILURES) {
            set_error(p, s->open_error[0] ? s->open_error : "stream ended, reconnect failed");
            LOGE("giving up after %d failures", p->reconnect_failures);
            player_stop_session(p);
            p->buffering = 0;
            send_state(p);
            return;
        }
        static const int backoff_s[] = {1, 2, 5, 5, 5, 5, 5};
        int idx = p->reconnect_failures < 7 ? p->reconnect_failures : 6;
        p->restart_at_ms = now + backoff_s[idx] * 1000;
        LOGI("reconnect in %ds (failures=%d)", backoff_s[idx], p->reconnect_failures);
        send_state(p);
        return;
    }
    if (now >= p->restart_at_ms && p->current_url[0]) {
        LOGI("reconnecting: %.160s", p->current_url);
        player_start_url(p, p->current_url);
    }
}

static void display_step(Player *p)
{
    Session *s = p->session;
    if (!s || p->buffering || p->user_paused)
        return;
    double clock = master_clock(p, s);
    for (;;) {
        VideoFrame *vf = frame_queue_peek(&s->frameq);
        if (!vf)
            return;
        if (clock < 0) {
            /* No clock yet (audio not started): show first frame, anchor
             * the wall clock for audio-less streams. */
            render_frame(p, vf->frame);
            p->current_time = vf->pts;
            p->wall_clock_start = vf->pts;
            p->wall_clock_start_ms = now_ms();
            if (!p->playback_started) {
                p->playback_started = 1;
                p->reconnect_failures = 0;
                send_state(p);
            }
            frame_queue_pop_head(&s->frameq);
            return;
        }
        double diff = vf->pts - clock;
        if (diff > 3.0 || diff < -3.0) {
            /* Pts discontinuity (source jump / epoch change): re-anchor
             * the wall clock on this frame instead of waiting/dropping. */
            p->wall_clock_start = vf->pts;
            p->wall_clock_start_ms = now_ms();
            clock = vf->pts;
            diff = 0;
        }
        if (0) {
            /* Audio clock base does not match video pts (some TS sources):
             * waiting would freeze on "buffering" forever. Render now and
             * let framedrop/audio catch up. */
            LOGW("av sync recovery: frame pts %.2f clock %.2f", vf->pts, clock);
            render_frame(p, vf->frame);
            p->current_time = vf->pts;
            if (!p->playback_started) {
                p->playback_started = 1;
                p->reconnect_failures = 0;
                send_state(p);
            }
            frame_queue_pop_head(&s->frameq);
            return;
        }
        if (diff < -3.0) {
            /* Audio clock epoch far ahead of video pts (seen: 41 s on TS
             * sources): framedrop would discard everything forever.
             * Rebase the clock onto the video timeline. */
            LOGW("av sync rebase: frame pts %.2f clock %.2f", vf->pts, clock);
            p->clock_offset += diff;
            clock += diff;
            diff = 0;
        }
        if (diff > 0.04)
            return; /* frame is early; wait */
        if (diff < -0.12 && frame_queue_size(&s->frameq) > 1) { /* framedrop */
            frame_queue_pop_head(&s->frameq); /* framedrop=1 */
            continue;
        }
        /* Skip to latest due frame: present is vsync-bound, rendering
         * every due frame at 50 fps falls behind and freezes. */
        VideoFrame *next = frame_queue_peek_next(&s->frameq);
        if (next && next->pts - clock <= 0.04) {
            frame_queue_pop_head(&s->frameq);
            continue;
        }
        render_frame(p, vf->frame);
        p->frames_rendered++;
        p->current_time = vf->pts;
        if (!p->playback_started) {
            p->playback_started = 1;
            p->reconnect_failures = 0;
            LOGI("first frame rendered pts %.2f clock %.2f", vf->pts, clock);
            send_state(p);
        }
        frame_queue_pop_head(&s->frameq);
        return;
    }
}

static int run_main_loop(Player *p)
{
    int64_t last_state_ms = 0;
    while (!p->quit) {
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            if (ev.type == SDL_QUIT)
                p->quit = 1;
            /* Resize is handled by polling SDL_GetWindowSize in render. */
        }

        /* pending loadfile from the pipe thread */
        char url[4096] = {0};
        SDL_LockMutex(p->cmd_mutex);
        if (p->has_pending_url) {
            snprintf(url, sizeof(url), "%s", p->pending_url);
            p->has_pending_url = 0;
        }
        SDL_UnlockMutex(p->cmd_mutex);
        if (url[0]) {
            p->reconnect_failures = 0;
            player_start_url(p, url);
        }

#ifdef _WIN32
        if (p->child_hwnd && p->parent_hwnd) {
            static int64_t last_rect_ms = 0;
            if (p->has_rect && now_ms() - last_rect_ms >= 100) {
                last_rect_ms = now_ms();
                RECT cc;
                GetClientRect(p->child_hwnd, &cc);
                POINT pt = {0, 0};
                ClientToScreen(p->child_hwnd, &pt);
                ScreenToClient(p->parent_hwnd, &pt);
                if (abs(pt.x - p->rect_x) > 2 || abs(pt.y - p->rect_y) > 2 ||
                    abs((int)cc.right - p->rect_w) > 2 || abs((int)cc.bottom - p->rect_h) > 2)
                    SetWindowPos(p->child_hwnd, HWND_TOP,
                                 p->rect_x, p->rect_y, p->rect_w, p->rect_h,
                                 SWP_NOACTIVATE | SWP_SHOWWINDOW);
            } else if (!p->has_rect) {
                RECT rc, cc;
                GetClientRect(p->parent_hwnd, &rc);
                GetClientRect(p->child_hwnd, &cc);
                if (rc.right != cc.right || rc.bottom != cc.bottom)
                    SetWindowPos(p->child_hwnd, HWND_BOTTOM, 0, 0,
                                 rc.right - rc.left, rc.bottom - rc.top,
                                 SWP_NOACTIVATE);
            }
        }
#endif
        Session *s = p->session;
        update_buffering(p, s);
        if (s && p->buffering && p->loaded) {
            static int64_t buf_since_ms = 0, buf_log_ms = 0;
            int64_t now2 = now_ms();
            if (!buf_since_ms)
                buf_since_ms = now2;
            if (now2 - buf_log_ms >= 2000) {
                buf_log_ms = now2;
                LOGI("buffering: cache %.1fs frames %d vq %lldKB aq %lldKB",
                     cache_time(p, s), frame_queue_size(&s->frameq),
                     (long long)(packet_queue_bytes(&s->videoq) / 1024),
                     (long long)(packet_queue_bytes(&s->audioq) / 1024));
            }
            if (now2 - buf_since_ms > 8000 && frame_queue_size(&s->frameq) > 0) {
                LOGW("buffering timeout, force start");
                p->buffering = 0;
                buf_since_ms = 0;
                send_state(p);
            }
        }
        display_step(p);
        maybe_reconnect(p);
        {
            static int64_t status_log_ms = 0;
            int64_t now3 = now_ms();
            if (s && now3 - status_log_ms >= 5000) {
                status_log_ms = now3;
                LOGI("status: loaded=%d buffering=%d started=%d cache %.1fs frames %d vq %lldKB aq %lldKB time %.1f clock %.1f rendered %ld decoded %ld renderMax %ldms",
                     p->loaded, p->buffering, p->playback_started,
                     cache_time(p, s), frame_queue_size(&s->frameq),
                     (long long)(packet_queue_bytes(&s->videoq) / 1024),
                     (long long)(packet_queue_bytes(&s->audioq) / 1024),
                     p->current_time, s ? master_clock(p, s) : -1,
                     p->frames_rendered, p->frames_decoded, p->render_ms_max);
            }
        }

        /* cache speed estimate, 1 s window */
        int64_t now = now_ms();
        if (p->bytes_read_mark_ms == 0) {
            p->bytes_read_mark_ms = now;
            p->bytes_read_mark = p->bytes_read_total;
        } else if (now - p->bytes_read_mark_ms >= 1000) {
            double dt = (double)(now - p->bytes_read_mark_ms) / 1000.0;
            p->cache_kbps = (double)(p->bytes_read_total - p->bytes_read_mark) / dt / 1024.0;
            p->bytes_read_mark = p->bytes_read_total;
            p->bytes_read_mark_ms = now;
        }

        if (now - last_state_ms >= 200) {
            last_state_ms = now;
            send_state(p);
        }
        SDL_Delay(5);
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Entry point                                                        */
/* ------------------------------------------------------------------ */

static void print_usage(void)
{
    fprintf(stderr,
            "ijkplayer-win - ijkplayer-architecture live kernel\n"
            "  --wid=<HWND>          embed into this window (decimal)\n"
            "  --pipe=\\\\.\\pipe\\<n>  named pipe for JSON-line control\n"
            "  --url=<url>           start playing immediately\n"
            "  --volume=0..100       initial volume\n"
            "  --user-agent=<ua>     http user agent\n"
            "  --referer=<url>       http referer header\n");
}

int main(int argc, char **argv)
{
    Player *p = (Player *)calloc(1, sizeof(Player));
    if (!p)
        return 1;
    p->volume = 1.0;
    snprintf(p->fit, sizeof(p->fit), "contain");
    snprintf(p->user_agent, sizeof(p->user_agent),
             "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 "
             "(KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36");
    p->current_time = -1;
    p->cmd_mutex = SDL_CreateMutex();
    p->clock_mutex = SDL_CreateMutex();
    p->pipe_write_mutex = SDL_CreateMutex();
    SDL_LockMutex(p->clock_mutex);
    p->audio_clock = -1;
    p->wall_clock_start_ms = 0;
    p->clock_offset = 0;
    SDL_UnlockMutex(p->clock_mutex);

    char initial_url[4096] = {0};
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (strncmp(a, "--wid=", 6) == 0)
            p->wid = (uintptr_t)strtoull(a + 6, NULL, 10);
        else if (strncmp(a, "--pipe=", 7) == 0)
            snprintf(p->pipe_name, sizeof(p->pipe_name), "%s", a + 7);
        else if (strncmp(a, "--url=", 6) == 0)
            snprintf(initial_url, sizeof(initial_url), "%s", a + 6);
        else if (strncmp(a, "--volume=", 9) == 0) {
            double v = atof(a + 9);
            p->volume = v < 0 ? 0 : (v > 100 ? 1 : v / 100.0);
        } else if (strncmp(a, "--user-agent=", 13) == 0)
            snprintf(p->user_agent, sizeof(p->user_agent), "%s", a + 13);
        else if (strncmp(a, "--rect=", 7) == 0) {
            int x, y, w, h;
            if (sscanf(a + 7, "%d,%d,%d,%d", &x, &y, &w, &h) == 4) {
                p->rect_x = x; p->rect_y = y; p->rect_w = w; p->rect_h = h;
                p->has_rect = 1;
            }
        } else if (strncmp(a, "--fit=", 6) == 0)
            snprintf(p->fit, sizeof(p->fit), "%s", a + 6);
        else if (strncmp(a, "--referer=", 10) == 0)
            snprintf(p->referer, sizeof(p->referer), "%s", a + 10);
        else if (strcmp(a, "--help") == 0 || strcmp(a, "-h") == 0) {
            print_usage();
            return 0;
        } else {
            LOGW("unknown argument: %s", a);
        }
    }

    av_log_set_level(AV_LOG_QUIET); /* own logs only; FFmpeg spam froze Electron main */
    SDL_SetMainReady();
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_TIMER) < 0) {
        LOGE("SDL_Init failed: %s", SDL_GetError());
        return 1;
    }
    avformat_network_init();

    if (p->wid) {
#ifdef _WIN32
        /* Embed like mpv --wid: create our own WS_CHILD surface inside the
         * host window and render into that. Wrapping the host HWND itself
         * makes SDL take over / show a separate top-level window. */
        p->parent_hwnd = (HWND)(uintptr_t)p->wid;
        RECT rc;
        GetClientRect(p->parent_hwnd, &rc);
        WNDCLASSA wc;
        memset(&wc, 0, sizeof(wc));
        wc.lpfnWndProc = DefWindowProcA;
        wc.hInstance = GetModuleHandleA(NULL);
        wc.lpszClassName = "WinBoxIjkSurface";
        wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
        RegisterClassA(&wc);
        int cx = p->has_rect ? p->rect_x : 0;
        int cy = p->has_rect ? p->rect_y : 0;
        int cw = p->has_rect ? p->rect_w : (int)(rc.right - rc.left);
        int ch = p->has_rect ? p->rect_h : (int)(rc.bottom - rc.top);
        p->child_hwnd = CreateWindowExA(
            0, wc.lpszClassName, NULL,
            WS_CHILD | WS_VISIBLE | WS_CLIPSIBLINGS,
            cx, cy, cw, ch,
            p->parent_hwnd, NULL, wc.hInstance, NULL);
        if (!p->child_hwnd) {
            LOGE("CreateWindowEx child surface failed: %lu", GetLastError());
            return 1;
        }
        /* Rect mode (main window, opaque): above Chromium, covering only
         * the video area. Full mode (transparent player window): bottom,
         * below Chromium's transparent surface. */
        SetWindowPos(p->child_hwnd, p->has_rect ? HWND_TOP : HWND_BOTTOM,
                     0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        p->window = SDL_CreateWindowFrom((void *)p->child_hwnd);
        if (!p->window) {
            LOGE("SDL_CreateWindowFrom(child) failed: %s", SDL_GetError());
            return 1;
        }
        /* SDL may restyle a foreign window; force it back to a visible
         * child at the bottom of the host's z-order (below Chromium's
         * transparent surface, same as mpv --wid). */
        LONG_PTR style = GetWindowLongPtrA(p->child_hwnd, GWL_STYLE);
        SetWindowLongPtrA(p->child_hwnd, GWL_STYLE,
                          (style & ~(LONG_PTR)WS_POPUP) | WS_CHILD | WS_VISIBLE);
        SetParent(p->child_hwnd, p->parent_hwnd);
        SetWindowPos(p->child_hwnd, p->has_rect ? HWND_TOP : HWND_BOTTOM,
                     cx, cy, cw, ch,
                     SWP_NOACTIVATE | SWP_FRAMECHANGED | SWP_SHOWWINDOW);
        LOGI("embedded as child window rect %d,%d %dx%d", cx, cy, cw, ch);
#else
        p->window = SDL_CreateWindowFrom((void *)p->wid);
#endif
    }
    if (!p->window && !p->wid) {
        /* Standalone test mode (only when no --wid was given) */
        p->window = SDL_CreateWindow("ijkplayer-win",
                                     SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                     1280, 720, SDL_WINDOW_RESIZABLE);
    }
    if (!p->window) {
        LOGE("no window: %s", SDL_GetError());
        return 1;
    }
    if (p->wid) {
        /* Embedded in the transparent Electron player window: a D3D11
         * swapchain on a child of a layered window frequently presents
         * invisibly (picture only flashes during channel switches).
         * OpenGL and software renderers composite reliably there. */
        const char *prefer[] = {"opengl", "direct3d11", "software", "direct3d"}; /* d3d11 Present blocks ~2s on Electron child window */
        const char *prefer_transparent[] = {"opengl", "software", "direct3d11", "direct3d"};
        const char **pref = p->has_rect ? prefer : prefer_transparent;
        for (int i = 0; i < 4 && !p->renderer; i++) {
            for (int d = 0; d < SDL_GetNumRenderDrivers(); d++) {
                SDL_RendererInfo info;
                if (SDL_GetRenderDriverInfo(d, &info) == 0 &&
                    strcmp(info.name, pref[i]) == 0) {
                    p->renderer = SDL_CreateRenderer(p->window, d,
                                                     0 /* no vsync: child-window Present blocks */);
                    if (p->renderer)
                        LOGI("renderer: %s", info.name);
                    break;
                }
            }
        }
    }
    if (!p->renderer) {
        p->renderer = SDL_CreateRenderer(p->window, -1,
                                         SDL_RENDERER_ACCELERATED);
    }
    if (!p->renderer) {
        LOGW("accelerated renderer failed (%s), trying software", SDL_GetError());
        p->renderer = SDL_CreateRenderer(p->window, -1, SDL_RENDERER_SOFTWARE);
    }
    if (!p->renderer) {
        LOGE("no renderer: %s", SDL_GetError());
        return 1;
    }
    SDL_SetRenderDrawColor(p->renderer, 0, 0, 0, 255);
    SDL_RenderClear(p->renderer);
    SDL_RenderPresent(p->renderer);

    SDL_AudioSpec want, have;
    memset(&want, 0, sizeof(want));
    want.freq = AUDIO_SAMPLE_RATE;
    want.format = AUDIO_S16SYS;
    want.channels = AUDIO_CHANNELS;
    want.samples = 1024;
    want.callback = audio_callback;
    want.userdata = p;
    p->audio_dev = SDL_OpenAudioDevice(NULL, 0, &want, &have, 0);
    if (!p->audio_dev)
        LOGW("audio device open failed: %s (video only)", SDL_GetError());
    else
        SDL_PauseAudioDevice(p->audio_dev, 0);

    SDL_Thread *pipe = NULL;
    if (p->pipe_name[0])
        pipe = SDL_CreateThread(pipe_thread, "ijk-pipe", p);

    if (initial_url[0])
        player_start_url(p, initial_url);
    else
        LOGI("idle, waiting for loadfile");

    int ret = run_main_loop(p);

    LOGI("shutting down");
    player_stop_session(p);
    if (p->audio_dev)
        SDL_CloseAudioDevice(p->audio_dev);
    if (p->texture)
        SDL_DestroyTexture(p->texture);
    if (p->renderer)
        SDL_DestroyRenderer(p->renderer);
    if (p->window)
        SDL_DestroyWindow(p->window);
    if (pipe) {
#ifdef _WIN32
        /* Closing the pipe unblocks ReadFile in the pipe thread. */
        if (p->pipe_handle && p->pipe_handle != INVALID_HANDLE_VALUE) {
            CancelIoEx(p->pipe_handle, NULL);
            CloseHandle(p->pipe_handle);
        }
#endif
        SDL_WaitThread(pipe, NULL);
    }
    avformat_network_deinit();
    SDL_Quit();
    SDL_DestroyMutex(p->cmd_mutex);
    SDL_DestroyMutex(p->clock_mutex);
    SDL_DestroyMutex(p->pipe_write_mutex);
    free(p);
    return ret;
}
