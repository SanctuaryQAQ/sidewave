#include "present_queue_drain.h"
#include <cmath>
#include <cstdio>
#define EXPECT(x) do{if(!(x)){std::printf("FAILED line %d: %s\n",__LINE__,#x);return 1;}}while(0)
constexpr double T=1000.0/165;
int main(){
 {PresentQueueDrain d;double t=0; // every unqueued phase: never skips
  for(int i=0;i<60000;++i,t+=T){EXPECT(!d.Skip(t,T,T));d.Displayed(3.8+T*std::fmod(i/3000.0,1.0),T);}EXPECT(d.drained==0);}
 {PresentQueueDrain d;double t=0;bool queue=true; // one skip removes the queue
  for(int i=0;i<10000;++i,t+=T){if(d.Skip(t,T,T)){queue=false;continue;}d.Displayed(7.0+(queue?T:0),T);}EXPECT(d.drained==1);}
 {PresentQueueDrain d;double t=0;int queue=2; // two queued frames take two skips
  for(int i=0;i<10000;++i,t+=T){if(d.Skip(t,T,T)){--queue;continue;}d.Displayed(7.0+queue*T,T);}EXPECT(d.drained==2);}
 {PresentQueueDrain d;double t=0; // slow copy that a drain cannot shorten: backs off
  for(;t<300000;t+=T)if(!d.Skip(t,T,T))d.Displayed(14.0,T);EXPECT(d.drained>=2&&d.drained<=9);}
 {PresentQueueDrain d;double t=0;bool queue=true;int left=0; // returns every 20 s: handled each time
  for(;t<100000;t+=T){if(d.Skip(t,T,T)){queue=false;left=int(20000/T);continue;}if(!queue&&--left<=0)queue=true;d.Displayed(7.0+(queue?T:0),T);}EXPECT(d.drained==5||d.drained==6);}
 {PresentQueueDrain d;double t=0; // 120 FPS on a 165 Hz panel and 240 FPS are left alone
  for(int i=0;i<5000;++i,t+=T){EXPECT(!d.Skip(t,1000.0/120,T));EXPECT(!d.Skip(t,1000.0/240,T));d.Displayed(20.0,T);}}
 {PresentQueueLimit q; // holds at two frames in flight, releases when one is shown
  EXPECT(!q.Hold(5,0,0,0));EXPECT(!q.Hold(5,4,0,0));EXPECT(q.Hold(6,4,0,0));EXPECT(q.Hold(6,4,1,1));EXPECT(!q.Hold(6,5,2,2));EXPECT(q.held==1);
  EXPECT(q.Hold(1,0xFFFFFFFFu,0,3));} // the counter wraps
 {PresentQueueLimit q;double t=0; // frozen feedback suspends the bound
  for(int i=0;i<3;++i){EXPECT(q.Hold(9,4,0,t));EXPECT(!q.Hold(9,4,20,t+=20));}
  EXPECT(!q.Hold(9,4,0,t+4000));EXPECT(q.Hold(9,4,0,t+5001));EXPECT(q.timeouts==3);}
 std::puts("present queue drain: passed");return 0;
}
