#include "send_budget_control.h"
#include <cstdio>

static int failures=0;
static void Check(bool ok,const char*what){if(!ok){++failures;std::fprintf(stderr,"FAILED: %s\n",what);}}

// One second of frames that fill the budget; every stallEvery-th is late.
static std::vector<SendLoadSample> Second(size_t bytes,double wireMbps,int frames=120,int stallEvery=0,double stallMs=0){
 std::vector<SendLoadSample> s;
 for(int i=0;i<frames;++i)s.push_back({bytes,double(bytes)*8.0/wireMbps/1000.0+(stallEvery&&i%stallEvery==0?stallMs:0)});
 return s;
}

int main(){
 const double limit=1000.0/120;const size_t ceiling=580000;
 {SendBudgetControl c(ceiling,ceiling,limit);
  for(int i=0;i<60;++i)c.Observe(Second(c.Budget(),720),c.Budget());
  Check(c.Budget()==ceiling,"a healthy link keeps the full budget");}
 {SendBudgetControl c(ceiling,ceiling,limit);
  for(int i=0;i<60;++i)c.Observe(Second(c.Budget(),720,120,20,20),c.Budget());
  Check(c.Budget()==ceiling,"isolated stalls do not change the quality");}
 {SendBudgetControl c(ceiling,ceiling,limit);
  for(int i=0;i<60;++i)c.Observe(Second(c.Budget(),720,120,i%3?0:5,8),c.Budget());
  Check(c.Budget()==ceiling,"a stalled second between good ones does not change the quality");}
 {SendBudgetControl c(ceiling,ceiling,limit);size_t lowest=ceiling;double largest=0;
  for(int i=0;i<120;++i){const size_t before=c.Budget();c.Observe(Second(before,720,120,5,8),before);lowest=std::min(lowest,c.Budget());largest=std::max(largest,1.0-double(c.Budget())/double(before));}
  Check(lowest>=size_t(ceiling*0.74),"a persistent tail stops at the floor");
  Check(largest<=0.051,"a persistent tail lowers the budget in small steps");
  for(int i=0;i<30;++i)c.Observe(Second(c.Budget(),720),c.Budget());
  Check(c.Budget()==ceiling,"the budget recovers after the tail clears");}
 {SendBudgetControl c(ceiling,ceiling,limit);
  for(int i=0;i<6;++i)c.Observe(Second(c.Budget(),95,30),c.Budget());
  const double ms=double(c.Budget())*8.0/95/1000.0;
  Check(ms<=limit*0.92,"a slow link converges within six seconds");
  size_t low=c.Budget(),high=low;for(int i=0;i<60;++i){c.Observe(Second(c.Budget(),95,90),c.Budget());low=std::min(low,c.Budget());high=std::max(high,c.Budget());}
  Check(double(high)<=double(low)*1.10,"the quality stays steady on a slow link");}
 {SendBudgetControl c(ceiling,ceiling,limit);
  for(int i=0;i<2;++i)c.Observe(Second(c.Budget(),10,2),c.Budget());
  Check(c.Budget()<=ceiling/2,"a very slow link is judged from its few frames");}
 {SendBudgetControl c(400000,ceiling,limit);
  auto still=Second(15000,10);still.push_back({400000,30});for(int i=0;i<5;++i)c.Observe(still,c.Budget());
  Check(c.Budget()==400000,"keep-alives and a lone full frame are not a signal");}
 {SendBudgetControl c(400000,ceiling,limit);
  for(int i=0;i<60;++i)c.Observe(Second(150000,720),c.Budget());
  Check(c.Budget()==ceiling,"partial frames that leave in time let the budget recover");}
 {SendBudgetControl c(ceiling,ceiling,limit);const size_t active=300000;
  for(int i=0;i<2;++i)c.Observe(Second(active,150),active);
  Check(c.Budget()<active,"a cut starts from the budget that was in use");}
 {SendBudgetControl c(ceiling,ceiling,limit);
  for(int i=0;i<60;++i)c.Observe(i%10?Second(c.Budget(),720):Second(c.Budget(),150),c.Budget());
  Check(c.Budget()==ceiling,"one long stall does not collapse the quality");}
 {SendBudgetControl c(ceiling/2,ceiling,limit);
  auto still=Second(15000,200);still.push_back({500000,5.5});for(int i=0;i<10;++i)c.Observe(still,c.Budget());
  Check(c.Budget()==ceiling,"a still desktop recovers its budget from timely detail frames");}
 {SendBudgetControl c(ceiling/2,ceiling,limit);
  auto still=Second(15000,200);still.push_back({300000,25});for(int i=0;i<10;++i)c.Observe(still,c.Budget());
  Check(c.Budget()==(ceiling/2&~size_t(3)),"late detail frames do not raise the budget");}
 {SendBudgetControl c(ceiling*3/4,ceiling,limit,limit*0.75/ceiling);
  auto partial=Second(250000,250000*8.0/(limit*0.75*250000/ceiling+1.0)/1000.0);for(int i=0;i<30;++i)c.Observe(partial,c.Budget());
  Check(c.Budget()==ceiling,"the fixed cost of partial frames does not hold the budget down");}
 {SendBudgetControl c(ceiling,ceiling,limit,limit*0.75/ceiling);
  for(int i=0;i<8;++i)c.Observe(Second(c.Budget()/2,95,60),c.Budget());
  Check(double(c.Budget())*8.0/95/1000.0<=limit*2,"a slow link is found from partial frames too");}
 const size_t paced=PacedFrameBytes(800,limit*0.75,1412,126,32768,true);
 Check(paced>530000&&paced<580000,"paced ceiling accounts for headers and parity");
 Check(PacedFrameBytes(800,limit*0.75,1412,126,32768,false)>paced,"parity costs budget");
 std::printf("{\"send_budget_control\":%s}\n",failures?"false":"true");
 return failures?1:0;
}
