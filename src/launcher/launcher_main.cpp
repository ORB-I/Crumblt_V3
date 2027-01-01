#include "launcher_core.hpp"
#include "crumblt/core/io.hpp"
#include <windows.h>
#include <shellapi.h>
#include <atomic>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <iostream>
#ifndef CRUMBLT_LAUNCHER_STUDIO
#define CRUMBLT_LAUNCHER_STUDIO 0
#endif
using crumblt::launcher::AppKind;
using crumblt::launcher::Options;
using crumblt::launcher::Progress;
static AppKind g_app = CRUMBLT_LAUNCHER_STUDIO ? AppKind::Studio : AppKind::Client;
static HWND g_hwnd = nullptr;
// UI state guarded by mutex: worker copies in, paint copies snapshot out.
// Never delete a GDI object while selected into a DC.
static std::mutex g_ui_mutex;
static std::string g_status = "Checking for updates...";
static double g_frac = -1.0;
static std::atomic<bool> g_done{false};
static std::atomic<bool> g_failed{false};
static std::string g_error;
static std::filesystem::path g_launch;
static bool g_check_only = false;
static std::thread g_worker;
static HFONT g_font_title = nullptr;
static HFONT g_font_small = nullptr;
static const COLORREF kBg = RGB(18,8,10), kCard = RGB(24,10,13), kRed = RGB(230,30,45);
static const COLORREF kRedDim = RGB(140,25,35), kText = RGB(240,235,235), kMuted = RGB(170,150,150);
static const COLORREF kBorder = RGB(120,28,36), kWarn = RGB(255,190,90), kBarBg = RGB(45,18,22);
static void fill_rect(HDC dc, const RECT& r, COLORREF c){
  if(r.right<=r.left||r.bottom<=r.top) return;
  HBRUSH b=CreateSolidBrush(c); if(!b) return;
  FillRect(dc,&r,b); DeleteObject(b);
}
static void label(HDC dc, const RECT& r, const std::string& txt, HFONT f, COLORREF c, UINT fmt){
  SetBkMode(dc,TRANSPARENT); SetTextColor(dc,c);
  HGDIOBJ old=nullptr; if(f) old=SelectObject(dc,f);
  RECT rr=r; DrawTextA(dc,txt.c_str(),-1,&rr,fmt);
  if(f&&old) SelectObject(dc,old);
}
static HFONT make_font(int height,int weight){
  NONCLIENTMETRICS ncm{}; ncm.cbSize=sizeof(ncm);
  if(!SystemParametersInfo(SPI_GETNONCLIENTMETRICS,sizeof(ncm),&ncm,0)) return nullptr;
  LOGFONTA lf=ncm.lfMessageFont; lf.lfWeight=weight; lf.lfHeight=height;
  return CreateFontIndirectA(&lf);
}
static void draw_card(HDC dc, const RECT& win){
  std::string status; double frac;
  { std::lock_guard<std::mutex> lock(g_ui_mutex); status=g_status; frac=g_frac; }
  fill_rect(dc,win,kBg);
  RECT card{14,14,win.right-14,win.bottom-14};
  fill_rect(dc,card,kCard);
  { HPEN pen=CreatePen(PS_SOLID,1,kBorder);
    HGDIOBJ oldp=pen?SelectObject(dc,pen):nullptr;
    HGDIOBJ oldb=SelectObject(dc,GetStockObject(NULL_BRUSH));
    Rectangle(dc,card.left,card.top,card.right,card.bottom);
    if(oldb) SelectObject(dc,oldb);
    if(oldp) SelectObject(dc,oldp);
    if(pen) DeleteObject(pen); }
  fill_rect(dc,RECT{card.left+26,card.top+30,card.left+42,card.top+46},kRed);
  fill_rect(dc,RECT{card.left+46,card.top+30,card.left+62,card.top+46},kRedDim);
  label(dc,RECT{card.left+72,card.top+24,card.right-24,card.top+52},"Crumblt",g_font_title,kText,DT_LEFT|DT_VCENTER|DT_SINGLELINE);
  label(dc,RECT{card.left+72,card.top+52,card.right-24,card.top+74},"Game Platform",g_font_small,kMuted,DT_LEFT|DT_VCENTER|DT_SINGLELINE);
  { HPEN pen=CreatePen(PS_SOLID,1,kBorder);
    HGDIOBJ old=pen?SelectObject(dc,pen):nullptr;
    MoveToEx(dc,card.left+24,card.top+92,nullptr); LineTo(dc,card.right-24,card.top+92);
    if(old) SelectObject(dc,old); if(pen) DeleteObject(pen); }
  bool warn=status.rfind("Warning",0)==0;
  label(dc,RECT{card.left+24,card.top+112,card.right-24,card.top+140},status,g_font_small,warn?kWarn:kText,DT_LEFT|DT_TOP|DT_SINGLELINE|DT_END_ELLIPSIS);
  RECT bar{card.left+24,card.top+150,card.right-24,card.top+172};
  fill_rect(dc,bar,kBarBg);
  if(frac>=0){ RECT fg=bar; fg.right=bar.left+(LONG)((bar.right-bar.left)*frac); fill_rect(dc,fg,kRed); }
  else { static int ph=0; ph=(ph+2)%120; int w=bar.right-bar.left; int seg=w/3;
    if(ph<80){ RECT s{bar.left+ph*2,bar.top,bar.left+ph*2+seg,bar.bottom}; if(s.right>bar.right) s.right=bar.right; fill_rect(dc,s,kRed); } }
  label(dc,RECT{card.right-190,card.bottom-40,card.right-24,card.bottom-16},"crumblt.com",g_font_small,kMuted,DT_RIGHT|DT_VCENTER|DT_SINGLELINE);
}
static LRESULT CALLBACK WndProc(HWND h, UINT msg, WPARAM wp, LPARAM lp){
  if(msg==WM_PAINT){ PAINTSTRUCT ps; HDC dc=BeginPaint(h,&ps); RECT r; GetClientRect(h,&r); draw_card(dc,r); EndPaint(h,&ps); return 0; }
  if(msg==WM_DESTROY){ PostQuitMessage(0); return 0; }
  if(msg==WM_TIMER){ if(g_done.load()) PostQuitMessage(0); else InvalidateRect(h,nullptr,FALSE); return 0; }
  return DefWindowProcA(h,msg,wp,lp);
}
static bool same_dir_file(const std::filesystem::path& dir,const char* name,std::filesystem::path& out){
  std::filesystem::path p=dir/name; std::error_code ec;
  if(std::filesystem::is_regular_file(p,ec)){ out=p; return true; } return false;
}
static bool prepare_token_env(const std::filesystem::path& exe){
  std::filesystem::path root=crumblt::launcher::install_root(Options{});
  std::filesystem::path tok=root/"launcher_token.txt";
  std::filesystem::path sess=root/"supabase_session.json";
  std::filesystem::path supa; std::filesystem::path dir=exe.parent_path();
  if(!same_dir_file(dir,"supabase.json",supa)){
    std::string cv=crumblt::launcher::current_version(root,AppKind::Client);
    if(!cv.empty()) same_dir_file(crumblt::launcher::version_dir(root,AppKind::Client,cv),"supabase.json",supa);
  }
  if(supa.empty()) return false;
  std::string err;
  return crumblt::launcher::acquire_launcher_token(supa,sess,tok,crumblt::io::kDefaultSupervisorUrl,err);
}
static bool has_flag(const std::string& cmdline,const char* flag){
  // Tokenize the command line (respecting double quotes) and compare whole
  // tokens so paths/URLs containing a flag substring never change behavior.
  std::vector<std::string> args; std::string cur; bool in_quotes=false;
  for(char c: cmdline){
    if(c=='"'){ in_quotes=!in_quotes; continue; }
    if(!in_quotes && (c==' '||c=='\t'||c=='\r'||c=='\n')){
      if(!cur.empty()){ args.push_back(cur); cur.clear(); }
      continue;
    }
    cur.push_back(c);
  }
  if(!cur.empty()) args.push_back(cur);
  for(const auto& a: args) if(a==flag) return true;
  return false;
}
int WINAPI WinMain(HINSTANCE hi,HINSTANCE,LPSTR cmdline,int){
  std::string mode=cmdline?cmdline:"";
  if(has_flag(mode,"--uninstall")){ crumblt::launcher::unregister_installed_app(g_app); return 0; }
  g_check_only=has_flag(mode,"--check-only");
  bool skip_other=has_flag(mode,"--skip-other");
  g_font_title=make_font(-26,FW_BOLD);
  g_font_small=make_font(-15,FW_NORMAL);
  WNDCLASSA wc{}; wc.lpfnWndProc=WndProc; wc.hInstance=hi; wc.lpszClassName="CrumbltLauncher";
  RegisterClassA(&wc);
  g_hwnd=CreateWindowExA(0,"CrumbltLauncher","Crumblt",WS_OVERLAPPED|WS_CAPTION|WS_SYSMENU|WS_MINIMIZEBOX,CW_USEDEFAULT,CW_USEDEFAULT,520,250,nullptr,nullptr,hi,nullptr);
  if(!g_hwnd){ return 1; }
  ShowWindow(g_hwnd,SW_SHOW); UpdateWindow(g_hwnd);
  SetTimer(g_hwnd,1,50,nullptr);
  g_worker=std::thread([skip_other](){
    Options o; o.app=g_app; o.skip_other=skip_other;
    auto emit=[](const Progress& p){
      { std::lock_guard<std::mutex> lock(g_ui_mutex); g_status=p.status; g_frac=p.fraction; }
      if(p.done){ std::lock_guard<std::mutex> lock(g_ui_mutex); g_launch=p.launch_exe; }
      if(p.done||p.failed) g_done.store(true);
      if(p.failed){ std::lock_guard<std::mutex> lock(g_ui_mutex); g_error=p.error; g_failed.store(true); }
    };
    Progress r=crumblt::launcher::run_update(o,emit);
    if(r.failed){ std::lock_guard<std::mutex> lock(g_ui_mutex); g_error=r.error; g_failed.store(true); }
    else if(r.launch_exe.empty()){ std::lock_guard<std::mutex> lock(g_ui_mutex); g_error=r.error.empty()?"update failed":r.error; g_failed.store(true); }
    else {
      { std::lock_guard<std::mutex> lock(g_ui_mutex); g_launch=r.launch_exe; }
      try{ std::string ver=r.launch_exe.parent_path().filename().string();
        wchar_t self[MAX_PATH]={0}; GetModuleFileNameW(nullptr,self,MAX_PATH);
        std::string rerr; crumblt::launcher::register_installed_app(std::filesystem::path(self),g_app,ver,rerr);
      }catch(...){}
    }
    g_done.store(true);
  });
  MSG m;
  while(GetMessageA(&m,nullptr,0,0)>0){ TranslateMessage(&m); DispatchMessageA(&m); if(g_done.load()) break; }
  if(g_worker.joinable()) g_worker.join();
  KillTimer(g_hwnd,1);
  int rc=0;
  std::filesystem::path launch_exe;
  { std::lock_guard<std::mutex> lock(g_ui_mutex); launch_exe=g_launch; }
  if(g_failed.load()){
    rc=1;
    if(g_check_only){ std::lock_guard<std::mutex> lock(g_ui_mutex); std::cerr<<"[Launcher] FAILED: "<<g_error<<"\n"; std::cerr<<"[Launcher] status: "<<g_status<<"\n"; }
    else { std::string msg; { std::lock_guard<std::mutex> lock(g_ui_mutex); msg=g_error.empty()?g_status:g_error; }
      if(msg.empty()) msg="Could not update. Please check your connection and try again.";
      MessageBoxA(g_hwnd,msg.c_str(),"Crumblt",MB_ICONERROR|MB_OK); }
  } else if(g_check_only){
    std::lock_guard<std::mutex> lock(g_ui_mutex);
    std::cout<<"[Launcher] OK status="<<g_status<<" exe="<<launch_exe.string()<<"\n";
  } else {
    std::string token_arg;
    if(g_app==AppKind::Client){
      wchar_t self[MAX_PATH]={0}; GetModuleFileNameW(nullptr,self,MAX_PATH);
      bool ok=false; try{ ok=prepare_token_env(std::filesystem::path(self)); }catch(...){}
      if(ok){ std::filesystem::path root=crumblt::launcher::install_root(Options{});
        std::filesystem::path tok=root/"launcher_token.txt"; std::string t;
        if(crumblt::io::read_file(tok,t)) token_arg="--bearer-file \""+tok.string()+"\""; }
    }
    DestroyWindow(g_hwnd); g_hwnd=nullptr;
    std::string params=token_arg;
    HINSTANCE r=ShellExecuteA(nullptr,"open",launch_exe.string().c_str(),params.empty()?nullptr:params.c_str(),launch_exe.parent_path().string().c_str(),SW_SHOWNORMAL);
    rc=((INT_PTR)r>32)?0:1;
  }
  if(g_hwnd){ DestroyWindow(g_hwnd); g_hwnd=nullptr; }
  if(g_font_title) DeleteObject(g_font_title);
  if(g_font_small) DeleteObject(g_font_small);
  return rc;
}