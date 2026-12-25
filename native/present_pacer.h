#pragma once
#include <Windows.h>
#include <algorithm>
#include <cstdint>
#include <deque>
#include <vector>
// Holds each drawn frame until its source time plus an adaptive delay before
// Present, so network and decode jitter no longer decides which display
// refresh shows the frame. The delay follows the recent ready-age p95 (+0.5 ms)
// but never exceeds the median by more than maxExtraMs. Pacing only applies
// when frames are slower than 1.5 display refreshes (60 FPS on a 165 Hz panel):
// at one frame per refresh every refresh already shows a new frame. A newer
// frame arriving ends the hold, so the render loop can never fall behind.
class PresentPacer {
 HANDLE timer=nullptr;
 std::deque<double> ages;
 double delayMs=-1.0,intervalMs=-1.0,maxExtraMs;
 uint64_t lastSourceMs=0;
 ULONGLONG lastTune=0;
 LARGE_INTEGER frequency{};
 void Tune(){
  if(ages.size()<60)return;
  const ULONGLONG now=GetTickCount64();
  if(delayMs>=0.0&&now-lastTune<500)return;
  lastTune=now;
  std::vector<double> s(ages.begin(),ages.end());std::sort(s.begin(),s.end());
  const double p50=s[s.size()/2],p95=s[(s.size()-1)*95/100];
  const double target=std::min(p95+0.5,p50+maxExtraMs);
  // Rise at once (late frames judder anyway); fall slowly, because each
  // change of the delay shifts which refresh the following frames land on.
  if(delayMs<0.0||target>delayMs+0.25)delayMs=target;
  else if(target<delayMs-1.0)delayMs-=0.5;
 }
public:
 uint64_t paced=0,late=0,unpaced=0;
 std::vector<double> holds;
 explicit PresentPacer(double maxExtra=2.0):maxExtraMs(maxExtra){
  QueryPerformanceFrequency(&frequency);
  timer=CreateWaitableTimerExW(nullptr,nullptr,CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,TIMER_ALL_ACCESS);
  holds.reserve(512);
 }
 ~PresentPacer(){if(timer)CloseHandle(timer);}
 PresentPacer(const PresentPacer&)=delete;PresentPacer&operator=(const PresentPacer&)=delete;
 double DelayMs()const{return delayMs;}
 // After a clock recalibration the old ages are on another time base.
 void Reset(){ages.clear();delayMs=-1.0;intervalMs=-1.0;lastSourceMs=0;}
 // readyAgeMs: time since the source update, on the calibrated clock.
 // newerFrame: signalled when another frame is ready to present.
 void Hold(double readyAgeMs,uint64_t sourceMs,double refreshMs,HANDLE newerFrame){
  // A frame that repeats the previous source time shows no new motion.
  const bool advanced=sourceMs>lastSourceMs;
  if(advanced&&lastSourceMs&&sourceMs-lastSourceMs<200){const double gap=double(sourceMs-lastSourceMs);intervalMs=intervalMs<0.0?gap:0.9*intervalMs+0.1*gap;}
  if(advanced)lastSourceMs=sourceMs;
  if(!advanced||!(readyAgeMs>=0.0&&readyAgeMs<1000.0)){++unpaced;return;}
  ages.push_back(readyAgeMs);if(ages.size()>300)ages.pop_front();
  Tune();
  if(delayMs<0.0||intervalMs<1.5*refreshMs||WaitForSingleObject(newerFrame,0)==WAIT_OBJECT_0){++unpaced;return;}
  const double wait=std::min(delayMs-readyAgeMs,intervalMs-2.0);
  if(wait<=0.05){++late;holds.push_back(0.0);return;}
  LARGE_INTEGER begin{};QueryPerformanceCounter(&begin);
  const LONGLONG until=begin.QuadPart+LONGLONG(wait*double(frequency.QuadPart)/1000.0);
  // Timer for the bulk, a short spin for the last 0.25 ms.
  const double coarse=wait-0.25;
  if(coarse>0.0){
   if(timer){LARGE_INTEGER due{};due.QuadPart=-LONGLONG(coarse*10000.0);
    if(SetWaitableTimerEx(timer,&due,0,nullptr,nullptr,nullptr,0)){
     const HANDLE handles[]={timer,newerFrame};
     if(WaitForMultipleObjects(2,handles,FALSE,40)==WAIT_OBJECT_0+1){CancelWaitableTimer(timer);++paced;holds.push_back(wait);return;}
    }
   }else if(WaitForSingleObject(newerFrame,DWORD(coarse))==WAIT_OBJECT_0){++paced;holds.push_back(wait);return;}
  }
  for(LARGE_INTEGER now{};QueryPerformanceCounter(&now),now.QuadPart<until;)YieldProcessor();
  ++paced;holds.push_back(wait);
 }
};
