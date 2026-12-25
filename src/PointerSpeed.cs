using System;
using System.IO;
using System.Runtime.InteropServices;
using System.Threading;
using Microsoft.Win32;

namespace SideWave {
// Physical panel size from the monitor's EDID, for the GDI device it is attached to.
static class PanelSize {
 [StructLayout(LayoutKind.Sequential)] struct Luid{public uint Low;public int High;}
 [StructLayout(LayoutKind.Sequential)] struct PathSource{public Luid Adapter;public uint Id;public uint ModeIndex;public uint Flags;}
 [StructLayout(LayoutKind.Sequential)] struct PathTarget{public Luid Adapter;public uint Id;public uint ModeIndex;public uint Technology;public uint Rotation;public uint Scaling;public uint RefreshNumerator,RefreshDenominator;public uint Scanline;public int Available;public uint Flags;}
 [StructLayout(LayoutKind.Sequential)] struct PathInfo{public PathSource Source;public PathTarget Target;public uint Flags;}
 [StructLayout(LayoutKind.Sequential,Size=64)] struct ModeInfo{public uint Type;}
 [StructLayout(LayoutKind.Sequential)] struct Header{public int Type;public uint Size;public Luid Adapter;public uint Id;}
 [StructLayout(LayoutKind.Sequential,CharSet=CharSet.Unicode)] struct SourceName{public Header Header;[MarshalAs(UnmanagedType.ByValTStr,SizeConst=32)]public string Device;}
 [StructLayout(LayoutKind.Sequential,CharSet=CharSet.Unicode)] struct TargetName{public Header Header;public uint Flags;public uint Technology;public ushort Manufacturer,Product;public uint Connector;[MarshalAs(UnmanagedType.ByValTStr,SizeConst=64)]public string Friendly;[MarshalAs(UnmanagedType.ByValTStr,SizeConst=128)]public string Path;}
 [DllImport("user32.dll")] static extern int GetDisplayConfigBufferSizes(uint flags,out uint paths,out uint modes);
 [DllImport("user32.dll")] static extern int QueryDisplayConfig(uint flags,ref uint paths,[Out]PathInfo[] path,ref uint modes,[Out]ModeInfo[] mode,IntPtr topology);
 [DllImport("user32.dll")] static extern int DisplayConfigGetDeviceInfo(ref SourceName request);
 [DllImport("user32.dll")] static extern int DisplayConfigGetDeviceInfo(ref TargetName request);
 [StructLayout(LayoutKind.Sequential)] struct Point{public int X,Y;}
 [StructLayout(LayoutKind.Sequential)] struct Rect{public int Left,Top,Right,Bottom;}
 [StructLayout(LayoutKind.Sequential,CharSet=CharSet.Unicode)] struct MonitorInfo{public int Size;public Rect Monitor,Work;public uint Flags;[MarshalAs(UnmanagedType.ByValTStr,SizeConst=32)]public string Device;}
 [DllImport("user32.dll")] static extern IntPtr MonitorFromPoint(Point p,uint flags);
 [DllImport("user32.dll",CharSet=CharSet.Unicode)] static extern bool GetMonitorInfo(IntPtr monitor,ref MonitorInfo info);

 public static string PrimaryDevice(){var i=new MonitorInfo();i.Size=Marshal.SizeOf(i);return GetMonitorInfo(MonitorFromPoint(new Point(),1),ref i)?i.Device:"";}
 // Width in millimetres of the monitor showing a GDI source such as \\.\DISPLAY1; 0 when unknown.
 public static int WidthMm(string device){
  try{
   uint pathCount,modeCount;if(GetDisplayConfigBufferSizes(2,out pathCount,out modeCount)!=0)return 0;
   var paths=new PathInfo[pathCount];var modes=new ModeInfo[modeCount];
   if(QueryDisplayConfig(2,ref pathCount,paths,ref modeCount,modes,IntPtr.Zero)!=0)return 0;
   for(int i=0;i<pathCount;i++){
    var source=new SourceName();source.Header.Type=1;source.Header.Size=(uint)Marshal.SizeOf(source);source.Header.Adapter=paths[i].Source.Adapter;source.Header.Id=paths[i].Source.Id;
    if(DisplayConfigGetDeviceInfo(ref source)!=0||!String.Equals(source.Device,device,StringComparison.OrdinalIgnoreCase))continue;
    var target=new TargetName();target.Header.Type=2;target.Header.Size=(uint)Marshal.SizeOf(target);target.Header.Adapter=paths[i].Target.Adapter;target.Header.Id=paths[i].Target.Id;
    if(DisplayConfigGetDeviceInfo(ref target)!=0)return 0;
    return EdidWidthMm(target.Path);
   }
  }catch(Exception e){Paths.Log("display","Panel size unavailable: "+e.Message);}
  return 0;
 }
 // \\?\DISPLAY#PHLC28B#5&10c277b1&1&UID4353#{guid} -> Enum\DISPLAY\PHLC28B\5&10c277b1&1&UID4353
 static int EdidWidthMm(string interfacePath){
  if(String.IsNullOrEmpty(interfacePath))return 0;
  string[] parts=interfacePath.Split('#');if(parts.Length<4)return 0;
  using(var key=Registry.LocalMachine.OpenSubKey(@"SYSTEM\CurrentControlSet\Enum\"+parts[0].Substring(parts[0].LastIndexOf('\\')+1)+@"\"+parts[1]+@"\"+parts[2]+@"\Device Parameters")){
   byte[] edid=key==null?null:key.GetValue("EDID") as byte[];
   if(edid==null||edid.Length<128)return 0;
   // The first detailed timing descriptor carries the image size in millimetres;
   // the basic block only in whole centimetres.
   if(edid[54]!=0||edid[55]!=0){int mm=edid[66]|((edid[68]&0xF0)<<4);if(mm>=100&&mm<=3000)return mm;}
   return edid[21]>=10?edid[21]*10:0;
  }
 }
}

// Windows keeps the virtual display's scale in its per-monitor settings but does not apply
// it again when the monitor is plugged into the adapter that stays installed, so the scale
// fell back to 100% on every connect or refresh change. SideWave remembers the scale the user
// chose and sets it again after plugging, through the DisplayConfig DPI requests the Settings
// app uses (steps relative to the recommended scale).
static class DisplayScale {
 [StructLayout(LayoutKind.Sequential)] struct Luid{public uint Low;public int High;}
 [StructLayout(LayoutKind.Sequential)] struct PathSource{public Luid Adapter;public uint Id;public uint ModeIndex;public uint Flags;}
 [StructLayout(LayoutKind.Sequential)] struct PathTarget{public Luid Adapter;public uint Id;public uint ModeIndex;public uint Technology;public uint Rotation;public uint Scaling;public uint RefreshNumerator,RefreshDenominator;public uint Scanline;public int Available;public uint Flags;}
 [StructLayout(LayoutKind.Sequential)] struct PathInfo{public PathSource Source;public PathTarget Target;public uint Flags;}
 [StructLayout(LayoutKind.Sequential,Size=64)] struct ModeInfo{public uint Type;}
 [StructLayout(LayoutKind.Sequential)] struct Header{public int Type;public uint Size;public Luid Adapter;public uint Id;}
 [StructLayout(LayoutKind.Sequential,CharSet=CharSet.Unicode)] struct SourceName{public Header Header;[MarshalAs(UnmanagedType.ByValTStr,SizeConst=32)]public string Device;}
 [StructLayout(LayoutKind.Sequential)] struct GetScale{public Header Header;public int Minimum,Current,Maximum;}
 [StructLayout(LayoutKind.Sequential)] struct SetScale{public Header Header;public int Relative;}
 [DllImport("user32.dll")] static extern int GetDisplayConfigBufferSizes(uint flags,out uint paths,out uint modes);
 [DllImport("user32.dll")] static extern int QueryDisplayConfig(uint flags,ref uint paths,[Out]PathInfo[] path,ref uint modes,[Out]ModeInfo[] mode,IntPtr topology);
 [DllImport("user32.dll")] static extern int DisplayConfigGetDeviceInfo(ref SourceName request);
 [DllImport("user32.dll")] static extern int DisplayConfigGetDeviceInfo(ref GetScale request);
 [DllImport("user32.dll")] static extern int DisplayConfigSetDeviceInfo(ref SetScale request);
 static readonly int[] Steps={100,125,150,175,200,225,250,300,350,400,450,500};
 static bool Source(string device,out Header header){
  header=new Header();uint pathCount,modeCount;if(GetDisplayConfigBufferSizes(2,out pathCount,out modeCount)!=0)return false;
  var paths=new PathInfo[pathCount];var modes=new ModeInfo[modeCount];
  if(QueryDisplayConfig(2,ref pathCount,paths,ref modeCount,modes,IntPtr.Zero)!=0)return false;
  for(int i=0;i<pathCount;i++){
   var name=new SourceName();name.Header.Type=1;name.Header.Size=(uint)Marshal.SizeOf(name);name.Header.Adapter=paths[i].Source.Adapter;name.Header.Id=paths[i].Source.Id;
   if(DisplayConfigGetDeviceInfo(ref name)==0&&String.Equals(name.Device,device,StringComparison.OrdinalIgnoreCase)){header=name.Header;return true;}
  }
  return false;
 }
 // Current scale in percent (0 when unknown); isDefault is true at the recommended scale.
 public static int Get(string device,out bool isDefault){
  isDefault=false;
  try{
   Header h;if(!Source(device,out h))return 0;
   var g=new GetScale();g.Header=h;g.Header.Type=-3;g.Header.Size=(uint)Marshal.SizeOf(g);
   if(DisplayConfigGetDeviceInfo(ref g)!=0)return 0;
   int index=-g.Minimum+g.Current;isDefault=g.Current==0;
   return index>=0&&index<Steps.Length?Steps[index]:0;
  }catch{return 0;}
 }
 public static bool Set(string device,int percent){
  try{
   Header h;if(!Source(device,out h))return false;
   var g=new GetScale();g.Header=h;g.Header.Type=-3;g.Header.Size=(uint)Marshal.SizeOf(g);
   if(DisplayConfigGetDeviceInfo(ref g)!=0)return false;
   int index=Array.IndexOf(Steps,percent);if(index<0)return false;
   int relative=index+g.Minimum;if(relative<g.Minimum||relative>g.Maximum)return false;
   var x=new SetScale();x.Header=h;x.Header.Type=-4;x.Header.Size=(uint)Marshal.SizeOf(x);x.Relative=relative;
   return DisplayConfigSetDeviceInfo(ref x)==0;
  }catch{return false;}
 }
}

// Windows moves the pointer by physical pixels, so on a denser receiver panel it covers
// less distance than on the sender's monitor. While the pointer is on the virtual display
// the pointer speed is raised by the pixel-pitch ratio and restored when it leaves. Changes
// are for this logon only and never saved to the profile: the saved speed stays the base,
// so a crash or sign-out cannot leave the user's setting changed.
sealed class PointerSpeedMatch:IDisposable {
 [StructLayout(LayoutKind.Sequential)] struct Point{public int X,Y;}
 [StructLayout(LayoutKind.Sequential)] struct Rect{public int Left,Top,Right,Bottom;}
 [StructLayout(LayoutKind.Sequential,CharSet=CharSet.Unicode)] struct MonitorInfo{public int Size;public Rect Monitor,Work;public uint Flags;[MarshalAs(UnmanagedType.ByValTStr,SizeConst=32)]public string Device;}
 delegate bool MonitorProc(IntPtr monitor,IntPtr dc,IntPtr rect,IntPtr data);
 [DllImport("user32.dll")] static extern bool EnumDisplayMonitors(IntPtr dc,IntPtr clip,MonitorProc proc,IntPtr data);
 [DllImport("user32.dll",CharSet=CharSet.Unicode)] static extern bool GetMonitorInfo(IntPtr monitor,ref MonitorInfo info);
 [DllImport("user32.dll")] static extern bool GetCursorPos(out Point p);
 [DllImport("user32.dll")] static extern IntPtr SetThreadDpiAwarenessContext(IntPtr context);
 [DllImport("user32.dll",EntryPoint="SystemParametersInfoW")] static extern bool GetSpeed(uint action,uint param,out int value,uint ini);
 [DllImport("user32.dll",EntryPoint="SystemParametersInfoW")] static extern bool SetSpeed(uint action,uint param,IntPtr value,uint ini);
 [DllImport("kernel32.dll")] static extern IntPtr CreateWaitableTimerExW(IntPtr attributes,IntPtr name,uint flags,uint access);
 [DllImport("kernel32.dll")] static extern bool SetWaitableTimer(IntPtr timer,ref long due,int period,IntPtr routine,IntPtr arg,bool resume);
 [DllImport("kernel32.dll")] static extern uint WaitForSingleObject(IntPtr handle,uint ms);
 [DllImport("kernel32.dll")] static extern bool CloseHandle(IntPtr handle);
 const uint GetMouseSpeed=0x70,SetMouseSpeed=0x71;
 // Pointer speed slider 1-20 to movement multiplier (without pointer precision).
 static readonly double[] Multiplier={0,1/32.0,1/16.0,1/8.0,2/8.0,3/8.0,4/8.0,5/8.0,6/8.0,7/8.0,1,1.25,1.5,1.75,2,2.25,2.5,2.75,3,3.25,3.5};
 static string Marker{get{return Path.Combine(Paths.Root,"pointer-speed.json");}}
 readonly string device;readonly double factor;
 volatile bool stopping;Thread thread;int applied;

 PointerSpeedMatch(string device,double factor){this.device=device;this.factor=factor;}
 // Pitch ratio of the sender's primary monitor to one virtual-display pixel on the receiver
 // panel; 0 when the sizes are unknown or close enough that nothing needs to change.
 public static double Factor(int hostMm,int hostPixels,int panelMm,int panelWidth,int panelHeight,int videoWidth,int videoHeight){
  if(hostMm<=0||hostPixels<=0||panelMm<=0||panelWidth<=0||panelHeight<=0||videoWidth<=0||videoHeight<=0)return 0;
  double fit=Math.Min((double)panelWidth/videoWidth,(double)panelHeight/videoHeight);
  double ratio=((double)hostMm/hostPixels)/((double)panelMm/panelWidth*fit);
  return ratio<0.25||ratio>4||Math.Abs(Math.Log(ratio))<Math.Log(1.1)?0:ratio;
 }
 public static int Target(int baseSpeed,double factor){
  baseSpeed=Math.Max(1,Math.Min(20,baseSpeed));double want=Math.Log(Multiplier[baseSpeed]*factor);int best=baseSpeed;
  for(int i=1;i<=20;i++)if(Math.Abs(Math.Log(Multiplier[i])-want)<Math.Abs(Math.Log(Multiplier[best])-want))best=i;
  return best;
 }
 public static PointerSpeedMatch Start(string device,double factor){
  if(factor<=0||String.IsNullOrEmpty(device))return null;
  var m=new PointerSpeedMatch(device,factor);
  m.thread=new Thread(m.Run){IsBackground=true,Name="Pointer speed",Priority=ThreadPriority.AboveNormal};m.thread.Start();
  Paths.Log("host","Pointer speed match on "+device+": x"+factor.ToString("0.00")+", speed "+SavedSpeed()+" -> "+Target(SavedSpeed(),factor));
  return m;
 }
 // The speed saved in the profile; runtime changes made here never touch it.
 static int SavedSpeed(){
  try{using(var key=Registry.CurrentUser.OpenSubKey(@"Control Panel\Mouse")){int v;if(key!=null&&int.TryParse(Convert.ToString(key.GetValue("MouseSensitivity")),out v)&&v>=1&&v<=20)return v;}}catch{}
  return 10;
 }
 static int CurrentSpeed(){int v;return GetSpeed(GetMouseSpeed,0,out v,0)?v:0;}
 // After a crash while the pointer was on the virtual display, put the saved speed back.
 public static void RecoverStale(){
  try{
   if(!File.Exists(Marker))return;int left;
   if(int.TryParse(File.ReadAllText(Marker).Trim(),out left)&&CurrentSpeed()==left){SetSpeed(SetMouseSpeed,0,new IntPtr(SavedSpeed()),0);Paths.Log("host","Restored pointer speed "+SavedSpeed()+" after an interrupted session.");}
   File.Delete(Marker);
  }catch(Exception e){Paths.Log("host","Pointer speed recovery failed: "+e.Message);}
 }
 void Apply(int speed){
  if(!SetSpeed(SetMouseSpeed,0,new IntPtr(speed),0))return;
  applied=speed;try{Paths.Atomic(Marker,speed.ToString());}catch{}
 }
 void Restore(){
  if(applied==0)return;
  // Leave a speed the user picked meanwhile alone.
  if(CurrentSpeed()==applied)SetSpeed(SetMouseSpeed,0,new IntPtr(SavedSpeed()),0);
  applied=0;try{File.Delete(Marker);}catch{}
 }
 Rect Find(){
  var found=new Rect();
  EnumDisplayMonitors(IntPtr.Zero,IntPtr.Zero,(h,dc,r,d)=>{var i=new MonitorInfo();i.Size=Marshal.SizeOf(i);if(GetMonitorInfo(h,ref i)&&String.Equals(i.Device,device,StringComparison.OrdinalIgnoreCase)){found=i.Monitor;return false;}return true;},IntPtr.Zero);
  return found;
 }
 void Run(){
  // Physical coordinates on every monitor.
  SetThreadDpiAwarenessContext(new IntPtr(-4));
  IntPtr timer=CreateWaitableTimerExW(IntPtr.Zero,IntPtr.Zero,2,0x1F0003);
  Rect area=new Rect();long nextLookup=0;
  try{
   while(!stopping){
    long due=-20000; // 2 ms
    if(timer!=IntPtr.Zero&&SetWaitableTimer(timer,ref due,0,IntPtr.Zero,IntPtr.Zero,false))WaitForSingleObject(timer,10);else Thread.Sleep(2);
    long now=Environment.TickCount;if(now>=nextLookup){area=Find();nextLookup=now+1000;}
    Point p;if(!GetCursorPos(out p))continue;
    bool inside=p.X>=area.Left&&p.X<area.Right&&p.Y>=area.Top&&p.Y<area.Bottom;
    if(inside&&applied==0){int target=Target(SavedSpeed(),factor);if(target!=SavedSpeed())Apply(target);}
    else if(!inside&&applied!=0)Restore();
   }
  }catch(Exception e){Paths.Log("host","Pointer speed match stopped: "+e.Message);}
  finally{Restore();if(timer!=IntPtr.Zero)CloseHandle(timer);}
 }
 public void Dispose(){stopping=true;if(thread!=null&&thread!=Thread.CurrentThread)thread.Join(1000);}
}
}
