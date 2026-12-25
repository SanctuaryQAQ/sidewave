using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;
using System.Net;
using System.Net.NetworkInformation;
using System.Net.Security;
using System.Net.Sockets;
using System.Reflection;
using System.Runtime.InteropServices;
using System.Security.Authentication;
using System.Security.Cryptography;
using System.Security.Cryptography.X509Certificates;
using System.Text;
using System.Threading;
using System.Web.Script.Serialization;
using System.Diagnostics;
using Microsoft.Win32.SafeHandles;

namespace SideWave {
static class Json {
 public static string Write(object o) { return new JavaScriptSerializer{MaxJsonLength=131072}.Serialize(o); }
 public static Dictionary<string,object> Read(string s) { return new JavaScriptSerializer{MaxJsonLength=131072,RecursionLimit=12}.Deserialize<Dictionary<string,object>>(s); }
 public static string S(Dictionary<string,object>d,string k,string v=""){object o;return d.TryGetValue(k,out o)&&o!=null?Convert.ToString(o):v;}
 public static int I(Dictionary<string,object>d,string k,int v=0){int n;return int.TryParse(S(d,k),out n)?n:v;}
 public static long L(Dictionary<string,object>d,string k){long n;return long.TryParse(S(d,k),out n)?n:0;}
 // Strict variants for requests: a missing field keeps its default, a wrong type is refused.
 public static bool Flag(Dictionary<string,object>d,string k,bool v){object o;if(!d.TryGetValue(k,out o))return v;if(o is bool)return (bool)o;throw new IOException("Expected boolean: "+k);}
 public static int Int(Dictionary<string,object>d,string k,int v){object o;if(!d.TryGetValue(k,out o))return v;if(o is int)return (int)o;throw new IOException("Expected integer: "+k);}
}
static class Paths {
 public static readonly string Root=Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData),"SideWave");
 public static readonly string Runtime=Path.Combine(Root,"sessions",Process.GetCurrentProcess().Id+"-"+Guid.NewGuid().ToString("N"));
 public static readonly string Bin=AppDomain.CurrentDomain.BaseDirectory;
 static readonly object atomicGate=new object();
 public static void Init(){Directory.CreateDirectory(Runtime);}
 // Copies settings and pairings from the pre-rename data folder once; that folder stays as a backup.
 public static void MigrateLegacy(){
  string legacy=Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData),"PyroScreen");
  if(!Directory.Exists(legacy)||File.Exists(Path.Combine(Root,"host.json"))||File.Exists(Path.Combine(Root,"client.json")))return;
  try{
   foreach(string file in Directory.GetFiles(legacy))if(!new[]{".log",".tmp"}.Contains(Path.GetExtension(file).ToLowerInvariant()))File.Copy(file,Path.Combine(Root,Path.GetFileName(file)),false);
  }catch(Exception e){Log("startup","Could not copy earlier settings: "+e.Message);}
 }
 // durable: on disk before the old file is replaced, so a power loss or a hung PC leaves
 // either the old or the new content. Statistics written every second do not need that.
 public static void Atomic(string path,string value,bool durable=false){Atomic(path,new UTF8Encoding(false).GetBytes(value),durable);}
 public static void Atomic(string path,byte[] value,bool durable){lock(atomicGate){
  string temp=path+".tmp";
  using(var f=new FileStream(temp,FileMode.Create,FileAccess.Write,FileShare.Read)){f.Write(value,0,value.Length);if(durable)f.Flush(true);}
  for(int i=0;i<8;i++){if(Native.MoveFileEx(temp,path,durable?9:1))return;Thread.Sleep(10);}
  try{File.Delete(temp);}catch{}throw new IOException("无法更新配置或诊断文件："+Path.GetFileName(path));
 }}
 // Runtime folders of earlier runs that were killed or lost with the power.
 public static void CleanupStaleSessions(){
  try{foreach(string folder in Directory.GetDirectories(Path.Combine(Root,"sessions"))){
   int pid;if(!int.TryParse(Path.GetFileName(folder).Split('-')[0],out pid)||Running(pid))continue;
   try{Directory.Delete(folder,true);}catch(IOException){}catch(UnauthorizedAccessException){}
  }}catch(Exception e){Log("app","Stale session cleanup: "+e.Message);}
 }
 static bool Running(int pid){try{using(var p=Process.GetProcessById(pid))return p.ProcessName.StartsWith("SideWave",StringComparison.OrdinalIgnoreCase)||pid==Process.GetCurrentProcess().Id;}catch(ArgumentException){return false;}catch{return true;}}
 public static void CleanupSession(){
  try{string parent=Path.GetFullPath(Path.Combine(Root,"sessions"))+Path.DirectorySeparatorChar;
   string current=Path.GetFullPath(Runtime);
   if(current.StartsWith(parent,StringComparison.OrdinalIgnoreCase)&&Directory.Exists(current))Directory.Delete(current,true);
  }catch(Exception e){Log("app","Session cleanup: "+e.Message);}
 }
 public static void Log(string role,string msg){
  try { lock(Root){string p=Path.Combine(Root,role+".log");if(File.Exists(p)&&new FileInfo(p).Length>2*1024*1024){if(File.Exists(p+".old"))File.Delete(p+".old");File.Move(p,p+".old");}File.AppendAllText(p,DateTime.UtcNow.ToString("o")+" "+msg+"\r\n");} }catch{}
 }
}
static class Native {
 [DllImport("kernel32.dll",CharSet=CharSet.Unicode)] public static extern bool MoveFileEx(string oldName,string newName,int flags);
 [DllImport("kernel32.dll")] static extern void GetSystemTimePreciseAsFileTime(out long time);
 public static long Now(){long n;GetSystemTimePreciseAsFileTime(out n);return (n-116444736000000000L)/10000;}
 [DllImport("user32.dll")] public static extern int GetSystemMetrics(int index);
}
class Settings {
 readonly object sync=new object();
 public string DeviceId=Guid.NewGuid().ToString("N");
 public string LastId="",LastIp="",LastPin="";
 public bool AutoConnect=true,StartWithWindows=false;
 public bool? NativeResolution=null;
 public bool VideoEncryption=false;
 public bool AllowTearing=false;
 public bool PacketProtection=false;
 public int ProtectionPacketBytes=32768;
 // Datagram pacing: -1 follows the link budget, 0 sends each frame as one burst.
 public int SendPacingMbps=-1;
 public bool CaptureBackpressure=false;
 public bool PipelinedSend=false;
 public bool SkipImmediateSend=false;
 // Experimental: send only changed regions; requires a receiver that decodes partial frames.
 public bool PartialFrames=false;
 // Full-resolution colour (4:4:4): sharper coloured text for about twice the codec
 // work and data of the default 4:2:0. Receivers without 4:2:0 always get 4:4:4.
 public bool Chroma444=false;
 // Experimental: the receiver shows the host pointer with its own hardware cursor.
 public bool ClientCursor=false;
 // Raise the pointer speed while it is on the virtual display so it moves the same
 // physical distance on a denser receiver panel; restored when it leaves.
 public bool MatchPointerSpeed=true;
 // Scale in percent the user chose for the virtual display; 0 leaves the Windows default.
 public int VirtualDisplayScale=0;
 // Capture a desktop update immediately; fixed-cadence repeats still fill gaps.
 public bool CaptureOnUpdate=true;
 // Lower the frame budget while the receiver loses frames; applies without a restart.
 public bool AdaptiveBitrate=true;
 public bool RioSend=false;
 public bool ConnectedUdp=false;
 public int SendBufferBytes=131072;
 public int SendWindow=64;
 public bool RioReceive=false;
 public int ReceiveCpu=-1;
 public bool UdpSegmentation=false;
 public int RendererVendor=0;
 public bool WaitablePresent=false;
 public int Width=2560,Height=1440,Fps=120,BudgetMbps=600;
 public string Backend="vdd";
 public Dictionary<string,string> Peers=new Dictionary<string,string>();
 // Options a running stream has to be restarted for. Local control uses the same names in camelCase.
 static readonly FieldInfo[] StreamFields=new[]{"VideoEncryption","PacketProtection","ProtectionPacketBytes","SendPacingMbps","CaptureBackpressure","PipelinedSend","SkipImmediateSend","PartialFrames","Chroma444","ClientCursor","CaptureOnUpdate","RioSend","RioReceive","ReceiveCpu","UdpSegmentation","ConnectedUdp","SendBufferBytes","SendWindow","AllowTearing"}.Select(n=>typeof(Settings).GetField(n)).ToArray();
 public static string ControlName(FieldInfo f){return Char.ToLowerInvariant(f.Name[0])+f.Name.Substring(1);}
 public static IEnumerable<FieldInfo> StreamOptions{get{return StreamFields;}}
 public void CopyStreamOptions(Settings from){foreach(var f in StreamFields)f.SetValue(this,f.GetValue(from));}
 public string StreamKey(){return String.Join("|",StreamFields.Select(f=>f.GetValue(this)));}
 static Settings Parse(string path){var value=new JavaScriptSerializer().Deserialize<Settings>(File.ReadAllText(path));if(value==null)throw new IOException("配置内容为空。");return value;}
 public static Settings Load(string role){
  string path=Path.Combine(Paths.Root,role+".json");
  try{return Parse(path);}
  catch(FileNotFoundException){return new Settings();}catch(DirectoryNotFoundException){return new Settings();}
  catch(Exception e){
   try{var value=Parse(path+".bak");Paths.Log("startup",role+" settings unreadable ("+e.Message+"); restored the last good copy.");return value;}catch{}
   throw new IOException("无法读取 "+role+" 配置，请打开诊断。原有配对不会被覆盖。",e);
  }
 }
 public void Save(string role){lock(sync){string path=Path.Combine(Paths.Root,role+".json"),text=Json.Write(this);Paths.Atomic(path,text,true);Paths.Atomic(path+".bak",text,true);}}
 public void ForgetTokens(string role){lock(sync){Peers.Clear();LastId="";LastPin="";LastIp="";Save(role);}}
 public void SaveToken(string id,byte[] token){
  lock(sync)Peers[id]=Convert.ToBase64String(ProtectedData.Protect(token,null,DataProtectionScope.CurrentUser));
 }
 public byte[] Token(string id){
  lock(sync){
  string s;if(!Peers.TryGetValue(id,out s))return null;
  try{return ProtectedData.Unprotect(Convert.FromBase64String(s),null,DataProtectionScope.CurrentUser);}catch{return null;}}
 }
}
static class Secrets {
 public static byte[] Random(int n){byte[] b=new byte[n];using(var r=RandomNumberGenerator.Create())r.GetBytes(b);return b;}
 public static string PairCode(){
  const string alphabet="ABCDEFGHJKLMNPQRSTUVWXYZ23456789";
  byte[] b=Random(10);var sb=new StringBuilder();int bits=0,buffer=0;
  foreach(byte x in b){buffer=(buffer<<8)|x;bits+=8;while(bits>=5){bits-=5;sb.Append(alphabet[(buffer>>bits)&31]);}}
  return sb.ToString();
 }
 public static byte[] CodeKey(string code){
  string s=(code??"").Replace("-","").Replace(" ","").ToUpperInvariant();
  if(s.Length!=16||s.Any(c=>!"ABCDEFGHJKLMNPQRSTUVWXYZ23456789".Contains(c)))throw new Exception("配对码应为客户端显示的 16 位字符。");
  using(var h=SHA256.Create())return h.ComputeHash(Encoding.UTF8.GetBytes("SideWave pairing v1|"+s));
 }
 public static string Pin(X509Certificate c){using(var h=SHA256.Create())return Convert.ToBase64String(h.ComputeHash(c.GetRawCertData()));}
 public static string Mac(byte[]key,string text){using(var h=new HMACSHA256(key))return Convert.ToBase64String(h.ComputeHash(Encoding.UTF8.GetBytes(text)));}
 public static bool Equal(string a,string b){
  if(a==null||b==null)return false;byte[] x=Encoding.UTF8.GetBytes(a),y=Encoding.UTF8.GetBytes(b);
  int diff=x.Length^y.Length;for(int i=0;i<Math.Min(x.Length,y.Length);++i)diff|=x[i]^y[i];return diff==0;
 }
 public static X509Certificate2 Certificate(){
  string p=Path.Combine(Paths.Root,"client-cert.dpapi");
  if(File.Exists(p))return new X509Certificate2(ProtectedData.Unprotect(File.ReadAllBytes(p),null,DataProtectionScope.CurrentUser),"",X509KeyStorageFlags.UserKeySet);
  using(var rsa=RSA.Create(2048)){
   var req=new CertificateRequest("CN=SideWave LAN client",rsa,HashAlgorithmName.SHA256,RSASignaturePadding.Pkcs1);
   req.CertificateExtensions.Add(new X509BasicConstraintsExtension(false,false,0,true));
   req.CertificateExtensions.Add(new X509KeyUsageExtension(X509KeyUsageFlags.DigitalSignature,true));
   using(var cert=req.CreateSelfSigned(DateTimeOffset.UtcNow.AddDays(-2),DateTimeOffset.UtcNow.AddYears(10))){
    byte[] pfx=cert.Export(X509ContentType.Pfx,"");Paths.Atomic(p,ProtectedData.Protect(pfx,null,DataProtectionScope.CurrentUser),true);
    return new X509Certificate2(pfx,"",X509KeyStorageFlags.UserKeySet);
   }
  }
 }
}
class Wire:IDisposable {
 readonly TcpClient tcp;readonly SslStream tls;
 public string Pin;
 public Wire(TcpClient t,bool server,X509Certificate2 cert,string expectedPin){
  tcp=t;tcp.NoDelay=true;tcp.ReceiveTimeout=15000;tcp.SendTimeout=15000;
  tls=new SslStream(tcp.GetStream(),false,(sender,c,chain,error)=>{
   if(server)return true; // Host identity is proved by the paired HMAC below.
   if(c==null)return false;Pin=Secrets.Pin(c);return String.IsNullOrEmpty(expectedPin)||Secrets.Equal(Pin,expectedPin);
  });
  if(server)tls.AuthenticateAsServer(cert,false,SslProtocols.Tls12,false);
  else tls.AuthenticateAsClient("SideWave",null,SslProtocols.Tls12,false);
  tls.ReadTimeout=15000;tls.WriteTimeout=15000;
 }
 public void Send(object value){
  byte[] b=Encoding.UTF8.GetBytes(Json.Write(value));if(b.Length>32768)throw new IOException("Control message too large.");
  byte[] h=BitConverter.GetBytes(IPAddress.HostToNetworkOrder(b.Length));tls.Write(h,0,4);tls.Write(b,0,b.Length);tls.Flush();
 }
 void Full(byte[] b){int n=0;while(n<b.Length){int r=tls.Read(b,n,b.Length-n);if(r==0)throw new IOException("Peer disconnected.");n+=r;}}
 public Dictionary<string,object> Read(){
  byte[] h=new byte[4];Full(h);int n=IPAddress.NetworkToHostOrder(BitConverter.ToInt32(h,0));
  if(n<2||n>32768)throw new IOException("Invalid control message length.");byte[] b=new byte[n];Full(b);return Json.Read(Encoding.UTF8.GetString(b));
 }
 public Dictionary<string,object> Call(object v){Send(v);var r=Read();if(Json.S(r,"type")=="error")throw new Exception(Json.S(r,"message"));return r;}
 public void SetReceiveTimeout(int milliseconds){tcp.ReceiveTimeout=milliseconds;tls.ReadTimeout=milliseconds;}
 public void Dispose(){try{tls.Dispose();}catch{}try{tcp.Close();}catch{}}
}
class Peer {
 public string Id{get;set;}public string Name{get;set;}public string Ip{get;set;}public int Width{get;set;}public int Height{get;set;}public int Hz{get;set;}public DateTime Seen{get;set;}
 public override string ToString(){return Name+"   ·   "+Ip+"   ·   "+Width+" × "+Height;}
}
class Discovery:IDisposable {
 UdpClient udp;volatile bool stop;
 readonly object scanGate=new object();
 readonly Dictionary<string,UdpClient> adapters=new Dictionary<string,UdpClient>();
 public event Action<Peer> Found;
 readonly string id;readonly Func<object> info;
 public Discovery(string deviceId,Func<object> clientInfo){
  id=deviceId;info=clientInfo;
  udp=clientInfo!=null?new UdpClient(new IPEndPoint(IPAddress.Any,55167)):new UdpClient(0);
  udp.EnableBroadcast=true;udp.Client.ReceiveTimeout=1000;
  Listen(udp);
 }
 void Listen(UdpClient socket){new Thread(()=>Loop(socket)){IsBackground=true,Name="LAN discovery"}.Start();}
 void Loop(UdpClient socket){
  while(!stop){try{
   IPEndPoint ep=new IPEndPoint(IPAddress.Any,0);byte[] b=socket.Receive(ref ep);if(b.Length>2048)continue;
   var m=Json.Read(Encoding.UTF8.GetString(b));string type=Json.S(m,"type");
   if(Json.I(m,"protocol")!=1)continue;
   if(type=="find"&&info!=null){byte[] reply=Encoding.UTF8.GetBytes(Json.Write(info()));socket.Send(reply,reply.Length,ep);}
   else if(type=="client"&&info==null){
    string peerId=Json.S(m,"id");Guid parsed;if(!Guid.TryParse(peerId,out parsed)||peerId==id)continue;
    var p=new Peer{Id=peerId,Ip=ep.Address.ToString(),Name=Json.S(m,"name").Substring(0,Math.Min(80,Json.S(m,"name").Length)),
     Width=Json.I(m,"width"),Height=Json.I(m,"height"),Hz=Json.I(m,"hz"),Seen=DateTime.UtcNow};
    if(p.Width<640||p.Width>7680||p.Height<480||p.Height>4320)continue;
    var handler=Found;if(handler!=null)handler(p);
   }
  }catch(SocketException e){if(stop||socket.Client==null)break;if(e.SocketErrorCode!=SocketError.TimedOut&&e.SocketErrorCode!=SocketError.ConnectionReset)Thread.Sleep(200);}catch(ObjectDisposedException){break;}catch{}}
 }
 public void Scan(string manual=""){
  byte[] b=Encoding.UTF8.GetBytes(Json.Write(new{type="find",protocol=1,id=id}));
  lock(scanGate){
   if(stop||info!=null)return;
   var targets=new Dictionary<string,IPAddress>();
   try{foreach(var nic in NetworkInterface.GetAllNetworkInterfaces()){
    if(nic.OperationalStatus!=OperationalStatus.Up||nic.NetworkInterfaceType==NetworkInterfaceType.Loopback)continue;
    try{foreach(var a in nic.GetIPProperties().UnicastAddresses){
     if(a.Address.AddressFamily!=AddressFamily.InterNetwork||a.IPv4Mask==null||IPAddress.IsLoopback(a.Address))continue;
     byte[] ip=a.Address.GetAddressBytes(),mask=a.IPv4Mask.GetAddressBytes();
     // /31 and /32 links have no IPv4 broadcast address.
     if(mask[0]==255&&mask[1]==255&&mask[2]==255&&mask[3]>=254)continue;
     for(int i=0;i<4;++i)ip[i]=(byte)(ip[i]|~mask[i]);
     targets[a.Address.ToString()]=new IPAddress(ip);
    }}catch(NetworkInformationException){}
   }}catch(NetworkInformationException){return;}
   foreach(string old in adapters.Keys.Where(k=>!targets.ContainsKey(k)).ToArray()){adapters[old].Close();adapters.Remove(old);}
   foreach(var target in targets)try{
    UdpClient socket;
    if(!adapters.TryGetValue(target.Key,out socket)){
     // Keep replies on the requesting LAN interface, including with VPNs or multiple NICs.
     socket=new UdpClient(new IPEndPoint(IPAddress.Parse(target.Key),0));
     socket.EnableBroadcast=true;socket.Client.ReceiveTimeout=1000;adapters.Add(target.Key,socket);Listen(socket);
    }
    socket.Send(b,b.Length,new IPEndPoint(target.Value,55167));
   }catch(SocketException){}catch(ObjectDisposedException){}
   if(targets.Count==0)try{udp.Send(b,b.Length,new IPEndPoint(IPAddress.Broadcast,55167));}catch(SocketException){}
   IPAddress address;
   if(!String.IsNullOrWhiteSpace(manual)&&IPAddress.TryParse(manual,out address)&&address.AddressFamily==AddressFamily.InterNetwork)
    try{udp.Send(b,b.Length,new IPEndPoint(address,55167));}catch(SocketException){}
   }
 }
 public void Dispose(){lock(scanGate){stop=true;udp.Close();foreach(var socket in adapters.Values)socket.Close();adapters.Clear();}}
}
class EngineExitState {
 public readonly object Gate=new object();public Process Process;public string LastError="";public bool Intentional,Logged;
 readonly ManualResetEventSlim stderrDrained=new ManualResetEventSlim(false);
 public void Error(string line){if(line==null){stderrDrained.Set();return;}lock(Gate)LastError=line.Length>2048?line.Substring(line.Length-2048):line;}
 public void Drain(){stderrDrained.Wait(200);}
 public string Summary(int pid,int code){lock(Gate)return "Video component exited: pid="+pid+" code="+code+" (0x"+unchecked((uint)code).ToString("X8")+") intentional="+Intentional+(LastError==""?"":" last stderr: "+LastError);}
}
class Engine:IDisposable {
 readonly object gate=new object();bool disposed;
 volatile Process process;readonly string exe;readonly string role;EngineExitState diagnostic=new EngineExitState();
 public string ExitDiagnostic{get{return Describe(diagnostic);}}
 // Exit summary of a finished run, logged once; empty while it is running.
 string Describe(EngineExitState run){
  var current=run.Process;if(current==null)return "";
  try{if(!current.HasExited)return "";int code=current.ExitCode;
   run.Drain();lock(run.Gate){string summary=run.Summary(current.Id,code);
    if(!run.Logged){run.Logged=true;Paths.Log(role,summary);}return summary;}
  }catch{return "";}
 }
 public bool Alive{get{var current=process;if(current==null)return false;try{return !current.HasExited;}catch{return false;}}}
 public int Pid{get{var current=process;if(current==null)return 0;try{return current.HasExited?0:current.Id;}catch{return 0;}}}
 public int? ExitCode{get{var current=process;if(current==null)return null;try{return current.HasExited?(int?)current.ExitCode:null;}catch{return null;}}}
 public Engine(string name,string r){exe=Path.Combine(Paths.Bin,name);role=r;}
 public void Start(string args){
  Stop();if(!File.Exists(exe))throw new FileNotFoundException("缺少视频组件",exe);
  var si=new ProcessStartInfo(exe,args){UseShellExecute=false,CreateNoWindow=true,WorkingDirectory=Paths.Bin,
    RedirectStandardError=true,RedirectStandardOutput=true,RedirectStandardInput=true};
  si.EnvironmentVariables["SIDEWAVE_RUNTIME"]=Paths.Runtime;
  // The installed RTSS Vulkan manifest defines this per-process opt-out.
  si.EnvironmentVariables["DISABLE_RTSS_LAYER"]="1";
  si.EnvironmentVariables["RTSSHooksProfileOverride"]="EnableHooking,0";
  // Each process owns its diagnostics; late callbacks from a disposed run
  // must never overwrite the restarted sender's last error.
  var run=new EngineExitState();diagnostic=run;
  var child=new Process{StartInfo=si};
  run.Process=child;
  child.ErrorDataReceived+=(s,e)=>{run.Error(e.Data);if(e.Data!=null)Paths.Log(role,e.Data);};
  child.OutputDataReceived+=(s,e)=>{};
  lock(gate){if(disposed)throw new ObjectDisposedException(role);child.Start();process=child;}
  // Explicitly choose the streaming engine's scheduling class. Scheduled
  // launchers can otherwise propagate BelowNormal into capture and rendering.
  try{child.PriorityClass=ProcessPriorityClass.High;}catch(Exception e){Paths.Log(role,"Native scheduling priority unavailable: "+e.Message);}
  child.BeginErrorReadLine();child.BeginOutputReadLine();
  // A component that already failed cannot join the job; Ensure reports why it exited.
  if(!ChildJob.Attach(child)&&!child.HasExited){Stop();throw new Exception("无法建立视频组件的自动清理任务。");}
 }
 public void Ensure(){if(!Alive)throw new Exception("视频组件已退出。"+ExitDiagnostic);}
 // Runtime adjustment for a running engine; a line it does not know is ignored.
 public void Command(string line){
  var current=process;
  try{if(current!=null&&!current.HasExited){current.StandardInput.WriteLine(line);current.StandardInput.Flush();}}
  catch(Exception e){Paths.Log(role,"Engine command failed: "+e.Message);}
 }
 // Called by the owner and, on exit, by another thread: only one of them gets the process.
 public void Stop(){
  Process current;EngineExitState run;lock(gate){current=process;run=diagnostic;process=null;}
  if(current==null)return;
  try{
   // An already exited process failed before Stop was requested; keep that distinction in the log.
   if(!current.HasExited){
    lock(run.Gate)run.Intentional=true;
    // The receiver closes through its window, the windowless sender on request.
    if(!current.CloseMainWindow())current.StandardInput.WriteLine("quit");
    if(!current.WaitForExit(1200))current.Kill();current.WaitForExit(3000);
   }
  }catch{try{if(!current.HasExited){current.Kill();current.WaitForExit(3000);}}catch{}}
  Describe(run);current.Dispose();
 }
 public void Dispose(){lock(gate)disposed=true;Stop();}
 public static string Q(string s){if(s.Contains("\"")||s.Contains("\0"))throw new ArgumentException();return "\""+s+"\"";}
}
// Decides when failed video components (sender or receiver) are restarted.
// A short-lived successful restart must not reset the crash-loop budget.
// Explicit user Apply/Stop resets it; sustained healthy video resets it later.
// GPU faults are counted apart and survive healthy video: each one may have
// cost a display driver reset, so a second one within 30 minutes stops
// automatic recovery instead of resetting the GPU every minute or two, and a
// restart after one first gives the driver time to recover.
class VideoRecovery {
 public const int GpuFaultWindowMinutes=30,GpuRecoverySeconds=10;
 // Exit code of a receiver whose display device was lost.
 public const int ReceiverDeviceLost=9;
 public int Attempts{get;private set;}
 public bool Pending{get;private set;}
 public bool GpuStopped{get;private set;}
 public bool Exhausted{get{return Attempts>=3||GpuStopped;}}
 DateTime next,healthySince=DateTime.MinValue,lastGpuFault=DateTime.MinValue;
 public void Reset(){ResetRetries();GpuStopped=false;lastGpuFault=DateTime.MinValue;}
 void ResetRetries(){Attempts=0;Pending=false;healthySince=DateTime.MinValue;}
 public bool Failed(DateTime now){return Failed(now,false);}
 public bool Failed(DateTime now,bool gpuFault){
  healthySince=DateTime.MinValue;if(Pending)return false;Pending=true;next=now.AddSeconds(1<<Attempts);
  if(gpuFault){
   if(lastGpuFault!=DateTime.MinValue&&(now-lastGpuFault).TotalMinutes<GpuFaultWindowMinutes)GpuStopped=true;
   lastGpuFault=now;if(next<now.AddSeconds(GpuRecoverySeconds))next=now.AddSeconds(GpuRecoverySeconds);
  }
  return true;
 }
 public bool TryAttempt(DateTime now){if(!Pending||Exhausted||now<next)return false;++Attempts;next=now.AddSeconds(1<<Attempts);return true;}
 public void Recovered(DateTime now){Pending=false;healthySince=now;}
 public void Healthy(DateTime now){if(healthySince==DateTime.MinValue)healthySince=now;if((now-healthySince).TotalSeconds>=60)ResetRetries();}
 // Sender exits that follow a GPU fault: encode submission (14), waiting for
 // or packetising encoder output (15, 17), the D3D11 wait on encoder work (18),
 // or capture failing because the device was removed, hung or reset (20).
 // Capture access lost on a desktop switch (0x887A0026) is not one.
 public static bool IsGpuFault(int? code,string diagnostic){
  if(code==14||code==15||code==17||code==18)return true;
  if(code!=20||diagnostic==null)return false;
  string d=diagnostic.ToLowerInvariant();
  return d.Contains("0x887a0005")||d.Contains("0x887a0006")||d.Contains("0x887a0007")||d.Contains("0x887a0020");
 }
}
// Lowers the sender's frame budget while the receiver loses frames and probes
// back up once delivery is clean. A cut that does not reduce loss (a faulty
// adapter, Wi-Fi, a lossy switch) is undone and suspended, so loss that the
// budget cannot fix never drains quality.
class AdaptiveBitrate {
 public const double Floor=0.5,Cut=0.85,Step=0.05,LossyRatio=0.04,CleanRatio=0.01;
 public double Scale{get;private set;}
 public double LastLoss{get;private set;}
 long started,incomplete;int lossy,clean,verify;
 double scaleBeforeCut,lossAtCut,verifyFrames,verifyLost;DateTime suspendedUntil;
 public AdaptiveBitrate(){Reset();}
 public void Reset(){Scale=1;LastLoss=0;started=-1;incomplete=0;lossy=clean=verify=0;suspendedUntil=DateTime.MinValue;}
 // Cumulative receiver counters sampled about once per second; true when Scale changed.
 public bool Observe(DateTime now,long startedFrames,long incompleteFrames){
  if(started<0||startedFrames<started||incompleteFrames<incomplete){started=startedFrames;incomplete=incompleteFrames;return false;}
  long frames=startedFrames-started,lost=incompleteFrames-incomplete;started=startedFrames;incomplete=incompleteFrames;
  // An idle desktop or a stalled link is not a bitrate signal.
  if(frames<20)return false;
  LastLoss=(double)lost/frames;double before=Scale;
  if(verify>0){
   verifyFrames+=frames;verifyLost+=lost;
   if(--verify>0)return false;
   double after=verifyLost/verifyFrames;
   if(after>=LossyRatio&&after>=lossAtCut*0.6){Scale=scaleBeforeCut;suspendedUntil=now.AddSeconds(60);}
   lossy=clean=0;return Scale!=before;
  }
  if(LastLoss>=LossyRatio){
   clean=0;
   if(++lossy>=2&&Scale>Floor&&now>=suspendedUntil){lossy=0;scaleBeforeCut=Scale;lossAtCut=LastLoss;Scale=Math.Max(Floor,Scale*Cut);verify=3;verifyFrames=verifyLost=0;}
  }else{
   lossy=0;
   if(LastLoss>=CleanRatio)clean=0;
   else if(++clean>=5&&Scale<1){clean=0;Scale=Math.Min(1,Scale+Step);}
  }
  return Scale!=before;
 }
}
static class NetworkLink {
 public static int Mbps(IPAddress address){
  foreach(var adapter in NetworkInterface.GetAllNetworkInterfaces())try{
   if(adapter.OperationalStatus==OperationalStatus.Up&&adapter.GetIPProperties().UnicastAddresses.Any(a=>a.Address.Equals(address)))
    return (int)Math.Min(100000,Math.Max(0,adapter.Speed/1000000));
  }catch{}
  return 0;
 }
}
static class ChildJob {
 [StructLayout(LayoutKind.Sequential)]struct Basic {
  public long processTime,jobTime;public uint flags;public UIntPtr min,max;public uint count;public UIntPtr affinity;public uint priority,scheduling;
 }
 [StructLayout(LayoutKind.Sequential)]struct Io {public ulong read,write,other,readBytes,writeBytes,otherBytes;}
 [StructLayout(LayoutKind.Sequential)]struct Extended {public Basic basic;public Io io;public UIntPtr processMemory,jobMemory,peakProcess,peakJob;}
 [DllImport("kernel32.dll",CharSet=CharSet.Unicode)]static extern IntPtr CreateJobObject(IntPtr security,string name);
 [DllImport("kernel32.dll")]static extern bool SetInformationJobObject(IntPtr job,int type,ref Extended info,uint length);
 [DllImport("kernel32.dll")]static extern bool AssignProcessToJobObject(IntPtr job,IntPtr process);
 static readonly SafeFileHandle job=Create();
 static SafeFileHandle Create(){
  var handle=new SafeFileHandle(CreateJobObject(IntPtr.Zero,null),true);
  var limits=new Extended();limits.basic.flags=0x2000;
  if(handle.IsInvalid||!SetInformationJobObject(handle.DangerousGetHandle(),9,ref limits,(uint)Marshal.SizeOf(limits)))throw new IOException("无法创建视频组件清理任务。");
  return handle;
 }
 public static bool Attach(Process p){return AssignProcessToJobObject(job.DangerousGetHandle(),p.Handle);}
}
class DisplayLease:IDisposable {
 Process lease;
 readonly string deviceId;
 public DisplayLease(string identity){Guid value;if(!Guid.TryParse(identity,out value))throw new ArgumentException("Invalid display identity.");deviceId=value.ToString("N");}
 readonly string status=Path.Combine(Paths.Runtime,"display-"+Guid.NewGuid().ToString("N")+".status");int request;
 public string Display;public int Hz,Width,Height;
 public bool Alive{get{try{return lease!=null&&!lease.HasExited;}catch{return false;}}}
 public void Apply(int w,int h,int fps,string backend){
  int id=Alive?++request:0;
  if(id==0){
   // Without this check a missing driver only surfaces as a vague error after a long wait.
   if(backend=="vdd"&&Directory.GetDirectories(Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.Windows),"System32","DriverStore","FileRepository"),"mttvdd.inf_*").Length==0)
    throw new IOException("未安装虚拟显示驱动。请点击“虚拟屏驱动”完成安装后再连接。");
   // A component that ended leaves its last status behind; it must not answer for the new one.
   request=0;if(lease!=null){lease.Dispose();lease=null;}ClearFiles();
   string args="--backend "+backend+" --device-id "+deviceId+" --status-file "+Engine.Q(status)+" --width "+w+" --height "+h+" --refresh "+fps+" --parent "+Process.GetCurrentProcess().Id;
   bool admin=new System.Security.Principal.WindowsPrincipal(System.Security.Principal.WindowsIdentity.GetCurrent()).IsInRole(System.Security.Principal.WindowsBuiltInRole.Administrator);
   var info=new ProcessStartInfo(Path.Combine(Paths.Bin,"SideWave-Display.exe"),args){WorkingDirectory=Paths.Bin,WindowStyle=ProcessWindowStyle.Hidden,UseShellExecute=!admin,CreateNoWindow=true};
   if(!admin)info.Verb="runas";
   lease=Process.Start(info);
   if(admin&&!ChildJob.Attach(lease)){lease.Kill();throw new IOException("无法建立虚拟屏清理任务。");}
  }else Paths.Atomic(status+".mode",id+"|"+w+"|"+h+"|"+fps);
  DateTime end=DateTime.UtcNow.AddSeconds(35);
  while(DateTime.UtcNow<end){
   bool running=Alive;string text=ReadStatus();
   if(text!=null){
    string[] p=text.Trim().Split('|');
    if(p.Length>=6&&p[0]=="READY"&&p[5]==id.ToString()){
     Display=p[1];Width=int.Parse(p[2]);Height=int.Parse(p[3]);Hz=int.Parse(p[4]);return;
    }
    if(p.Length>=2&&p[0]=="ERROR"&&(id==0||(p.Length>=3&&p[2]==id.ToString())))throw new Exception("虚拟屏："+String.Join(" · ",p.Skip(1))+"。请安装驱动或选择驱动支持的模式。");
   }
   // Checked before the read above, so the reason a component left behind is reported first.
   if(!running)throw new IOException("虚拟屏组件已退出。");
   Thread.Sleep(100);
  }throw new Exception("等待虚拟屏超时。");
 }
 // The component replaces this file while we read it: share it for deletion and retry on conflict.
 string ReadStatus(){
  try{using(var f=new FileStream(status,FileMode.Open,FileAccess.Read,FileShare.ReadWrite|FileShare.Delete))using(var r=new StreamReader(f,Encoding.Unicode))return r.ReadToEnd();}
  catch(IOException){return null;}catch(UnauthorizedAccessException){return null;}
 }
 public void Dispose(){
  if(lease!=null){try{File.WriteAllText(status+".stop","stop");if(!lease.WaitForExit(5000)){Paths.Log("display","Virtual display component did not stop in time.");lease.Kill();}}catch{}lease.Dispose();lease=null;}
  ClearFiles();
 }
 void ClearFiles(){foreach(string path in new[]{status,status+".stop",status+".mode"})try{File.Delete(path);}catch{}}
}
static class VideoSecret {
 public static readonly int[] FrameRates={60,120,165,240};
 public static string Save(byte[] secret,string role){
  if(secret.Length!=44)throw new IOException("Invalid video secret.");string p=Path.Combine(Paths.Runtime,role+"-video.dpapi");
  File.WriteAllBytes(p,ProtectedData.Protect(secret,null,DataProtectionScope.CurrentUser));return p;
 }
 // Scales a panel mode into the supported 3840x2160 envelope while keeping its aspect ratio.
 public static void FitMode(ref int w,ref int h){
  if(w>3840||h>2160){double s=Math.Min(3840.0/w,2160.0/h);w=(int)(w*s);h=(int)(h*s);}
  w&=~1;h&=~1;
 }
 public static void ValidateMode(int w,int h,int fps){
  if(w<640||w>3840||h<480||h>2160||w%2!=0||h%2!=0||!FrameRates.Contains(fps))throw new IOException("Unsupported display mode.");
 }
}
}
