using System;
using System.IO;
using System.Reflection;
using System.Threading;
namespace SideWave {
class SenderRecoveryTests {
 static int checks;
 static void Check(bool value,string message){++checks;if(!value)throw new Exception(message);}
 static void Policy(){
  var p=new VideoRecovery();DateTime t=new DateTime(2026,10,7,0,0,0,DateTimeKind.Utc);
  Check(p.Failed(t),"First exit was not observed.");
  Check(!p.Failed(t.AddMilliseconds(50)),"Exit was reported twice.");
  Check(!p.TryAttempt(t.AddMilliseconds(999)),"Restart had no backoff.");
  Check(p.TryAttempt(t.AddSeconds(1)),"First retry missing.");
  Check(!p.TryAttempt(t.AddSeconds(2)),"Second retry was too early.");
  Check(p.TryAttempt(t.AddSeconds(3)),"Second retry missing.");
  Check(!p.TryAttempt(t.AddSeconds(6)),"Third retry was too early.");
  Check(p.TryAttempt(t.AddSeconds(7)),"Third retry missing.");
  Check(p.Exhausted&&!p.TryAttempt(t.AddHours(1)),"Crash loop exceeded three retries.");
  p.Recovered(t.AddSeconds(8));p.Healthy(t.AddSeconds(67));
  Check(p.Attempts==3,"Short-lived recovery reset the retry budget.");
  Check(p.Failed(t.AddSeconds(67))&&!p.TryAttempt(t.AddHours(2)),"Fourth crash restarted automatically.");
  p.Reset();Check(!p.Pending&&!p.Exhausted&&p.Attempts==0,"Explicit stop did not cancel recovery.");
  p.Failed(t);p.TryAttempt(t.AddSeconds(1));p.Recovered(t.AddSeconds(2));p.Healthy(t.AddSeconds(62));
  Check(p.Attempts==0&&!p.Pending,"Healthy video did not replenish retry budget.");
 }
 static void GpuPolicy(){
  DateTime t=new DateTime(2026,12,15,13,30,0,DateTimeKind.Utc);
  Check(VideoRecovery.IsGpuFault(15,"")&&VideoRecovery.IsGpuFault(18,"")&&VideoRecovery.IsGpuFault(14,"")&&VideoRecovery.IsGpuFault(17,""),"Encoder GPU failure not classified.");
  Check(VideoRecovery.IsGpuFault(20,"Desktop Duplication AcquireNextFrame failed: 0x887a0005"),"Removed device not classified.");
  Check(!VideoRecovery.IsGpuFault(20,"Desktop Duplication AcquireNextFrame failed: 0x887a0026"),"Desktop switch counted as GPU fault.");
  Check(!VideoRecovery.IsGpuFault(22,"UDP send failed: 10055")&&!VideoRecovery.IsGpuFault(null,"")&&!VideoRecovery.IsGpuFault(-1,""),"Non-GPU exit counted as GPU fault.");
  var p=new VideoRecovery();
  Check(p.Failed(t,true)&&!p.GpuStopped,"First GPU fault stopped recovery.");
  Check(!p.TryAttempt(t.AddSeconds(9)),"Restart did not wait for the driver to recover.");
  Check(p.TryAttempt(t.AddSeconds(10)),"Restart after the first GPU fault missing.");
  p.Recovered(t.AddSeconds(11));p.Healthy(t.AddSeconds(11));p.Healthy(t.AddSeconds(80));
  Check(p.Attempts==0&&!p.Pending,"Healthy video did not replenish ordinary retries.");
  Check(p.Failed(t.AddMinutes(5),true)&&p.GpuStopped&&p.Exhausted,"Second GPU fault within the window did not stop recovery.");
  Check(!p.TryAttempt(t.AddHours(5)),"Recovery restarted after repeated GPU faults.");
  p.Reset();Check(!p.GpuStopped&&!p.Exhausted&&!p.Pending,"Apply did not clear the GPU fault stop.");
  var q=new VideoRecovery();
  q.Failed(t,true);q.TryAttempt(t.AddSeconds(10));q.Recovered(t.AddSeconds(11));q.Healthy(t.AddSeconds(11));q.Healthy(t.AddSeconds(80));
  Check(q.Failed(t.AddMinutes(31),true)&&!q.GpuStopped&&q.TryAttempt(t.AddMinutes(31).AddSeconds(10)),"GPU faults far apart stopped recovery.");
  var r=new VideoRecovery();
  r.Failed(t,false);Check(r.TryAttempt(t.AddSeconds(1)),"Ordinary exit got the GPU recovery delay.");
  r.Recovered(t.AddSeconds(2));Check(r.Failed(t.AddSeconds(3),false)&&!r.GpuStopped,"Ordinary exits stopped recovery as GPU faults.");
 }
 static void EngineProcess(){
  string folder=Path.GetDirectoryName(Assembly.GetExecutingAssembly().Location),log=Path.Combine(folder,"engine-fixture.log");
  if(File.Exists(log))File.Delete(log);
  using(var engine=new Engine(Assembly.GetExecutingAssembly().Location,Path.Combine(folder,"engine-fixture"))){
   engine.Start("--crash-child");DateTime end=DateTime.UtcNow.AddSeconds(5);
   while(engine.Alive&&DateTime.UtcNow<end)Thread.Sleep(20);
   Check(!engine.Alive,"Crash fixture failed to exit.");
   string diagnostic=engine.ExitDiagnostic;
   Check(engine.ExitCode==22&&diagnostic.Contains("code=22 (0x00000016)"),"Exit code was lost.");
   Check(diagnostic.Contains("intentional=False")&&diagnostic.EndsWith("UDP send failed: 10055"),"Unexpected exit lost stderr/reason.");
   Check(diagnostic.Length<2250,"Exit diagnostic was not bounded.");
   engine.Stop();Check(File.ReadAllText(log).Contains("intentional=False"),"Cleanup relabeled crash as intentional.");
   engine.Start("--wait-child");engine.Stop();
   Check(File.ReadAllText(log).Contains("intentional=True"),"Requested Stop was not distinguished.");
  }
  var oldRun=new EngineExitState();oldRun.Error("old failure");
  var newRun=new EngineExitState();newRun.Error("new failure");oldRun.Error("late old callback");
  Check(newRun.Summary(1,22).EndsWith("new failure"),"Previous process callback contaminated new diagnostics.");
 }
 static bool Throws(Action action){try{action();return false;}catch(IOException){return true;}}
 static void StopRequest(){
  string folder=Path.GetDirectoryName(Assembly.GetExecutingAssembly().Location),marker=Path.Combine(folder,"quit.marker");
  if(File.Exists(marker))File.Delete(marker);
  using(var engine=new Engine(Assembly.GetExecutingAssembly().Location,Path.Combine(folder,"engine-fixture"))){
   engine.Start("--quit-child");Thread.Sleep(300);Check(engine.Alive,"Quit fixture did not start.");engine.Stop();
   Check(File.Exists(marker),"A component without a window was killed instead of asked to finish.");File.Delete(marker);
   // Exit and the owner may stop the same component at once.
   engine.Start("--quit-child");Exception error=null;
   var both=new Thread[4];for(int i=0;i<both.Length;i++){both[i]=new Thread(()=>{try{engine.Stop();}catch(Exception e){error=e;}});both[i].Start();}
   foreach(var t in both)t.Join();Check(error==null&&!engine.Alive&&engine.Pid==0,"Concurrent stop failed: "+error);
  }
  if(File.Exists(marker))File.Delete(marker);
 }
 static void DamagedSettings(){
  string role="recovery-test-"+Guid.NewGuid().ToString("N"),path=Path.Combine(Paths.Root,role+".json");
  try{
   Check(Settings.Load(role).Fps==new Settings().Fps,"Missing settings did not give the defaults.");
   var s=new Settings{Fps=165,LastPin="pin"};s.Peers["a"]="b";s.Save(role);
   foreach(string damage in new[]{"","\0\0\0\0","{\"Fps\":165,\"Pee","null"}){
    File.WriteAllText(path,damage);var back=Settings.Load(role);
    Check(back.Fps==165&&back.LastPin=="pin"&&back.Peers["a"]=="b","Damaged settings lost the pairing.");
   }
   File.WriteAllText(path+".bak","");Check(Throws(()=>Settings.Load(role)),"Two damaged copies were replaced by defaults.");
   s.ForgetTokens(role);File.WriteAllText(path,"");Check(Settings.Load(role).Peers.Count==0,"A forgotten pairing came back.");
  }finally{foreach(string f in new[]{path,path+".bak",path+".tmp"})if(File.Exists(f))File.Delete(f);}
 }
 static void StreamOptions(){
  var a=new Settings();var b=new Settings();Check(a.StreamKey()==b.StreamKey(),"Equal settings differ.");
  b.Chroma444=!b.Chroma444;Check(a.StreamKey()!=b.StreamKey(),"A changed option would not restart the stream.");
  a.CopyStreamOptions(b);Check(a.StreamKey()==b.StreamKey(),"Copied options differ.");
  var request=Json.Read("{\"on\":true,\"n\":5,\"text\":\"true\"}");
  Check(Json.Flag(request,"on",false)&&Json.Flag(request,"missing",true)&&Json.Int(request,"n",1)==5&&Json.Int(request,"missing",7)==7,"Request fields were misread.");
  Check(Throws(()=>Json.Flag(request,"text",false))&&Throws(()=>Json.Int(request,"text",0)),"A wrong field type was accepted.");
 }
 public static int Main(string[] args){
  if(args.Length>0&&args[0]=="--crash-child"){Console.Error.WriteLine(new String('x',4096)+"UDP send failed: 10055");Thread.Sleep(100);return 22;}
  if(args.Length>0&&args[0]=="--wait-child"){Console.Error.WriteLine("running");Thread.Sleep(15000);return 0;}
  if(args.Length>0&&args[0]=="--quit-child"){if(Console.In.ReadLine()=="quit")File.WriteAllText(Path.Combine(Paths.Bin,"quit.marker"),"");return 0;}
  try{Policy();GpuPolicy();EngineProcess();StopRequest();DamagedSettings();StreamOptions();File.WriteAllText(args[0],Json.Write(new{passed=true,checks=checks,processExitCode=22,maxAutomaticRetries=3}));return 0;}
  catch(Exception e){File.WriteAllText(args[0],Json.Write(new{passed=false,checks=checks,error=e.ToString()}));return 1;}
 }
}
}
