/* gst-live: GStreamer playbin live kernel, child-window embedded.
 * Same pipe protocol. Hw decode via d3d11 decoders (playbin picks). */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <gst/gst.h>
#include <gst/video/videooverlay.h>
static HWND g_child,g_parent; static HANDLE g_pipe=INVALID_HANDLE_VALUE;
static CRITICAL_SECTION g_cs; static int g_rect[4],g_started;
static GstElement *g_play;
static void logmsg(const char*m){fprintf(stderr,"[gst] %s\n",m);fflush(stderr);}
static void send_state(void){ if(g_pipe==INVALID_HANDLE_VALUE)return;
  char buf[512]; int n=snprintf(buf,sizeof(buf),
   "{\"time\":null,\"duration\":null,\"paused\":false,\"buffering\":%s,\"eof\":false,\"loaded\":%s,\"live\":true,\"playbackStarted\":%s,\"error\":null,\"videoW\":0,\"videoH\":0,\"cacheKbps\":0,\"cacheTime\":null,\"exited\":false}\n",
   g_started?"false":"true",g_started?"true":"false",g_started?"true":"false");
  EnterCriticalSection(&g_cs); DWORD w; WriteFile(g_pipe,buf,n,&w,NULL); LeaveCriticalSection(&g_cs); }
static const char*json_str(const char*s,const char*k,char*out,size_t cap){
  char pat[64]; snprintf(pat,sizeof(pat),"\"%s\"",k);
  const char*p=strstr(s,pat); if(!p)return NULL; p=strchr(p+strlen(pat),':'); if(!p)return NULL;
  p++; while(*p==' ')p++; if(*p!='"')return NULL; p++; size_t i=0;
  while(*p&&*p!='"'&&i+1<cap){ if(*p=='\\'&&p[1])p++; out[i++]=*p++; } out[i]=0; return out; }
static int json_int(const char*s,const char*k,int d){ char pat[64]; snprintf(pat,sizeof(pat),"\"%s\"",k);
  const char*p=strstr(s,pat); if(!p)return d; p=strchr(p+strlen(pat),':'); return p?atoi(p+1):d; }
static void play_url(const char*url){ g_started=1;
  gst_element_set_state(g_play,GST_STATE_NULL);
  g_object_set(g_play,"uri",url,NULL);
  gst_element_set_state(g_play,GST_STATE_PLAYING);
  char b[4200]; snprintf(b,sizeof(b),"loadfile: %s",url); logmsg(b); }
static void handle_cmd(char*line){ char cmd[64]={0};
  if(!json_str(line,"cmd",cmd,sizeof(cmd)))json_str(line,"type",cmd,sizeof(cmd));
  if(!strcmp(cmd,"loadfile")){ char url[4096]={0};
    if(json_str(line,"url",url,sizeof(url))||json_str(line,"value",url,sizeof(url)))play_url(url); }
  else if(!strcmp(cmd,"play"))gst_element_set_state(g_play,GST_STATE_PLAYING);
  else if(!strcmp(cmd,"pause"))gst_element_set_state(g_play,GST_STATE_PAUSED);
  else if(!strcmp(cmd,"volume")){ const char*p=strstr(line,"\"value\"");
    double v=p?atof(strchr(p,':')+1):1; g_object_set(g_play,"volume",v<=1?v:v/100,NULL); }
  else if(!strcmp(cmd,"rect")){ g_rect[0]=json_int(line,"x",g_rect[0]);g_rect[1]=json_int(line,"y",g_rect[1]);
    g_rect[2]=json_int(line,"w",g_rect[2]);g_rect[3]=json_int(line,"h",g_rect[3]);
    SetWindowPos(g_child,HWND_TOP,g_rect[0],g_rect[1],g_rect[2],g_rect[3],SWP_NOACTIVATE|SWP_SHOWWINDOW); }
  else if(!strcmp(cmd,"quit")){ gst_element_set_state(g_play,GST_STATE_NULL); _exit(0); }
  send_state(); }
static DWORD WINAPI pipe_thread(LPVOID a){ char*name=a;
  g_pipe=CreateNamedPipeA(name,PIPE_ACCESS_DUPLEX,PIPE_TYPE_BYTE|PIPE_READMODE_BYTE|PIPE_WAIT,1,65536,65536,0,NULL);
  if(g_pipe==INVALID_HANDLE_VALUE){logmsg("pipe create failed");return 1;}
  char b[512];snprintf(b,sizeof(b),"pipe listening: %s",name);logmsg(b);
  if(!ConnectNamedPipe(g_pipe,NULL)&&GetLastError()!=ERROR_PIPE_CONNECTED)return 1;
  logmsg("pipe connected");
  char buf[8192],line[8192];int len=0;
  for(;;){DWORD r=0; if(!ReadFile(g_pipe,buf,sizeof(buf),&r,NULL)||!r){logmsg("pipe disconnected, exiting");_exit(0);}
    for(DWORD i=0;i<r;i++){ if(buf[i]=='\n'){line[len]=0;if(len)handle_cmd(line);len=0;}
      else if(buf[i]!='\r'&&len+1<(int)sizeof(line))line[len++]=buf[i]; } } }
static LRESULT CALLBACK WndProc(HWND h,UINT m,WPARAM w,LPARAM l){
  if(m==WM_ERASEBKGND){RECT r;GetClientRect(h,&r);FillRect((HDC)w,&r,(HBRUSH)GetStockObject(BLACK_BRUSH));return 1;}
  return DefWindowProcA(h,m,w,l); }
int main(int argc,char**argv){
  InitializeCriticalSection(&g_cs);
  char pipe_name[512]={0};
  for(int i=1;i<argc;i++){
    if(!strncmp(argv[i],"--wid=",6))g_parent=(HWND)(intptr_t)atoll(argv[i]+6);
    else if(!strncmp(argv[i],"--pipe=",7))snprintf(pipe_name,sizeof(pipe_name),"%s",argv[i]+7);
    else if(!strncmp(argv[i],"--rect=",7))sscanf(argv[i]+7,"%d,%d,%d,%d",&g_rect[0],&g_rect[1],&g_rect[2],&g_rect[3]);
  }
  gst_init(NULL,NULL);
  WNDCLASSA wc={0}; wc.lpfnWndProc=WndProc; wc.hInstance=GetModuleHandleA(NULL);
  wc.lpszClassName="WinBoxGstLive"; wc.hbrBackground=(HBRUSH)GetStockObject(BLACK_BRUSH);
  RegisterClassA(&wc);
  g_child=CreateWindowExA(WS_EX_NOACTIVATE|WS_EX_TRANSPARENT,"WinBoxGstLive","",WS_CHILD|WS_VISIBLE|WS_CLIPSIBLINGS,
    g_rect[0],g_rect[1],g_rect[2]>0?g_rect[2]:640,g_rect[3]>0?g_rect[3]:360,g_parent,NULL,wc.hInstance,NULL);
  char b[512]; snprintf(b,sizeof(b),"embedded child rect %d,%d %dx%d",g_rect[0],g_rect[1],g_rect[2],g_rect[3]); logmsg(b);
  CreateThread(NULL,0,pipe_thread,pipe_name,0,NULL);
  g_play=gst_element_factory_make("playbin","play");
  GstElement *sink=gst_element_factory_make("d3d11videosink","vsink");
  if(!sink)sink=gst_element_factory_make("d3dvideosink","vsink");
  if(sink){ g_object_set(g_play,"video-sink",sink,NULL);
    gst_video_overlay_set_window_handle(GST_VIDEO_OVERLAY(sink),(guintptr)g_child); }
  g_object_set(g_play,"buffer-size",64*1024*1024,"buffer-duration",(gint64)30*GST_SECOND,NULL);
  logmsg("gstreamer ready");
  MSG msg; DWORD last=0;
  for(;;){ while(PeekMessageA(&msg,NULL,0,0,PM_REMOVE)){TranslateMessage(&msg);DispatchMessageA(&msg);}
    GstBus*bus=gst_element_get_bus(g_play); GstMessage*m;
    while((m=gst_bus_pop(bus))!=NULL){
      if(GST_MESSAGE_TYPE(m)==GST_MESSAGE_ERROR){GError*e=NULL;gst_message_parse_error(m,&e,NULL);
        if(e){snprintf(b,sizeof(b),"error: %s",e->message);logmsg(b);g_error_free(e);} }
      gst_message_unref(m); }
    gst_object_unref(bus);
    if(GetTickCount()-last>=500){last=GetTickCount();send_state();}
    Sleep(10); } }
