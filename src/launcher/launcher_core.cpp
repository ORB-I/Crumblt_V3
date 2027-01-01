#include "launcher_core.hpp"
#include "crumblt/core/http_client.hpp"
#include "crumblt/core/io.hpp"
#include "crumblt/core/json.hpp"
#include "crumblt/core/sha256.hpp"
#include "crumblt/core/supabase_client.hpp"
#include <windows.h>
#include <wininet.h>
#include <objbase.h>
#include <shobjidl.h>
#include <shlobj.h>
#include <algorithm>
#include <cctype>
#include <cstring>
#include <fstream>
#include <sstream>
#include <vector>
#pragma comment(lib, "wininet.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shell32.lib")
namespace fs = std::filesystem;
using crumblt::json::Value;
namespace crumblt::launcher {
const char* app_dir_name(AppKind a){ return a==AppKind::Studio ? "studio" : "client"; }
const char* app_exe_name(AppKind a){ return a==AppKind::Studio ? "crumblt-studio.exe" : "crumblt-client.exe"; }
const char* app_display_name(AppKind a){ return a==AppKind::Studio ? "Crumblt Studio" : "Crumblt Client"; }
static std::string lower(std::string s){ std::transform(s.begin(),s.end(),s.begin(),[](unsigned char c){return (char)std::tolower(c);}); return s; }
static const Value* field(const Value& o, const char* k){ return o.find(k); }
static std::string jstr(const Value& o, const char* k){ const Value* v=o.find(k); return (v&&v->is_string())?v->as_string():""; }
static bool valid_version(const std::string& v){
  if(v.empty()||v.size()>64) return false;
  int parts=0; size_t start=0;
  while(start<=v.size()){
    const size_t dot=v.find('.',start);
    const std::string part=v.substr(start,dot==std::string::npos?std::string::npos:dot-start);
    if(part.empty()||part.size()>9) return false;
    if(part.size()>1&&part[0]=='0') return false;
    for(char c: part) if(c<'0'||c>'9') return false;
    if(++parts>4) return false;
    if(dot==std::string::npos) break;
    start=dot+1;
  }
  return parts>=1;
}
static bool valid_sha256_hex(const std::string& s){
  if(s.size()!=64) return false;
  for(char c: s) if(!((c>='0'&&c<='9')||(c>='a'&&c<='f'))) return false;
  return true;
}
static bool approved_update_url(const std::string& url, std::string& error){
  if(url.empty()||url.size()>2048||url.find_first_of(" \t\r\n")!=std::string::npos){ error="invalid update URL"; return false; }
  if(lower(url).rfind("https://",0)!=0){ error="update URL must use https://"; return false; }
  std::string host; uint16_t port=0; bool tls=false; std::string perr;
  if(!crumblt::http::parse_base_url(url,host,port,perr,&tls)||!tls){ error="update URL must use https://"; return false; }
  const std::string h=lower(host);
  static const char* const kHosts[]={"crumblt.com","www.crumblt.com","github.com",
    "objects.githubusercontent.com","github-releases.githubusercontent.com"};
  bool ok=false;
  for(const char* allowed: kHosts) if(h==allowed){ ok=true; break; }
  static const std::string kSuffix=".githubusercontent.com";
  if(!ok&&h.size()>kSuffix.size()&&h.compare(h.size()-kSuffix.size(),kSuffix.size(),kSuffix)==0) ok=true;
  if(!ok){ error="update URL host is not approved: "+host; return false; }
  return true;
}
static bool parse_entry(const Value& o, const char* k, AppEntry& out, std::string& error){
  out=AppEntry{};
  const Value* v=o.find(k); if(!v||!v->is_object()){ error=std::string(k)+" entry is missing"; return false; }
  out.url=crumblt::io::trim_copy(jstr(*v,"url"));
  out.sha256=lower(crumblt::io::trim_copy(jstr(*v,"sha256")));
  if(out.url.empty()){ error=std::string(k)+" has no download url"; return false; }
  std::string uerr;
  if(!approved_update_url(out.url,uerr)){ error=uerr; out=AppEntry{}; return false; }
  if(!valid_sha256_hex(out.sha256)){ error="sha256 must be 64 hex characters"; out=AppEntry{}; return false; }
  return true;
}
bool parse_manifest(const std::string& body, Manifest& out, std::string& error){
  Value root; std::string pe;
  // Tolerate a UTF-8 BOM (PowerShell-written manifests sometimes carry one).
  std::string_view view=body;
  if(view.size()>=3 && static_cast<unsigned char>(view[0])==0xEF && static_cast<unsigned char>(view[1])==0xBB && static_cast<unsigned char>(view[2])==0xBF) view.remove_prefix(3);
  if(!Value::parse(std::string(view),root,pe)||!root.is_object()){ error="latest.json is not valid JSON: "+pe; return false; }
  out=Manifest{};
  out.version=crumblt::io::trim_copy(jstr(root,"version"));
  if(!valid_version(out.version)){ error="latest.json has an invalid version"; return false; }
  std::string eerr;
  if(root.find("client")&&!parse_entry(root,"client",out.client,eerr)){ error="latest.json client: "+eerr; return false; }
  if(root.find("studio")&&!parse_entry(root,"studio",out.studio,eerr)){ error="latest.json studio: "+eerr; return false; }
  out.notes=jstr(root,"notes");
  if(out.client.url.empty()&&out.studio.url.empty()){ error="latest.json has no download urls"; return false; }
  return true;
}
bool parse_pointer(const std::string& body, CurrentPointer& out){
  Value root; std::string pe;
  if(!Value::parse(body,root,pe)||!root.is_object()) return false;
  out.client_version=crumblt::io::trim_copy(jstr(root,"client"));
  out.studio_version=crumblt::io::trim_copy(jstr(root,"studio"));
  if(!out.client_version.empty()&&!valid_version(out.client_version)) return false;
  if(!out.studio_version.empty()&&!valid_version(out.studio_version)) return false;
  if(const Value* v=root.find("installed_at")) out.installed_at=v->as_int64(0);
  return true;
}
std::string dump_pointer(const CurrentPointer& p){
  Value o=Value::make_object();
  o["client"]=Value::make_string(p.client_version);
  o["studio"]=Value::make_string(p.studio_version);
  o["installed_at"]=Value::make_integer(p.installed_at);
  return o.dump();
}
std::filesystem::path install_root(const Options& o){
  if(!o.root_override.empty()) return fs::path(o.root_override);
  if(const char* e=std::getenv("CRUMBLT_LAUNCHER_ROOT"); e&&*e) return fs::path(e);
  if(const char* la=std::getenv("LOCALAPPDATA"); la&&*la) return fs::path(la)/"Crumblt";
  wchar_t buf[MAX_PATH]={0};
  if(SHGetFolderPathW(nullptr,CSIDL_LOCAL_APPDATA,nullptr,0,buf)==S_OK&&buf[0]) return fs::path(buf)/"Crumblt";
  return fs::current_path()/"CrumbltData";
}
std::filesystem::path version_dir(const fs::path& root, AppKind a, const std::string& v){ if(!valid_version(v)) return {}; return root/app_dir_name(a)/v; }
std::filesystem::path app_exe(const fs::path& root, AppKind a, const std::string& v){ const fs::path d=version_dir(root,a,v); if(d.empty()) return {}; return d/app_exe_name(a); }
std::filesystem::path pointer_path(const fs::path& root){ return root/"current.json"; }
static bool exe_runnable(const fs::path& p){ std::error_code ec; return fs::is_regular_file(p,ec); }
std::string current_version(const fs::path& root, AppKind a){
  std::string body; std::string err;
  if(crumblt::io::read_file(pointer_path(root),body,&err,1024*1024)){
    CurrentPointer p;
    if(parse_pointer(body,p)){
      const std::string& v=(a==AppKind::Studio?p.studio_version:p.client_version);
      if(!v.empty()&&exe_runnable(app_exe(root,a,v))) return v;
    }
  }
  std::error_code ec; fs::path base=root/app_dir_name(a); std::string best;
  if(fs::is_directory(base,ec)){
    for(auto& e: fs::directory_iterator(base,ec)){
      if(!e.is_directory()) continue;
      std::string v=e.path().filename().string();
      if(!valid_version(v)) continue;
      if(exe_runnable(e.path()/app_exe_name(a))){
        if(best.empty()||version_newer(v,best)) best=v;
      }
    }
  }
  return best;
}
static std::vector<long long> vparts(const std::string& s){
  std::vector<long long> out; long long cur=0; bool have=false;
  auto flush=[&](){ out.push_back(have?cur:0); cur=0; have=false; };
  for(char c: s){
    if(c=='.'){ flush(); continue; }
    if(c<'0'||c>'9') continue;
    if(cur>99999999999LL){ have=true; continue; }
    cur=cur*10+(c-'0'); have=true;
  }
  flush();
  return out;
}
bool version_newer(const std::string& a, const std::string& b){
  if(a.empty()) return false; if(b.empty()) return true;
  auto x=vparts(a), y=vparts(b); size_t n=std::max(x.size(),y.size());
  for(size_t i=0;i<n;i++){ long long xv=i<x.size()?x[i]:0, yv=i<y.size()?y[i]:0; if(xv!=yv) return xv>yv; }
  return false;
}
bool download_file(const std::string& url, const fs::path& dest, const std::function<void(double)>& on_frac, std::string& error){
  std::error_code ec; fs::create_directories(dest.parent_path(),ec);
  fs::remove(dest,ec);
  std::string uerr;
  if(!approved_update_url(url,uerr)){ error="download refused: "+uerr; return false; }
  HINTERNET inet=InternetOpenA("CrumbltLauncher/1.0",INTERNET_OPEN_TYPE_PRECONFIG,nullptr,nullptr,0);
  if(!inet){ error="could not initialise downloader"; return false; }
  std::string current=url;
  HINTERNET req=nullptr;
  for(int hop=0;hop<=6;hop++){
    if(!approved_update_url(current,uerr)){ error="download refused: "+uerr; InternetCloseHandle(inet); return false; }
    req=InternetOpenUrlA(inet,current.c_str(),nullptr,0,
      INTERNET_FLAG_RELOAD|INTERNET_FLAG_NO_CACHE_WRITE|INTERNET_FLAG_SECURE|INTERNET_FLAG_NO_AUTO_REDIRECT,0);
    if(!req){ error="download failed for "+current; InternetCloseHandle(inet); return false; }
    DWORD status=0, status_size=sizeof(status);
    if(!HttpQueryInfoA(req,HTTP_QUERY_STATUS_CODE|HTTP_QUERY_FLAG_NUMBER,&status,&status_size,nullptr)){
      error="download failed: no HTTP status"; InternetCloseHandle(req); InternetCloseHandle(inet); return false;
    }
    if(status>=300&&status<400){
      char loc[2048]{}; DWORD loc_size=sizeof(loc)-1;
      if(!HttpQueryInfoA(req,HTTP_QUERY_LOCATION,loc,&loc_size,nullptr)||loc_size==0){
        error="download redirect without Location"; InternetCloseHandle(req); InternetCloseHandle(inet); return false;
      }
      loc[sizeof(loc)-1]=0;
      std::string next(loc, strnlen(loc, sizeof(loc)));
      while(!next.empty()&&(next.back()=='\r'||next.back()=='\n'||next.back()==' '||next.back()=='\t')) next.pop_back();
      InternetCloseHandle(req); req=nullptr;
      std::string rerr;
      if(!approved_update_url(next,rerr)){ error="download redirect refused: "+rerr; InternetCloseHandle(inet); return false; }
      current=next; continue;
    }
    if(status!=200){
      error="download failed: HTTP "+std::to_string((unsigned long)status);
      InternetCloseHandle(req); InternetCloseHandle(inet); return false;
    }
    break;
  }
  if(!req){ error="too many download redirects"; InternetCloseHandle(inet); return false; }
  DWORD clen=0; DWORD clen_size=sizeof(clen);
  BOOL have_len=HttpQueryInfoA(req,HTTP_QUERY_CONTENT_LENGTH|HTTP_QUERY_FLAG_NUMBER,&clen,&clen_size,nullptr);
  std::ofstream out(dest,std::ios::binary|std::ios::trunc);
  if(!out){ error="could not write "+dest.string(); InternetCloseHandle(req); InternetCloseHandle(inet); return false; }
  char buf[65536]; unsigned long long total=0; bool read_ok=true;
  for(;;){
    DWORD got=0;
    if(!InternetReadFile(req,buf,sizeof(buf),&got)){ read_ok=false; break; }
    if(got==0) break;
    out.write(buf,got);
    if(!out){ read_ok=false; break; }
    total+=got;
    if(on_frac) on_frac(have_len&&clen>0? std::min(1.0,(double)total/(double)clen) : -1.0);
  }
  out.close();
  InternetCloseHandle(req); InternetCloseHandle(inet);
  if(!read_ok||!out.good()||(have_len&&clen>0&&total!=(unsigned long long)clen)){
    error="download interrupted"; fs::remove(dest,ec); return false;
  }
  return true;
}
std::string sha256_file_hex(const fs::path& path){
  std::string body; std::string err;
  if(!crumblt::io::read_file(path,body,&err)) return "";
  return lower(crumblt::crypto::sha256_hex(body));
}
static fs::path zip_marker_path(const fs::path& version_directory){
  return version_directory / ".crumblt-zipsha256";
}
bool verify_download_checksum(const fs::path& file, const std::string& expected_sha256){
  return valid_sha256_hex(expected_sha256)&&sha256_file_hex(file)==expected_sha256;
}
static bool installed_content_matches(const fs::path& version_directory, const std::string& zip_sha256){
  if(!valid_sha256_hex(zip_sha256)) return false;
  std::string body; std::string err;
  if(!crumblt::io::read_file(zip_marker_path(version_directory),body,&err)) return false;
  while(!body.empty() && (body.back()=='\n' || body.back()=='\r' || body.back()==' ' || body.back()=='\t')) body.pop_back();
  return lower(body)==lower(zip_sha256);
}
static std::string quote(const fs::path& p){ return "\""+p.string()+"\""; }
bool extract_zip(const fs::path& zip, const fs::path& dest_dir, std::string& error){
  std::error_code ec; fs::create_directories(dest_dir,ec);
  std::string tar="tar.exe";
  if(const char* sr=std::getenv("SystemRoot"); sr&&*sr){ fs::path cand=fs::path(sr)/"System32"/"tar.exe"; if(fs::exists(cand)) tar=cand.string(); }
  // Spawn tar.exe directly: std::system() via cmd.exe mangles a quoted
  // leading program path, which tar then cannot execute.
  std::string cmd=quote(fs::path(tar))+" -xf "+quote(zip)+" -C "+quote(dest_dir);
  std::vector<char> mutable_cmd(cmd.begin(),cmd.end());
  mutable_cmd.push_back('\0');
  STARTUPINFOA si{}; si.cb=sizeof(si);
  PROCESS_INFORMATION pi{};
  BOOL ok=CreateProcessA(tar.c_str(),mutable_cmd.data(),nullptr,nullptr,FALSE,0,nullptr,
                         dest_dir.string().c_str(),&si,&pi);
  if(!ok){ error="could not start tar.exe (Win32 "+std::to_string((unsigned long)GetLastError())+")"; return false; }
  WaitForSingleObject(pi.hProcess,INFINITE);
  DWORD rc=1;
  GetExitCodeProcess(pi.hProcess,&rc);
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  if(rc!=0){ error="extract failed (tar exited "+std::to_string((unsigned long)rc)+")"; return false; }
  return true;
}
static bool fetch_manifest(const Options& o, Manifest& m, std::string& err){
  std::vector<std::string> urls;
  if(const char* e=std::getenv("CRUMBLT_LAUNCHER_MANIFEST"); e&&*e) urls.push_back(e);
  if(!o.manifest_url.empty()) urls.push_back(o.manifest_url);
  if(!o.manifest_fallback.empty()) urls.push_back(o.manifest_fallback);
  std::string last;
  for(auto& u0: urls){
    crumblt::http::Options ho; ho.timeout_ms=15000; ho.max_response_bytes=2*1024*1024;
    std::string u=u0;
    std::string uerr;
    if(!approved_update_url(u,uerr)){ last=uerr; continue; }
    for(int hop=0;hop<6;hop++){
      auto resp=crumblt::http::request("GET",u,{},{},ho);
      if(resp.status>=300&&resp.status<400){
        std::string loc=resp.header("location");
        if(loc.empty()){ last="redirect without Location"; break; }
        std::string rerr;
        if(!approved_update_url(loc,rerr)){ last="manifest redirect refused: "+rerr; break; }
        u=loc; continue;
      }
      if(resp.ok()&&parse_manifest(resp.body,m,last)) return true;
      last=resp.error.empty()?("HTTP "+std::to_string(resp.status)+": "+resp.reason):resp.error;
      break;
    }
  }
  err=last; return false;
}
static bool is_direct_child_of(const fs::path& base, const fs::path& child){
  std::error_code ec;
  const fs::path b=fs::absolute(base,ec).lexically_normal();
  if(ec) return false;
  ec.clear();
  const fs::path c=fs::absolute(child,ec).lexically_normal();
  if(ec) return false;
  if(c.parent_path()!=b) return false;
  const std::string name=c.filename().string();
  return !name.empty()&&name!="."&&name!="..";
}
static bool install_one(const fs::path& root, AppKind a, const AppEntry& e, const std::string& ver, const ProgressFn& emit, double base, double span, std::string& error){
  if(!valid_version(ver)){ error="invalid version in update manifest"; return false; }
  if(!approved_update_url(e.url,error)){ error="download refused: "+error; return false; }
  if(!valid_sha256_hex(e.sha256)){ error="update manifest has a missing or invalid checksum"; return false; }
  const fs::path app_base=root/app_dir_name(a);
  const fs::path target=version_dir(root,a,ver);
  const fs::path staging=app_base/(ver+".tmp-staging");
  if(!is_direct_child_of(app_base,target)||!is_direct_child_of(app_base,staging)){
    error="refusing unsafe install path"; return false;
  }
  Progress p; p.status="Updating "+std::string(app_display_name(a))+" to v"+ver+"...";
  if(emit){ p.fraction=base; emit(p); }
  fs::path tmpdir=root/".tmp";
  std::error_code ec; fs::create_directories(tmpdir,ec);
  fs::path zip=tmpdir/(std::string(app_dir_name(a))+"-"+ver+".zip");
  auto onf=[&](double f){ if(emit){ Progress q; q.status=p.status; q.fraction=(f<0? base+span*0.5 : base+span*0.7*f); emit(q);} };
  if(!download_file(e.url,zip,onf,error)){ error="download failed: "+error; return false; }
  if(emit){ Progress q; q.status="Verifying download..."; q.fraction=base+span*0.75; emit(q); }
  if(!verify_download_checksum(zip,e.sha256)){
    std::string got=sha256_file_hex(zip);
    error="checksum mismatch for "+std::string(app_display_name(a))+" (expected "+e.sha256+", got "+got+")";
    fs::remove(zip,ec); return false;
  }
  // Already the exact zip content we verified? Then nothing to swap.
  if(installed_content_matches(target,e.sha256)){ fs::remove(zip,ec); return true; }
  fs::remove_all(staging,ec); fs::create_directories(staging,ec);
  if(!extract_zip(zip,staging,error)){ fs::remove_all(staging,ec); fs::remove(zip,ec); return false; }
  fs::remove(zip,ec);
  if(!exe_runnable(staging/app_exe_name(a))){ error=std::string(app_display_name(a))+" zip did not contain "+app_exe_name(a); fs::remove_all(staging,ec); return false; }
  // Stamp the verified zip hash BEFORE the swap commits.
  {
    std::string werr;
    if(!crumblt::io::atomic_write_file(zip_marker_path(staging), e.sha256+"\n", &werr)){
      error="could not stamp install directory: "+werr;
      fs::remove_all(staging,ec);
      return false;
    }
  }
  if(!is_direct_child_of(app_base,target)||!is_direct_child_of(app_base,staging)){
    error="refusing unsafe install path";
    fs::remove_all(staging,ec);
    return false;
  }
  // Swap via a sibling backup so a failed rename never leaves the app
  // without a usable version directory. Never delete the old install first.
  const fs::path backup=app_base/(ver+".old-"+std::to_string(
      static_cast<unsigned long>(GetCurrentProcessId()))+"-"+std::to_string(
      static_cast<unsigned long long>(GetTickCount64())));
  if(!is_direct_child_of(app_base,backup)){
    error="refusing unsafe backup path"; fs::remove_all(staging,ec); return false;
  }
  bool had_target=fs::exists(target,ec);
  if(had_target){
    ec.clear();
    fs::rename(target,backup,ec);
    if(ec){ // running exe may lock target; if prior copy usable, keep it
      if(exe_runnable(target/app_exe_name(a))){ fs::remove_all(staging,ec); return true; }
      fs::remove_all(backup,ec);
      error="could not stage previous version for replacement: "+ec.message();
      fs::remove_all(staging,ec); return false;
    }
  }
  ec.clear();
  fs::rename(staging,target,ec);
  if(ec){
    std::error_code rec;
    if(had_target) fs::rename(backup,target,rec);
    if(!fs::exists(target,rec) && exe_runnable(backup/app_exe_name(a))){
      std::error_code rec2; fs::rename(backup,target,rec2);
    }
    fs::remove_all(staging,ec);
    error="could not install version dir: "+ec.message(); return false;
  }
  if(had_target) fs::remove_all(backup,ec);
  return true;
}
Progress run_update(const Options& opts, const ProgressFn& emit){
  Progress res; res.fraction=-1; res.status="Checking for updates...";
  if(emit) emit(res);
  fs::path root=install_root(opts);
  std::error_code ec; fs::create_directories(root,ec);
  auto fallback=[&](const std::string& why)->Progress{
    std::string cur=current_version(root,opts.app);
    Progress p;
    if(!cur.empty()){
      p.done=true; p.warning=true;
      p.status="Warning: "+why+" Launching last known good v"+cur+".";
      p.launch_exe=app_exe(root,opts.app,cur); p.fraction=1.0;
    } else { p.failed=true; p.error=why; p.status=why; }
    if(emit) emit(p);
    return p;
  };
  Manifest m; std::string merr;
  if(!fetch_manifest(opts,m,merr)) return fallback("could not reach the update server ("+merr+").");
  std::string cur=current_version(root,opts.app);
  if(!cur.empty()&&version_newer(cur,m.version)){
    return fallback("update manifest version v"+m.version+" is older than installed v"+cur+".");
  }
  const AppEntry& mine=(opts.app==AppKind::Studio?m.studio:m.client);
  bool mine_ok=false, other_ok=false;
  std::string other_note;
  const bool cur_runnable=!cur.empty()&&cur==m.version&&exe_runnable(app_exe(root,opts.app,cur));
  const bool cur_fresh=cur_runnable&&installed_content_matches(version_dir(root,opts.app,cur),mine.sha256);
  if(cur_fresh){
    mine_ok=true;
    if(emit){ Progress p; p.status="Up to date! Launching..."; p.fraction=1.0; emit(p); }
  } else {
    if(mine.url.empty()) return fallback(std::string("no download for ")+app_display_name(opts.app)+" in latest.json.");
    std::string ierr;
    if(!install_one(root,opts.app,mine,m.version,emit,0.0,0.85,ierr)){
      return fallback(ierr);
    }
    mine_ok=true; cur=m.version;
  }
  CurrentPointer ptr; ptr.client_version=current_version(root,AppKind::Client); ptr.studio_version=current_version(root,AppKind::Studio);
  if(opts.app==AppKind::Client) ptr.client_version=m.version; else ptr.studio_version=m.version;
  if(!opts.skip_other){
    AppKind other=(opts.app==AppKind::Studio?AppKind::Client:AppKind::Studio);
    const AppEntry& oe=(other==AppKind::Studio?m.studio:m.client);
    std::string ocur=current_version(root,other);
    const bool other_stale=oe.url.empty()?false:((ocur!=m.version)||(ocur==m.version&&!installed_content_matches(version_dir(root,other,ocur),oe.sha256)));
    if(other_stale){
      std::string oerr;
      if(install_one(root,other,oe,m.version,emit,0.85,0.15,oerr)){ other_ok=true; }
      else other_note=" ("+std::string(app_display_name(other))+" update skipped: "+oerr+")";
    } else other_ok=true;
    if(other==AppKind::Client) ptr.client_version=other_ok&&!oe.url.empty()?m.version:ptr.client_version;
    if(other==AppKind::Studio) ptr.studio_version=other_ok&&!oe.url.empty()?m.version:ptr.studio_version;
  }
  ptr.installed_at=crumblt::io::unix_now_seconds();
  std::string werr;
  // Atomic pointer swap: write tmp then rename (iv::atomic_write_file does this).
  crumblt::io::atomic_write_file(pointer_path(root),dump_pointer(ptr),&werr);
  res.done=true; res.warning=!other_note.empty();
  res.status="Up to date! Launching..."+other_note;
  res.fraction=1.0; res.launch_exe=app_exe(root,opts.app,cur);
  if(emit) emit(res);
  return res;
}
bool acquire_launcher_token(const fs::path& supabase_json, const fs::path& session_path, const fs::path& token_out, const std::string& supervisor_url, std::string& error){
  crumblt::supabase::Config cfg; std::string err;
  if(!crumblt::supabase::load_config(cfg,err,supabase_json.generic_string())){ error="no Supabase config: "+err; return false; }
  crumblt::supabase::Session sess;
  if(!crumblt::supabase::load_session(sess,session_path.generic_string())){ error="no saved account session"; return false; }
  if(!crumblt::supabase::session_fresh(sess,crumblt::io::unix_now_seconds())){
    crumblt::supabase::Session fresh; std::string rerr;
    if(!crumblt::supabase::refresh_session(cfg,sess,fresh,rerr)){ error="saved session expired and refresh failed"; return false; }
    sess=fresh;
    std::string serr; crumblt::supabase::save_session(sess,session_path.generic_string(),serr);
  }
  Value body=Value::make_object();
  body["access_token"]=Value::make_string(sess.access_token);
  crumblt::http::Options ho; ho.timeout_ms=15000;
  std::map<std::string,std::string> hdrs{{"Content-Type","application/json"}};
  std::string url=crumblt::http::join_url(supervisor_url,"/api/v1/auth/account");
  auto resp=crumblt::http::request("POST",url,body.dump(),hdrs,ho);
  if(!resp.ok()){ error="supervisor did not verify the account (HTTP "+std::to_string(resp.status)+")"; return false; }
  Value root; std::string pe;
  if(!Value::parse(resp.body,root,pe)||!root.is_object()){ error="bad supervisor reply"; return false; }
  std::string tok=jstr(root,"access_token");
  if(tok.empty()){ error="supervisor returned no token"; return false; }
  std::string werr;
  if(!crumblt::io::write_file_owner_only(token_out,tok+"\n",&werr)){ error="could not store token: "+werr; return false; }
  return true;
}
static std::string arp_key_name(AppKind a){ return a==AppKind::Studio?"CrumbltStudioLauncher":"CrumbltClientLauncher"; }
static std::string arp_display_name(AppKind a){ return a==AppKind::Studio?"Crumblt Studio (Launcher)":"Crumblt Client (Launcher)"; }
static bool set_reg_str(HKEY root,const char* sub,const char* name,const std::string& val){
  HKEY k=nullptr; if(RegCreateKeyExA(root,sub,0,nullptr,0,KEY_SET_VALUE,nullptr,&k,nullptr)!=ERROR_SUCCESS) return false;
  LSTATUS s=RegSetValueExA(k,name,0,REG_SZ,(const BYTE*)val.c_str(),(DWORD)val.size()+1);
  RegCloseKey(k); return s==ERROR_SUCCESS;
}
static bool set_reg_dword(HKEY root,const char* sub,const char* name,DWORD val){
  HKEY k=nullptr; if(RegCreateKeyExA(root,sub,0,nullptr,0,KEY_SET_VALUE,nullptr,&k,nullptr)!=ERROR_SUCCESS) return false;
  LSTATUS s=RegSetValueExA(k,name,0,REG_DWORD,(const BYTE*)&val,sizeof(val));
  RegCloseKey(k); return s==ERROR_SUCCESS;
}
static bool make_shortcut(const fs::path& lnk, const fs::path& target, const std::string& desc){
  IShellLinkW* sl=nullptr;
  if(CoCreateInstance(CLSID_ShellLink,nullptr,CLSCTX_INPROC_SERVER,IID_IShellLinkW,(void**)&sl)!=S_OK) return false;
  sl->SetPath(target.wstring().c_str());
  sl->SetDescription(std::wstring(desc.begin(),desc.end()).c_str());
  sl->SetWorkingDirectory(target.parent_path().wstring().c_str());
  IPersistFile* pf=nullptr; bool ok=sl->QueryInterface(IID_IPersistFile,(void**)&pf)==S_OK;
  if(ok){ std::error_code ec; fs::create_directories(lnk.parent_path(),ec); ok=pf->Save(lnk.wstring().c_str(),TRUE)==S_OK; pf->Release(); }
  sl->Release(); return ok;
}
static bool folder_path(int csidl, fs::path& out){
  wchar_t buf[MAX_PATH]={0};
  if(SHGetFolderPathW(nullptr,csidl,nullptr,0,buf)!=S_OK||!buf[0]) return false;
  out=fs::path(buf); return true;
}
static void shortcut_paths(AppKind a, fs::path& desktop, fs::path& startmenu){
  fs::path d,s;
  std::string name=std::string(app_display_name(a))+".lnk";
  if(folder_path(CSIDL_DESKTOPDIRECTORY,d)) desktop=d/name;
  if(folder_path(CSIDL_PROGRAMS,s)) startmenu=s/"Crumblt"/name;
}
bool register_installed_app(const std::filesystem::path& launcher_exe, AppKind app, const std::string& version, std::string& error){
  HRESULT hrInit=CoInitializeEx(nullptr,COINIT_APARTMENTTHREADED);
  bool com_inited=(hrInit==S_OK||hrInit==S_FALSE);
  std::string sub=std::string("Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\")+arp_key_name(app);
  std::string exe_q="\""+launcher_exe.string()+"\"";
  bool ok=true;
  ok=set_reg_str(HKEY_CURRENT_USER,sub.c_str(),"DisplayName",arp_display_name(app))&&ok;
  ok=set_reg_str(HKEY_CURRENT_USER,sub.c_str(),"DisplayVersion",version.empty()?"1.0.0":version)&&ok;
  ok=set_reg_str(HKEY_CURRENT_USER,sub.c_str(),"Publisher","Crumblt")&&ok;
  ok=set_reg_str(HKEY_CURRENT_USER,sub.c_str(),"InstallLocation",launcher_exe.parent_path().string())&&ok;
  ok=set_reg_str(HKEY_CURRENT_USER,sub.c_str(),"UninstallString",exe_q+" --uninstall")&&ok;
  ok=set_reg_str(HKEY_CURRENT_USER,sub.c_str(),"DisplayIcon",exe_q)&&ok;
  set_reg_dword(HKEY_CURRENT_USER,sub.c_str(),"NoModify",1);
  set_reg_dword(HKEY_CURRENT_USER,sub.c_str(),"NoRepair",1);
  fs::path desk,startm; shortcut_paths(app,desk,startm);
  if(!desk.empty()) make_shortcut(desk,launcher_exe,arp_display_name(app));
  if(!startm.empty()) make_shortcut(startm,launcher_exe,arp_display_name(app));
  if(com_inited) CoUninitialize();
  if(!ok){ error="registry write failed (some entries may be missing)"; return false; }
  return true;
}
bool unregister_installed_app(AppKind app){
  std::string sub=std::string("Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\")+arp_key_name(app);
  RegDeleteTreeA(HKEY_CURRENT_USER,sub.c_str());
  fs::path desk,startm; shortcut_paths(app,desk,startm);
  std::error_code ec;
  if(!desk.empty()) fs::remove(desk,ec);
  if(!startm.empty()) fs::remove(startm,ec);
  return true;
}
} // namespace crumblt::launcher
