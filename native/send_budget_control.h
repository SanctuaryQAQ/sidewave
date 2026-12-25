#pragma once
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <vector>

// Codec bytes of one sent frame and the time its datagrams took to leave.
struct SendLoadSample { size_t bytes; double ms; };

// Largest codec frame whose datagrams leave within milliseconds at the paced
// wire rate, including datagram headers and one parity fragment per packet.
inline size_t PacedFrameBytes(double pacingMbps,double milliseconds,size_t fragmentPayload,
                              size_t fragmentOverhead,size_t packetBytes,bool parity) {
 const double fragment=double(fragmentPayload+fragmentOverhead);
 const double wirePerByte=1.0+double(fragmentOverhead)/double(fragmentPayload)+
  (parity&&packetBytes?fragment/double(packetBytes):0.0);
 return size_t(pacingMbps*1000.0/8.0*milliseconds/wirePerByte);
}

// Frame budget from the observed send times, once per report interval.
// A link that is too slow delays most frames, interval after interval, so the
// median decides that. One slow interval is a single long stall. A late tail alone is a stall of the network adapter or
// the scheduler: smaller frames do not prevent it, and cutting the budget for
// every stall made the picture visibly soften and sharpen again. It lowers the
// budget only when it persists, in small steps and never below a floor.
class SendBudgetControl {
 size_t budget,ceiling;double limit,pacedMsPerByte;int lateIntervals=0,slowIntervals=0;
 static size_t Align(double bytes){return std::max<size_t>(Minimum,size_t(bytes))&~size_t(3);}
 static double Rank(std::vector<double>&values,double p){
  const size_t index=std::min(values.size()-1,size_t(std::ceil(p*double(values.size())))-1);
  std::nth_element(values.begin(),values.begin()+index,values.end());return values[index];
 }
public:
 static constexpr size_t Minimum=65536;
 static constexpr double TailFloor=0.75;
 // pacedMsPerByte is the paced send time of one codec byte, 0 when not paced.
 SendBudgetControl(size_t start,size_t maximum,double limitMs,double pacedMsPerByte=0):budget(Align(double(std::min(start,maximum)))),ceiling(Align(double(maximum))),limit(limitMs),pacedMsPerByte(pacedMsPerByte){}
 size_t Budget()const{return budget;}
 // Share of the budget an unimpeded link would carry.
 double Headroom()const{return double(budget)/double(ceiling);}
 // active is the budget the encoder really used; another limit may be lower.
 void Observe(const std::vector<SendLoadSample>&samples,size_t active) {
  active=std::min(active,budget);
  // Project every substantial frame to the full budget. Small regions and
  // keep-alives of a still desktop say nothing about it. Every frame has a
  // fixed cost too, so only the missing bytes are added at the paced rate.
  std::vector<double> projected;
  for(const auto&s:samples)if(s.bytes*4>=active)projected.push_back(
   pacedMsPerByte>0&&s.bytes<active?s.ms+double(active-s.bytes)*pacedMsPerByte:s.ms*double(active)/double(s.bytes));
  if(projected.empty())return;
  const double median=Rank(projected,0.50),tail=Rank(projected,0.90);
  // The few large frames of a nearly still desktop cannot prove a slow link,
  // but when they all leave in time the budget may recover before motion.
  const bool few=projected.size()<10&&projected.size()*2<samples.size();
  if(!few&&median>limit*0.92){
   if(++slowIntervals>=2){budget=Align(double(active)*std::max(0.5,std::min(0.95,limit*0.80/median)));lateIntervals=0;}
   return;
  }
  if(!few)slowIntervals=0;
  if(!few&&tail>limit*0.97){
   const size_t floor=Align(double(ceiling)*TailFloor);
   if(++lateIntervals>=3){lateIntervals=0;if(budget>floor)budget=std::max(floor,Align(double(budget)*0.95));}
   return;
  }
  if(!few)lateIntervals=0;
  if(tail<limit*0.90&&budget<ceiling){
   // Close the gap quickly, but not past what the measured rate supports.
   const double step=std::max(double(budget)*0.025,double(ceiling-budget)*(few?0.50:0.15));
   const double supported=double(active)*limit*0.90/std::max(tail,0.01);
   budget=std::max(budget,Align(std::min(double(ceiling),std::min(double(budget)+step,supported))));
  }
 }
};
