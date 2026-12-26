/* mpv-live host: child window + bundled mpv.exe --wid embedding.
 * Same pipe protocol as vlc-win. mpv does hw decode (d3d11va),
 * cache and timestamp handling itself. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static HWND g_child,g_parent; static HANDLE g_pipe=INVALID_HANDLE_VALUE,g_ipc=INVALID_HANDLE_VALUE;
static CRITICAL_SECTION g_cs,g_ipc_cs; static int g_rect[4],g_has_rect,g_started;
static char g_mpv[4096];
static void logmsg(const char*m){fprintf(stderr,"[mpv] %s\n",m);fflush(stderr);}
static void ipc_send(const char*s){ if(g_ipc==INVALID_HANDLE_VALUE)return;
  EnterCriticalSection(&g_ipc_cs); DWORD w; WriteFile(g_ipc,s,strlen(s),&w,NULL); LeaveCriticalSection(&g_ipc_cs); }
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
  char cmd[4600]; /* escape quotes/backslash minimally */
  char esc[4096]; size_t j=0; for(size_t i=0;url[i]&&j+2<sizeof(esc);i++){ if(url[i]=='"'||url[i]=='\\')esc[j++]='\\'; esc[j++]=url[i]; } esc[j]=0;
  snprintf(cmd,sizeof(cmd),"{\"command\":[\"loadfile\",\"%s\",\"replace\"]}\n",esc); ipc_send(cmd);
  char b[4200]; snprintf(b,sizeof(b),"loadfile: %s",url); logmsg(b); }
static void handle_cmd(char*line){ char cmd[64]={0};
  if(!json_str(line,"cmd",cmd,sizeof(cmd)))json_str(line,"type",cmd,sizeof(cmd));
  if(!strcmp(cmd,"loadfile")){ char url[4096]={0};
    if(json_str(line,"url",url,sizeof(url))||json_str(line,"value",url,sizeof(url)))play_url(url); }
  else if(!strcmp(cmd,"play"))ipc_send("{\"command\":[\"set_property\",\"pause\",false]}\n");
  else if(!strcmp(cmd,"pause"))ipc_send("{\"command\":[\"set_property\",\"pause\",true]}\n");
  else if(!strcmp(cmd,"volume")){ const char*p=strstr(line,"\"value\"");
    double v=p?atof(strchr(p,':')+1):1; char c[128];
    snprintf(c,sizeof(c),"{\"command\":[\"set_property\",\"volume\",%.1f]}\n",v<=1?v*100:v); ipc_send(c); }
  else if(!strcmp(cmd,"rect")){ g_rect[0]=json_int(line,"x",g_rect[0]);g_rect[1]=json_int(line,"y",g_rect[1]);
    g_rect[2]=json_int(line,"w",g_rect[2]);g_rect[3]=json_int(line,"h",g_rect[3]);g_has_rect=1;
    SetWindowPos(g_child,HWND_TOP,g_rect[0],g_rect[1],g_rect[2],g_rect[3],SWP_NOACTIVATE|SWP_SHOWWINDOW); }
  else if(!strcmp(cmd,"quit")){ ipc_send("{\"command\":[\"quit\"]}\n"); Sleep(100); _exit(0); }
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
  InitializeCriticalSection(&g_cs); InitializeCriticalSection(&g_ipc_cs);
  char pipe_name[512]={0};
  for(int i=1;i<argc;i++){
    if(!strncmp(argv[i],"--wid=",6))g_parent=(HWND)(intptr_t)atoll(argv[i]+6);
    else if(!strncmp(argv[i],"--pipe=",7))snprintf(pipe_name,sizeof(pipe_name),"%s",argv[i]+7);
    else if(!strncmp(argv[i],"--mpv=",6))snprintf(g_mpv,sizeof(g_mpv),"%s",argv[i]+6);
    else if(!strncmp(argv[i],"--rect=",7))sscanf(argv[i]+7,"%d,%d,%d,%d",&g_rect[0],&g_rect[1],&g_rect[2],&g_rect[3]),g_has_rect=1;
  }
  WNDCLASSA wc={0}; wc.lpfnWndProc=WndProc; wc.hInstance=GetModuleHandleA(NULL);
  wc.lpszClassName="WinBoxMpvLive"; wc.hbrBackground=(HBRUSH)GetStockObject(BLACK_BRUSH);
  RegisterClassA(&wc);
  g_child=CreateWindowExA(WS_EX_NOACTIVATE,"WinBoxMpvLive","",WS_CHILD|WS_VISIBLE|WS_CLIPSIBLINGS,
    g_rect[0],g_rect[1],g_rect[2]>0?g_rect[2]:640,g_rect[3]>0?g_rect[3]:360,g_parent,NULL,wc.hInstance,NULL);
  char b[512]; snprintf(b,sizeof(b),"embedded child rect %d,%d %dx%d",g_rect[0],g_rect[1],g_rect[2],g_rect[3]); logmsg(b);
  CreateThread(NULL,0,pipe_thread,pipe_name,0,NULL);
  char ipc_name[256]; snprintf(ipc_name,sizeof(ipc_name),"\\\\.\\pipe\\winbox-mpvlive-%lu",(unsigned long)GetCurrentProcessId());
  char cmdline[8192];
  snprintf(cmdline,sizeof(cmdline),
   "\"%s\" --wid=%lld --input-ipc-server=%s --idle=yes --force-window=yes --keep-open=no "
   "--hwdec=d3d11va --vo=gpu --gpu-api=d3d11 --cache=yes --cache-secs=30 "
   "--demuxer-max-bytes=256MiB --demuxer-readahead-secs=30 --network-timeout=30 "
   "--user-agent=\"Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36\" "
   "--no-osc --no-input-default-bindings --cursor-autohide=no --really-quiet",
   g_mpv,(long long)(intptr_t)g_child,ipc_name);
  STARTUPINFOA si={0}; si.cb=sizeof(si); PROCESS_INFORMATION pi={0};
  if(!CreateProcessA(NULL,cmdline,NULL,NULL,FALSE,CREATE_NO_WINDOW,NULL,NULL,&si,&pi)){
    snprintf(b,sizeof(b),"mpv spawn failed err=%lu",(unsigned long)GetLastError()); logmsg(b); return 1; }
  logmsg("mpv spawned hwdec=d3d11va");
  for(int i=0;i<100;i++){ g_ipc=CreateFileA(ipc_name,GENERIC_READ|GENERIC_WRITE,0,NULL,OPEN_EXISTING,0,NULL);
    if(g_ipc!=INVALID_HANDLE_VALUE)break; Sleep(100); }
  logmsg(g_ipc!=INVALID_HANDLE_VALUE?"mpv ipc connected":"mpv ipc FAILED");
  MSG msg; DWORD last=0;
  for(;;){ while(PeekMessageA(&msg,NULL,0,0,PM_REMOVE)){TranslateMessage(&msg);DispatchMessageA(&msg);}
    if(GetTickCount()-last>=500){last=GetTickCount();send_state();}
    if(WaitForSingleObject(pi.hProcess,0)==WAIT_OBJECT_0){logmsg("mpv exited");_exit(0);}
    Sleep(10); } }
