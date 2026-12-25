#pragma once
#include <algorithm>
#include <cstdint>
// Bounds the number of submitted frames that are not on screen yet. The DXGI
// frame latency object does not bound it when the panel is on another GPU: it
// is signalled before the cross-adapter copy is shown. While the bound is
// reached the render loop waits and then takes the newest received frame, so
// a burst after a network pause replaces frames instead of queueing them.
// Display feedback that stops moving (for example a covered window) switches
// the bound off for a while.
class PresentQueueLimit {
 static constexpr int MaxInFlight=2,FailuresToSuspend=3;
 static constexpr double LongestHoldMs=20.0,SuspendMs=5000.0;
 int failures=0;double suspendedUntilMs=-1.0;
public:
 uint64_t held=0,timeouts=0;
 // heldMs: how long the frame that is ready now has been held already.
 bool Hold(uint32_t submittedId,uint32_t shownId,double heldMs,double nowMs){
  const int32_t inFlight=int32_t(submittedId-shownId);
  if(!shownId||nowMs<suspendedUntilMs)return false;
  if(inFlight<MaxInFlight){failures=0;return false;}
  if(heldMs>=LongestHoldMs){
   ++timeouts;if(++failures>=FailuresToSuspend){failures=0;suspendedUntilMs=nowMs+SuspendMs;}
   return false;
  }
  if(heldMs<=0.0)++held;
  return true;
 }
};
// Removes a standing display queue. Without tearing, a stream running at the
// panel's own refresh rate never drains a frame that was queued once: every
// following frame is then shown one refresh later. An unqueued frame is shown
// at the first refresh after its render and (on hybrid GPUs) cross-adapter
// copy, so its arrival-to-display time stays below copy time plus one refresh.
// When even the fastest of the recent frames took longer than that, with some
// margin for arrival jitter, one frame
// only updates the canvas and is not presented, which empties the queue. If a
// drain does not help, or the queue comes back at once, the next attempt waits
// longer, so a slow panel or GPU does not lose frames regularly.
class PresentQueueDrain {
 static constexpr int WindowFrames=16,SettleFrames=6;
 static constexpr double FirstRetryMs=500.0,LastRetryMs=60000.0;
 int seen=0,ignore=0;
 double fastest=1e9,floorMs=1e9;
 double lastDrainMs=-1.0,retryMs=FirstRetryMs,before=0.0;
 bool queued=false,checking=false;
public:
 uint64_t drained=0;
 // Presented frame reached the screen latencyMs after it was received. This
 // includes the time PresentQueueLimit held it, where a queue also shows up.
 void Displayed(double latencyMs,double refreshMs){
  if(!(latencyMs>0.0&&latencyMs<20.0*refreshMs))return;
  if(ignore>0){--ignore;return;}
  // Copy time estimate: the fastest frame seen, assumed to be at most 0.8
  // of a refresh until a faster one proves less.
  floorMs=std::min(floorMs,latencyMs);
  fastest=std::min(fastest,latencyMs);
  if(++seen<WindowFrames)return;
  if(checking){checking=false;if(fastest>before-0.4*refreshMs)retryMs=std::min(LastRetryMs,retryMs*4.0);}
  queued=fastest>std::min(floorMs,0.8*refreshMs)+1.3*refreshMs;
  before=fastest;seen=0;fastest=1e9;
 }
 // True when the frame that is ready now should not be presented. Only a
 // stream at about the refresh rate keeps a queue: a slower one drains it by
 // itself, and a faster one replaces queued frames.
 bool Skip(double nowMs,double frameMs,double refreshMs){
  if(!queued||frameMs<0.9*refreshMs||frameMs>1.1*refreshMs)return false;
  if(lastDrainMs>=0.0){
   const double since=nowMs-lastDrainMs;
   if(since<retryMs)return false;
   // The previous drain lasted well beyond its retry time: start over.
   retryMs=since>2.0*retryMs+2000.0?FirstRetryMs:std::min(LastRetryMs,retryMs*2.0);
  }
  lastDrainMs=nowMs;queued=false;checking=true;seen=0;fastest=1e9;ignore=SettleFrames;++drained;return true;
 }
 void Reset(){seen=ignore=0;fastest=1e9;queued=checking=false;}
};
