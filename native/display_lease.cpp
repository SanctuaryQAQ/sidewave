#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <swdevice.h>
#include <cfgmgr32.h>
#include <winioctl.h>
#include <string>
#include <set>
#include <cstdio>
#include <functional>
#pragma comment(lib,"swdevice.lib")
#pragma comment(lib,"cfgmgr32.lib")
#pragma comment(lib,"user32.lib")
#pragma comment(lib,"advapi32.lib")
struct CreatedState{HANDLE event;HRESULT result;};
void WINAPI Created(HSWDEVICE,HRESULT r,void*c,PCWSTR){auto*s=(CreatedState*)c;s->result=r;SetEvent(s->event);}
void Write(const std::wstring&path,const std::wstring&value){
 std::wstring tmp=path+L".tmp";HANDLE f=CreateFileW(tmp.c_str(),GENERIC_WRITE,FILE_SHARE_READ,nullptr,CREATE_ALWAYS,0,nullptr);
 if(f==INVALID_HANDLE_VALUE)return;DWORD n;WriteFile(f,value.data(),DWORD(value.size()*2),&n,nullptr);CloseHandle(f);
 // SideWave may be reading the old status at this moment; a lost READY would look like a dead driver.
 for(int attempt=0;attempt<50&&!MoveFileExW(tmp.c_str(),path.c_str(),MOVEFILE_REPLACE_EXISTING);++attempt)Sleep(20);
}
std::wstring SettingsPath(){
 wchar_t dir[MAX_PATH];DWORD size=sizeof(dir);
 if(RegGetValueW(HKEY_LOCAL_MACHINE,L"SOFTWARE\\MikeTheTech\\VirtualDisplayDriver",L"VDDPATH",RRF_RT_REG_SZ,nullptr,dir,&size)==ERROR_SUCCESS)return std::wstring(dir)+L"\\vdd_settings.xml";
 DWORD n=GetEnvironmentVariableW(L"SystemDrive",dir,MAX_PATH);
 return (n&&n<MAX_PATH?std::wstring(dir):std::wstring(L"C:"))+L"\\VirtualDisplayDriver\\vdd_settings.xml";
}
// The driver reads its mode list when the device is created, so missing modes are added beforehand.
void EnsureModes(DWORD w,DWORD h){
 std::wstring path=SettingsPath();
 HANDLE f=CreateFileW(path.c_str(),GENERIC_READ,FILE_SHARE_READ,nullptr,OPEN_EXISTING,0,nullptr);
 if(f==INVALID_HANDLE_VALUE)return;
 std::string xml;LARGE_INTEGER length{};DWORD n=0;
 if(GetFileSizeEx(f,&length)&&length.QuadPart>0&&length.QuadPart<(1<<20)){xml.resize(size_t(length.QuadPart));if(!ReadFile(f,&xml[0],DWORD(xml.size()),&n,nullptr)||n!=xml.size())xml.clear();}
 CloseHandle(f);
 size_t end=xml.find("</resolutions>");if(end==std::string::npos)return;
 // Keep in sync with the 16:9 presets in src/App.cs.
 const DWORD presets[][2]={{1280,720},{1600,900},{1920,1080},{2048,1152},{2560,1440},{3200,1800},{3840,2160}};
 std::string newline=xml.find("\r\n")!=std::string::npos?"\r\n":"\n",added;
 auto add=[&](DWORD mw,DWORD mh){
  std::string mode="<width>"+std::to_string(mw)+"</width><height>"+std::to_string(mh)+"</height>";
  if(xml.find(mode)==std::string::npos&&added.find(mode)==std::string::npos)added+="  <resolution>"+mode+"<refresh_rate>60</refresh_rate></resolution>"+newline;
 };
 add(w,h);for(auto&p:presets)add(p[0],p[1]);
 if(added.empty())return;
 size_t line=xml.rfind('\n',end);xml.insert(line==std::string::npos?end:line+1,added);
 std::wstring tmp=path+L".tmp";f=CreateFileW(tmp.c_str(),GENERIC_WRITE,0,nullptr,CREATE_ALWAYS,0,nullptr);
 if(f==INVALID_HANDLE_VALUE)return;
 bool ok=WriteFile(f,xml.data(),DWORD(xml.size()),&n,nullptr)&&n==xml.size();CloseHandle(f);
 if(!ok||!MoveFileExW(tmp.c_str(),path.c_str(),MOVEFILE_REPLACE_EXISTING))DeleteFileW(tmp.c_str());
}
std::set<std::wstring> Displays(){
 std::set<std::wstring> result;
 for(DWORD i=0;i<64;++i){DISPLAY_DEVICEW d{};d.cb=sizeof(d);if(!EnumDisplayDevicesW(nullptr,i,&d,0))break;if(d.StateFlags&DISPLAY_DEVICE_ACTIVE)result.insert(d.DeviceName);}
 return result;
}
bool Apply(const std::wstring&name,DWORD w,DWORD h,DWORD hz,const std::wstring&status,int id){
 DEVMODEW m{};m.dmSize=sizeof(m);
 if(!EnumDisplaySettingsExW(name.c_str(),ENUM_CURRENT_SETTINGS,&m,0)){Write(status,L"ERROR|DISPLAY_LOST|"+std::to_wstring(id));return false;}
 DWORD actualHz=m.dmDisplayFrequency;
 bool sameSize=m.dmPelsWidth==w&&m.dmPelsHeight==h;
 if(sameSize&&actualHz==hz){
  Write(status,L"READY|"+name+L"|"+std::to_wstring(w)+L"|"+std::to_wstring(h)+L"|"+std::to_wstring(actualHz)+L"|"+std::to_wstring(id));return true;
 }
 m.dmFields=DM_PELSWIDTH|DM_PELSHEIGHT|DM_DISPLAYFREQUENCY;m.dmPelsWidth=w;m.dmPelsHeight=h;m.dmDisplayFrequency=hz;
 LONG test=ChangeDisplaySettingsExW(name.c_str(),&m,nullptr,CDS_TEST,nullptr);
 if(test!=DISP_CHANGE_SUCCESSFUL&&hz==240){m.dmDisplayFrequency=165;test=ChangeDisplaySettingsExW(name.c_str(),&m,nullptr,CDS_TEST,nullptr);}
 if(test!=DISP_CHANGE_SUCCESSFUL){Write(status,L"ERROR|MODE_UNAVAILABLE|"+std::to_wstring(id));return false;}
 if(sameSize&&actualHz==m.dmDisplayFrequency){
  Write(status,L"READY|"+name+L"|"+std::to_wstring(w)+L"|"+std::to_wstring(h)+L"|"+std::to_wstring(actualHz)+L"|"+std::to_wstring(id));return true;
 }
 if(ChangeDisplaySettingsExW(name.c_str(),&m,nullptr,0,nullptr)!=DISP_CHANGE_SUCCESSFUL){Write(status,L"ERROR|MODE_APPLY|"+std::to_wstring(id));return false;}
 DEVMODEW actual{};actual.dmSize=sizeof(actual);
 if(!EnumDisplaySettingsExW(name.c_str(),ENUM_CURRENT_SETTINGS,&actual,0)||actual.dmPelsWidth!=w||actual.dmPelsHeight!=h){
  Write(status,L"ERROR|MODE_READBACK|"+std::to_wstring(id));return false;
 }
 Write(status,L"READY|"+name+L"|"+std::to_wstring(w)+L"|"+std::to_wstring(h)+L"|"+std::to_wstring(actual.dmDisplayFrequency)+L"|"+std::to_wstring(id));return true;
}
// Serves mode changes until SideWave asks to stop or exits; true when the display was lost instead.
bool Serve(const std::wstring&path,HANDLE parent,const std::function<bool()>&lost,const std::function<void(DWORD,DWORD,DWORD,int)>&change){
 std::wstring stop=path+L".stop",mode=path+L".mode";
 while(GetFileAttributesW(stop.c_str())==INVALID_FILE_ATTRIBUTES&&(!parent||WaitForSingleObject(parent,0)==WAIT_TIMEOUT)){
  if(lost()){Write(path,L"ERROR|DISPLAY_LOST");return true;}
  FILE*f=_wfopen(mode.c_str(),L"rt");if(f){
   int id=0;unsigned w=0,h=0,hz=0;int n=fscanf(f,"%d|%u|%u|%u",&id,&w,&h,&hz);fclose(f);DeleteFileW(mode.c_str());
   if(n==4&&id>0&&w>=640&&w<=3840&&h>=480&&h<=2160&&(hz==60||hz==120||hz==165||hz==240))change(w,h,hz,id);
  }Sleep(50);
 }
 DeleteFileW(stop.c_str());return false;
}
// Control interface of a persistent LanScreen adapter; keep in sync with LanScreenControl.h of the
// LanScreen driver. Such an adapter is installed once and stays loaded, so a session only plugs a
// monitor into it instead of creating a whole display adapter while games may be running.
static const GUID LanScreenControl={0x4ddd5c08,0x0895,0x47fd,{0x94,0x2a,0x6b,0xa1,0x0e,0x72,0x4a,0x78}};
const DWORD LsPlug=CTL_CODE(FILE_DEVICE_UNKNOWN,0x8A0,METHOD_BUFFERED,FILE_READ_ACCESS|FILE_WRITE_ACCESS);
const DWORD LsUnplug=CTL_CODE(FILE_DEVICE_UNKNOWN,0x8A1,METHOD_BUFFERED,FILE_READ_ACCESS|FILE_WRITE_ACCESS);
const DWORD LsPing=CTL_CODE(FILE_DEVICE_UNKNOWN,0x8A2,METHOD_BUFFERED,FILE_READ_ACCESS|FILE_WRITE_ACCESS);
struct LsPlugIn{UINT32 Version,Width,Height,Refresh;GUID Owner;};
struct LsLease{UINT32 Version,Lease,Reused;};
HANDLE OpenLanScreenControl(){
 ULONG size=0;
 if(CM_Get_Device_Interface_List_SizeW(&size,(LPGUID)&LanScreenControl,nullptr,CM_GET_DEVICE_INTERFACE_LIST_PRESENT)!=CR_SUCCESS||size<2)return INVALID_HANDLE_VALUE;
 std::wstring list(size,L'\0');
 if(CM_Get_Device_Interface_ListW((LPGUID)&LanScreenControl,nullptr,&list[0],size,CM_GET_DEVICE_INTERFACE_LIST_PRESENT)!=CR_SUCCESS)return INVALID_HANDLE_VALUE;
 for(const wchar_t*p=list.c_str();*p;p+=wcslen(p)+1){
  HANDLE h=CreateFileW(p,GENERIC_READ|GENERIC_WRITE,FILE_SHARE_READ|FILE_SHARE_WRITE,nullptr,OPEN_EXISTING,0,nullptr);
  if(h!=INVALID_HANDLE_VALUE)return h;
 }
 return INVALID_HANDLE_VALUE;
}
// The heartbeat keeps the lease alive; the driver unplugs the monitor a few seconds after it stops,
// so a killed process leaves no monitor behind. The lock keeps pings in order with re-plugs.
struct Lease{HANDLE control,stop;CRITICAL_SECTION lock;UINT32 id;GUID owner;volatile LONG lost;};
bool Plug(Lease&l,DWORD w,DWORD h,DWORD hz,bool&reused){
 LsPlugIn in{1,w,h,hz,l.owner};LsLease out{};DWORD n=0;
 EnterCriticalSection(&l.lock);
 bool ok=DeviceIoControl(l.control,LsPlug,&in,sizeof(in),&out,sizeof(out),&n,nullptr)&&n>=sizeof(out)&&out.Lease!=0;
 if(ok)l.id=out.Lease;
 LeaveCriticalSection(&l.lock);
 reused=ok&&out.Reused!=0;return ok;
}
void Send(Lease&l,DWORD code){
 EnterCriticalSection(&l.lock);
 LsLease in{1,l.id,0};DWORD n=0;
 if(l.id&&!DeviceIoControl(l.control,code,&in,sizeof(in),nullptr,0,&n,nullptr)&&code==LsPing)InterlockedExchange(&l.lost,1);
 LeaveCriticalSection(&l.lock);
}
DWORD WINAPI Heartbeat(void*p){auto*l=(Lease*)p;while(WaitForSingleObject(l->stop,1000)==WAIT_TIMEOUT)Send(*l,LsPing);return 0;}
std::wstring LanScreenDisplay(){
 for(int attempt=0;attempt<200;++attempt){
  for(DWORD i=0;i<64;++i){
   DISPLAY_DEVICEW d{};d.cb=sizeof(d);if(!EnumDisplayDevicesW(nullptr,i,&d,0))break;
   // Only the root-enumerated adapter: a per-session (SWD) one may belong to another receiver.
   if((d.StateFlags&DISPLAY_DEVICE_ACTIVE)&&wcsstr(d.DeviceString,L"LanScreen")&&_wcsnicmp(d.DeviceID,L"ROOT\\",5)==0)return d.DeviceName;
  }
  Sleep(100);
 }
 return L"";
}
// Returns -1 when no persistent adapter can take this session, so the caller creates its own.
int RunPersistent(const std::wstring&path,const std::wstring&deviceId,DWORD w,DWORD h,DWORD hz,HANDLE parent){
 Lease l{OpenLanScreenControl(),nullptr,{},0,{},0};
 if(l.control==INVALID_HANDLE_VALUE)return -1;
 for(int i=0;i<16;++i)((unsigned char*)&l.owner)[i]=(unsigned char)wcstoul(deviceId.substr(i*2,2).c_str(),nullptr,16);
 InitializeCriticalSection(&l.lock);
 bool reused=false;
 if(!Plug(l,w,h,hz,reused)){DeleteCriticalSection(&l.lock);CloseHandle(l.control);return -1;}
 l.stop=CreateEventW(nullptr,TRUE,FALSE,nullptr);
 HANDLE beat=l.stop?CreateThread(nullptr,0,Heartbeat,&l,0,nullptr):nullptr;
 int code=0;std::wstring display;
 if(!beat){Write(path,L"ERROR|HEARTBEAT");code=2;}
 else if((display=LanScreenDisplay()).empty()){Write(path,L"ERROR|DISPLAY_ENUMERATION");code=3;}
 else if(!Apply(display,w,h,hz,path,0))code=4;
 else if(Serve(path,parent,[&]{return l.lost!=0;},[&](DWORD nw,DWORD nh,DWORD nr,int id){
   // The driver keeps the monitor when it already offers the mode and re-plugs it otherwise.
   if(!Plug(l,nw,nh,nr,reused))Write(path,L"ERROR|MODE_UNAVAILABLE|"+std::to_wstring(id));
   else if(!reused&&(display=LanScreenDisplay()).empty())Write(path,L"ERROR|DISPLAY_ENUMERATION|"+std::to_wstring(id));
   else Apply(display,nw,nh,nr,path,id);
  }))code=6;
 if(beat){SetEvent(l.stop);WaitForSingleObject(beat,5000);CloseHandle(beat);}
 if(l.stop)CloseHandle(l.stop);
 Send(l,LsUnplug);DeleteCriticalSection(&l.lock);CloseHandle(l.control);
 if(parent)CloseHandle(parent);return code;
}
int wmain(int argc,wchar_t**argv){
 std::wstring path,backend=L"vdd",deviceId;DWORD w=2560,h=1440,hz=120,parentId=0;
 for(int i=1;i<argc;++i){
  if(i+1>=argc)return 1;std::wstring a=argv[i],v=argv[++i];
  if(a==L"--status-file")path=v;else if(a==L"--backend")backend=v;
  else if(a==L"--device-id")deviceId=v;
  else if(a==L"--width")w=wcstoul(v.c_str(),nullptr,10);else if(a==L"--height")h=wcstoul(v.c_str(),nullptr,10);
  else if(a==L"--parent")parentId=wcstoul(v.c_str(),nullptr,10);
  else if(a==L"--refresh")hz=wcstoul(v.c_str(),nullptr,10);else return 1;
 }
 if(path.empty()||(backend!=L"vdd"&&backend!=L"lanscreen"))return 1;
 if(deviceId.size()!=32||deviceId.find_first_not_of(L"0123456789abcdefABCDEF")!=std::wstring::npos)return 1;
 HANDLE parent=parentId?OpenProcess(SYNCHRONIZE,FALSE,parentId):nullptr;
 if(parentId&&!parent)return 5;
 if(backend==L"lanscreen"){int code=RunPersistent(path,deviceId,w,h,hz,parent);if(code>=0)return code;}
 if(backend==L"vdd")EnsureModes(w,h);
 auto before=Displays();const wchar_t*hw=backend==L"vdd"?L"MttVDD\0":L"LanScreenDisplay\0";
 // Stable adapter identity lets Windows reuse its display configuration on reconnect.
 std::wstring instance=L"SideWave-"+deviceId+L"-"+backend;
 SW_DEVICE_CREATE_INFO info{};info.cbSize=sizeof(info);info.pszInstanceId=instance.c_str();
 info.pszzHardwareIds=hw;info.pszzCompatibleIds=hw;info.pszDeviceDescription=L"SideWave virtual monitor";
 info.CapabilityFlags=SWDeviceCapabilitiesRemovable|SWDeviceCapabilitiesSilentInstall|SWDeviceCapabilitiesDriverRequired;
 CreatedState state{CreateEventW(nullptr,TRUE,FALSE,nullptr),E_PENDING};HSWDEVICE device=nullptr;
 HRESULT r=SwDeviceCreate(L"SideWave",L"HTREE\\ROOT\\0",&info,0,nullptr,Created,&state,&device);
 if(SUCCEEDED(r)){DWORD wait=WaitForSingleObject(state.event,30000);r=wait==WAIT_OBJECT_0?state.result:HRESULT_FROM_WIN32(ERROR_TIMEOUT);}
 CloseHandle(state.event);
 if(FAILED(r)){if(device)SwDeviceClose(device);Write(path,L"ERROR|DRIVER_CREATE|"+std::to_wstring(unsigned(r)));return 2;}
 std::wstring display;
 for(int attempt=0;attempt<200&&display.empty();++attempt){
  for(DWORD i=0;i<64;++i){
   DISPLAY_DEVICEW d{};d.cb=sizeof(d);if(!EnumDisplayDevicesW(nullptr,i,&d,0))break;
   if(!before.count(d.DeviceName)&&(d.StateFlags&DISPLAY_DEVICE_ACTIVE)&&(wcsstr(d.DeviceString,L"Virtual")||wcsstr(d.DeviceString,L"LanScreen"))){display=d.DeviceName;break;}
  }
  if(display.empty())Sleep(100);
 }
 if(display.empty()){Write(path,L"ERROR|DISPLAY_ENUMERATION");SwDeviceClose(device);return 3;}
 if(!Apply(display,w,h,hz,path,0)){SwDeviceClose(device);return 4;}
 Serve(path,parent,[]{return false;},[&](DWORD nw,DWORD nh,DWORD nr,int id){Apply(display,nw,nh,nr,path,id);});
 SwDeviceClose(device);if(parent)CloseHandle(parent);return 0;
}
