#define VK_USE_PLATFORM_WIN32_KHR
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>
#include <vulkan/vulkan.h>
#include "pyrowave.h"

#include <Windows.h>
#include <d3d11_4.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <memory>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <string>
#include <thread>
#include <vector>
#include "pyrowave_rio_sender.h"
#include "pyrowave_live_stats_writer.h"
#include "send_budget_control.h"
#include "video_crypto.h"
#include "desktop_pointer.h"
#include "remote_cursor.h"
#include "stage_trace.h"
#include "frame_datagram_schedule.h"
#include "datagram_slot_pool.h"
#include "stream_scheduling.h"

namespace {
VideoCrypto videoCrypto;
bool encryptedVideo=true;
size_t WireDatagramBytes(){return encryptedVideo?1472:1456;}
using Microsoft::WRL::ComPtr;
using Clock = std::chrono::steady_clock;
uint64_t UtcMs()
{
	FILETIME ft = {};
	GetSystemTimePreciseAsFileTime(&ft);
	ULARGE_INTEGER value = {};
	value.LowPart = ft.dwLowDateTime;
	value.HighPart = ft.dwHighDateTime;
	return (value.QuadPart - 116444736000000000ULL) / 10000ULL;
}
// The host scales the frame budget from receiver loss reports without a
// restart: one "budget-scale <0.25..1>" line per change on stdin.
std::atomic<double> runtimeBudgetScale{1.0};
void ReadHostCommands()
{
	HANDLE input=GetStdHandle(STD_INPUT_HANDLE);
	if(!input||input==INVALID_HANDLE_VALUE||GetFileType(input)!=FILE_TYPE_PIPE)return;
	std::string line;char buffer[256];DWORD read=0;
	while(ReadFile(input,buffer,sizeof(buffer),&read,nullptr)&&read){
		for(DWORD i=0;i<read;++i){
			if(buffer[i]!='\n'){if(line.size()<128)line.push_back(buffer[i]);continue;}
			double scale=0;
			if(std::sscanf(line.c_str(),"budget-scale %lf",&scale)==1&&scale>=0.25&&scale<=1.0)runtimeBudgetScale.store(scale);
			line.clear();
		}
	}
}
int Width = 2560;
int Height = 1440;
constexpr int DefaultFps = 165;
constexpr int WarmupSeconds = 3;
constexpr int MeasureSeconds = 20;
constexpr size_t DefaultMaxFrameBytes = 180 * 1024;
constexpr size_t PacketBytes = 1380;
constexpr size_t MaxDatagramBytes = 1472; // IPv4 UDP payload within a 1500-byte LAN MTU.

#pragma pack(push, 1)
struct DatagramHeader {
	uint32_t magic;
	uint32_t frame;
	uint64_t captureUtcMs;
	uint16_t index;
	uint16_t count;
	uint16_t fragment;
	uint16_t fragments;
	uint32_t packetBytes;
};
#pragma pack(pop)
static_assert(sizeof(DatagramHeader) == 28, "unexpected PyroWave UDP v5 header size");
constexpr size_t FragmentPayloadBytes = MaxDatagramBytes - 32 - sizeof(DatagramHeader);
constexpr uint32_t FullDatagramMagic = 0x50575258u;
// Same header; packet 0 is an 8-byte region descriptor {x,y,w,h} (uint16).
constexpr uint32_t PartialDatagramMagic = 0x50575259u;

// Bound the queue to one new frame. Capture/encode never wait for UDP syscalls.
class DatagramSender {
 struct Frame {
  std::vector<uint8_t> bytes;
  std::vector<pyrowave_packet> packets;
  size_t count = 0;
  uint32_t id = 0;
  uint32_t magic = FullDatagramMagic;
  uint64_t utc = 0;
  Clock::time_point started;
  Clock::time_point published;
  SenderStageTimes stages;
 } pending;
 SOCKET socket;
 size_t windowSize;
 bool segmented;
 bool useIocp;
 bool useRio;
 bool useFec;
 bool interleaveFec;
 double pacingMbps;
 bool contiguous;
 bool connected;
 bool pipelined;
 bool skipImmediate;
 StageTraceWriter* trace;
 sockaddr_in destination;
 std::mutex mutex, metricsMutex;
 std::condition_variable ready,capacityReady;
 bool available = false, stopping = false;
 std::thread worker;
 std::atomic<HANDLE> wakePort{nullptr};
 std::vector<double> sendSamples, totalSamples,submitSamples,callSamples,slotSamples,prepareSamples;
 std::vector<double> publishIntervals,overwriteAges;std::vector<SendLoadSample> loadSamples;
 std::vector<uint32_t> replacedFrames;
 Clock::time_point previousPublish{};
 void Run() {
  SetThreadPriority(GetCurrentThread(),THREAD_PRIORITY_ABOVE_NORMAL);
  Frame frame;
  frame.bytes.resize(pending.bytes.size());frame.packets.resize(pending.packets.size());
  struct Flight {
   Clock::time_point begin,source;SenderStageTimes stages;
   uint32_t id=0;uint64_t dequeue=0,first=0,last=0,bytes=0;size_t outstanding=0;
   bool closed=false,recorded=false;
  };
  struct Slot { WSAOVERLAPPED overlap{};DatagramHeader header{};bool active=false;std::shared_ptr<Flight> flight; };
  std::vector<Slot> slots(windowSize);
  std::vector<uint8_t> wire;
  if(contiguous&&!segmented&&!useRio)wire.resize(windowSize*MaxDatagramBytes);
  if(segmented)wire.reserve((pending.bytes.size()/FragmentPayloadBytes+pending.packets.size()+1)*MaxDatagramBytes);
  std::vector<uint8_t> parity;
  std::vector<uint16_t> fragmentCounts;
  std::vector<FrameDatagramPart> parts;
  std::unique_ptr<RioDatagramWriter> rio;
  if(useRio){
   const size_t capacity=(pending.bytes.size()/FragmentPayloadBytes+pending.packets.size()*2+1)*MaxDatagramBytes;
   wire.resize(capacity);rio.reset(new RioDatagramWriter());
   rio->Init(socket,destination,reinterpret_cast<char*>(wire.data()),ULONG(wire.capacity()));
  }
  HANDLE completionPort=useIocp?CreateIoCompletionPort(reinterpret_cast<HANDLE>(socket),nullptr,0,1):nullptr;
  if(useIocp&&!completionPort){error.store(GetLastError());return;}
  const bool pipeline=pipelined&&useIocp&&contiguous&&!segmented&&!useRio;
  bool skipSuccess=false;
  if(skipImmediate&&useIocp){
   WSAPROTOCOL_INFOW info{};int size=sizeof(info);
   // Non-IFS layered providers cannot use this notification mode. Fall back
   // to ordinary IOCP semantics when provider capability or setup fails.
   if(!getsockopt(socket,SOL_SOCKET,SO_PROTOCOL_INFOW,reinterpret_cast<char*>(&info),&size)&&
      (info.dwServiceFlags1&XP1_IFS_HANDLES))
    skipSuccess=SetFileCompletionNotificationModes(reinterpret_cast<HANDLE>(socket),FILE_SKIP_COMPLETION_PORT_ON_SUCCESS)!=FALSE;
  }
  immediateCompletionEnabled.store(skipSuccess);
  if(pipeline)wakePort.store(completionPort);
  if(!useIocp)for(auto &slot:slots)slot.overlap.hEvent=WSACreateEvent();
  auto completeFlight=[&](const std::shared_ptr<Flight>& f){
   if(!f||!f->closed||f->outstanding||f->recorded||error.load())return;
   f->recorded=true;
   if(trace->Enabled()){
    const auto&t=f->stages;char row[1400];
    snprintf(row,sizeof(row),"{\"type\":\"sender\",\"pid\":%lu,\"frame\":%u,\"source_us\":%llu,\"t0_us\":%llu,\"t1_us\":%llu,\"t1_return_us\":%llu,\"t2_ready_us\":%llu,\"packetized_us\":%llu,\"published_us\":%llu,\"dequeued_us\":%llu,\"t3_first_submit_us\":%llu,\"t3_last_submit_us\":%llu,\"t3_completion_us\":%llu,\"acquire_wait_us\":%llu,\"pacing_wait_us\":%llu,\"accumulated\":%u,\"wire_bytes\":%llu,\"trace_dropped\":%llu}\n",GetCurrentProcessId(),f->id,t.source,t.t0,t.t1,t.t1Return,t.t2,t.packetized,t.published,f->dequeue,f->first,f->last,StageUtcUs(),t.acquireWait,t.pacingWait,t.accumulated,f->bytes,trace->Dropped());trace->Publish(row);
   }
   sentFrames.fetch_add(1);totalSentFrames.fetch_add(1);sentBytes.fetch_add(f->bytes);totalBytes.fetch_add(f->bytes);
   std::lock_guard<std::mutex> lock(metricsMutex);sendSamples.push_back(std::chrono::duration<double,std::milli>(Clock::now()-f->begin).count());totalSamples.push_back(std::chrono::duration<double,std::milli>(Clock::now()-f->source).count());
  };
  auto collect=[&](DWORD timeout){
   OVERLAPPED_ENTRY entries[64]{};ULONG count=0;
   if(!GetQueuedCompletionStatusEx(completionPort,entries,64,&count,timeout,FALSE)){
    DWORD code=GetLastError();if(code!=WAIT_TIMEOUT)error.store(code);return false;
   }
   for(ULONG i=0;i<count;++i){
    if(!entries[i].lpOverlapped&&entries[i].lpCompletionKey==1)continue;
    auto done=reinterpret_cast<Slot*>(entries[i].lpOverlapped);
    if(entries[i].Internal){DWORD transferred=0,flags=0;if(!WSAGetOverlappedResult(socket,&done->overlap,&transferred,FALSE,&flags))error.store(WSAGetLastError());}
    done->active=false;auto owner=std::move(done->flight);
    if(owner){--owner->outstanding;completeFlight(owner);}
   }
   return true;
  };
  auto finish=[&](Slot &slot) {
   if(!slot.active)return;
   if(useIocp){
    while(slot.active){
     if(!collect(INFINITE))break;
    }
    return;
   }
   DWORD transferred=0,flags=0;
   if(!WSAGetOverlappedResult(socket,&slot.overlap,&transferred,TRUE,&flags))error.store(WSAGetLastError());
   slot.active=false;
   auto owner=std::move(slot.flight);if(owner){--owner->outstanding;completeFlight(owner);}
  };
  auto submit=[&](auto&& send){
   // A failed initiation owns no OVERLAPPED operation. Keep the same sealed
   // datagram and slot while draining completions; never retry accepted I/O.
   // Buffer pressure is temporary, but recovery must remain bounded.
   const auto deadline=Clock::now()+std::chrono::milliseconds(50);
   unsigned retries=0;
   while(true){
    const int result=send();
    if(result!=SOCKET_ERROR)return result;
    const int code=WSAGetLastError();
    if(code==WSA_IO_PENDING)return result;
    if((code!=WSAENOBUFS&&code!=WSAEWOULDBLOCK)||retries>=8||Clock::now()>=deadline){
     std::fprintf(stderr,"UDP submission failed: %d; buffer-pressure retries: %u\n",code,retries);
     error.store(code);return result;
    }
    ++retries;bufferPressureRetries.fetch_add(1);
    if(useIocp)collect(0);
    if(error.load())return SOCKET_ERROR;
    Sleep(1);
   }
  };
  size_t sequence=0;
  const auto PacingBatch=std::chrono::microseconds(300),PacingCatchUp=std::chrono::microseconds(1000);
  HANDLE pacingTimer=pacingMbps>0?CreateWaitableTimerExW(nullptr,nullptr,CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,TIMER_ALL_ACCESS):nullptr;
  while(true) {
   { std::unique_lock<std::mutex> lock(mutex);
    if(pipeline){if(!available&&!stopping){lock.unlock();collect(INFINITE);continue;}}
    else ready.wait(lock,[&]{return stopping||available;});
    if(!available&&stopping)break;
    frame.bytes.swap(pending.bytes);frame.packets.swap(pending.packets);
    frame.count=pending.count;frame.id=pending.id;frame.magic=pending.magic;frame.utc=pending.utc;frame.started=pending.started;frame.stages=pending.stages;available=false;
   }
   capacityReady.notify_one();
   const auto begin=Clock::now();auto nextDatagram=begin;uint64_t bytes=0;
   double callMax=0,slotMax=0,prepareMax=0;auto preparedAt=begin;
   const uint64_t dequeue=trace->Enabled()?StageUtcUs():0;uint64_t firstSubmit=0,lastSubmit=0;
   auto flight=std::make_shared<Flight>();flight->begin=begin;flight->source=frame.started;flight->stages=frame.stages;flight->id=frame.id;flight->dequeue=dequeue;
   if(segmented||useRio||!contiguous)wire.clear();
   if(useFec)parity.assign(frame.count*FragmentPayloadBytes,0);
   fragmentCounts.resize(frame.count);size_t codecBytes=0;
   for(size_t i=0;i<frame.count;++i){codecBytes+=frame.packets[i].size;const size_t n=(frame.packets[i].size+FragmentPayloadBytes-1)/FragmentPayloadBytes;if(n>UINT16_MAX){error.store(WSAEMSGSIZE);break;}fragmentCounts[i]=uint16_t(n);}
   BuildFrameDatagramSchedule(fragmentCounts,useFec,interleaveFec,parts);
   for(const auto&part:parts) {
     if(error.load())break;
     const size_t i=part.packet,f=part.fragment,fragments=fragmentCounts[i];const auto &packet=frame.packets[i];
     const bool parityFragment=f==fragments;
     size_t offset=f*FragmentPayloadBytes;size_t length=parityFragment?FragmentPayloadBytes:std::min(FragmentPayloadBytes,packet.size-offset);
     uint8_t* parityBytes=useFec?parity.data()+i*FragmentPayloadBytes:nullptr;
     const uint8_t* payload=parityFragment?parityBytes:frame.bytes.data()+packet.offset+offset;
     if(useFec&&!parityFragment)for(size_t b=0;b<length;++b)parityBytes[b]^=payload[b];
     DatagramHeader header{frame.magic,frame.id,frame.utc,uint16_t(i),uint16_t(frame.count),uint16_t(f),uint16_t(fragments),uint32_t(packet.size)};
     if(segmented||useRio){
      size_t start=wire.size();
      if(useRio&&start+WireDatagramBytes()>wire.capacity()){error.store(WSAEMSGSIZE);break;}
      wire.resize(start+WireDatagramBytes(),0);
      // Each segment is a complete datagram in the negotiated video mode.
      // In encrypted mode padding is inside GCM. packetBytes retains codec length.
      unsigned char padded[FragmentPayloadBytes]{};
      std::memcpy(padded,payload,length);
      size_t sealed=videoCrypto.Seal(&header,sizeof(header),padded,sizeof(padded),wire.data()+start);
      if(sealed!=WireDatagramBytes()){error.store(WSAEMSGSIZE);break;}
      continue;
     }
     size_t slotIndex=sequence++%slots.size();
     auto slotBegin=Clock::now();prepareMax=std::max(prepareMax,std::chrono::duration<double,std::milli>(slotBegin-preparedAt).count());
     if(pipeline&&slots[slotIndex].active){
      collect(0);
      // Completion order need not match send order. A still-owned ring slot
      // must not stall submission when another sealed buffer is already free.
      // Socket submission order and the fixed 64-slot capacity are unchanged.
      while(slots[slotIndex].active&&!error.load()){
       const size_t free=FindFreeDatagramSlot(slots,slotIndex);
       if(free<slots.size()){slotIndex=free;slotReuseBypasses.fetch_add(1);break;}
       collect(INFINITE);
      }
     }
     if(error.load())break;
     auto &slot=slots[slotIndex];
     finish(slot);slotMax=std::max(slotMax,std::chrono::duration<double,std::milli>(Clock::now()-slotBegin).count());
     WSAEVENT event=slot.overlap.hEvent;slot.overlap={};slot.overlap.hEvent=event;if(event)WSAResetEvent(event);
     slot.header=header;
     WSABUF buffers[2]={{ULONG(sizeof(slot.header)),reinterpret_cast<char*>(&slot.header)},{ULONG(length),reinterpret_cast<char*>(const_cast<uint8_t*>(payload))}};
     WSABUF single{};
     if(contiguous){uint8_t* bytes=wire.data()+slotIndex*MaxDatagramBytes;size_t sealed=videoCrypto.Seal(&header,sizeof(header),payload,length,bytes);single={ULONG(sealed),reinterpret_cast<char*>(bytes)};}
     if(pacingMbps>0){
      // Keep the average on the wire budget. One datagram lasts about 13 us
      // at 900 Mbps, too short to sleep, and spinning between datagrams held
      // a core for the whole send. Sleep a little past the schedule instead
      // and send the datagrams that became due back to back: the link is
      // only slightly faster than the budget, so the receiver sees the same
      // stream. After a scheduler stall at most PacingCatchUp is made up.
      auto now=Clock::now();
      if(now<nextDatagram){
       if(pacingTimer){
        LARGE_INTEGER due{};due.QuadPart=-std::max<int64_t>(1,std::chrono::duration_cast<std::chrono::nanoseconds>(nextDatagram-now+PacingBatch).count()/100);
        if(!SetWaitableTimer(pacingTimer,&due,0,nullptr,nullptr,FALSE)||WaitForSingleObject(pacingTimer,INFINITE)!=WAIT_OBJECT_0){CloseHandle(pacingTimer);pacingTimer=nullptr;}
       }
       while(Clock::now()<nextDatagram)YieldProcessor();
       now=Clock::now();
      }
      if(now-nextDatagram>PacingCatchUp)nextDatagram=now-PacingCatchUp;
      const size_t wireBytes=(contiguous?single.len:sizeof(slot.header)+length)+28+38;
      nextDatagram+=std::chrono::nanoseconds(int64_t(double(wireBytes)*8000.0/pacingMbps));
     }
     if(trace->Enabled()){lastSubmit=StageUtcUs();if(!firstSubmit)firstSubmit=lastSubmit;}
     const auto callBegin=Clock::now();
     int result=submit([&]{return connected?WSASend(socket,contiguous?&single:buffers,contiguous?1:2,nullptr,0,&slot.overlap,nullptr):WSASendTo(socket,contiguous?&single:buffers,contiguous?1:2,nullptr,0,reinterpret_cast<sockaddr*>(&destination),sizeof(destination),&slot.overlap,nullptr);});
     preparedAt=Clock::now();callMax=std::max(callMax,std::chrono::duration<double,std::milli>(preparedAt-callBegin).count());
     if(error.load())break;
     if(result==SOCKET_ERROR)slot.active=true;
     else {immediateSends.fetch_add(1);if(useIocp&&!skipSuccess)slot.active=true;}
     if(result==SOCKET_ERROR&&slot.active)pendingSends.fetch_add(1);
     if(slot.active){slot.flight=flight;++flight->outstanding;}
     bytes+=contiguous?single.len:sizeof(slot.header)+length;
   }
   if(useRio){if(trace->Enabled())firstSubmit=lastSubmit=StageUtcUs();rio->Send(ULONG(wire.size()),ULONG(WireDatagramBytes()));callMax=rio->LastCallMaxMs;slotMax=rio->LastWaitMaxMs;bytes+=wire.size();}
   else if(segmented){
    // Windows segments each batch into MTU-sized UDP datagrams. Padding keeps
    // every segment aligned; packetBytes defines the meaningful final bytes.
    const size_t batchBytes=32*WireDatagramBytes();
    for(size_t offset=0;offset<wire.size()&&!error.load();offset+=batchBytes){
     auto &slot=slots[sequence++%slots.size()];finish(slot);
     WSAEVENT event=slot.overlap.hEvent;slot.overlap={};slot.overlap.hEvent=event;if(event)WSAResetEvent(event);
     size_t length=std::min(batchBytes,wire.size()-offset);
     WSABUF buffer{ULONG(length),reinterpret_cast<char*>(wire.data()+offset)};
     if(trace->Enabled()){lastSubmit=StageUtcUs();if(!firstSubmit)firstSubmit=lastSubmit;}
     int result=submit([&]{return WSASendTo(socket,&buffer,1,nullptr,0,reinterpret_cast<sockaddr*>(&destination),sizeof(destination),&slot.overlap,nullptr);});
     if(error.load())break;
     if(result==SOCKET_ERROR)slot.active=true;
     else {immediateSends.fetch_add(1);if(useIocp&&!skipSuccess)slot.active=true;}
     if(result==SOCKET_ERROR&&slot.active)pendingSends.fetch_add(1);
     if(slot.active){slot.flight=flight;++flight->outstanding;}
     bytes+=length;
    }
   }
   flight->first=firstSubmit;flight->last=lastSubmit;flight->bytes=bytes;flight->closed=true;
   const double submitMs=std::chrono::duration<double,std::milli>(Clock::now()-begin).count();
   {std::lock_guard<std::mutex>lock(metricsMutex);submitSamples.push_back(submitMs);callSamples.push_back(callMax);slotSamples.push_back(slotMax);prepareSamples.push_back(prepareMax);}
   if(!pipeline)for(auto &slot:slots)finish(slot);
   else collect(0);
   if(error.load())break;
   {std::lock_guard<std::mutex>lock(metricsMutex);loadSamples.push_back({codecBytes,pipeline?submitMs:std::chrono::duration<double,std::milli>(Clock::now()-begin).count()});}
   completeFlight(flight);
  }
  for(auto &slot:slots){finish(slot);if(slot.overlap.hEvent)WSACloseEvent(slot.overlap.hEvent);}
  wakePort.store(nullptr);if(completionPort)CloseHandle(completionPort);if(pacingTimer)CloseHandle(pacingTimer);
 }
public:
 static constexpr size_t MaxReplacedFrames=256;
 // Ids of the frames that a newer one replaced before they were sent.
 void TakeReplaced(std::vector<uint32_t>&ids){ids.clear();std::lock_guard<std::mutex> lock(mutex);ids.swap(replacedFrames);}
 bool WaitForCapacity(std::chrono::nanoseconds timeout){
  std::unique_lock<std::mutex> lock(mutex);
  if(!available)return false;
  capacityReady.wait_for(lock,timeout,[&]{return !available||stopping||error.load()!=0;});
  return true;
 }
 std::atomic<uint64_t> sentFrames{0},totalSentFrames{0},sentBytes{0},totalBytes{0},droppedFrames{0},slotReuseBypasses{0};
 std::atomic<uint64_t> immediateSends{0},pendingSends{0};std::atomic<bool> immediateCompletionEnabled{false};
 std::atomic<uint64_t> bufferPressureRetries{0};
 std::atomic<int> error{0};
 DatagramSender(SOCKET s,const sockaddr_in &to,size_t bytes,size_t packets,size_t sendWindow,bool uso,bool iocp,bool registered,bool fec,bool interleave,double pacing,bool singleBuffer,bool connectedSocket,bool pipeline,bool skip,StageTraceWriter*t):socket(s),windowSize(sendWindow),segmented(uso),useIocp(iocp),useRio(registered),useFec(fec),interleaveFec(interleave),pacingMbps(pacing),contiguous(singleBuffer),connected(connectedSocket),pipelined(pipeline),skipImmediate(skip),trace(t),destination(to) {
  pending.bytes.resize(bytes);pending.packets.resize(packets);worker=std::thread(&DatagramSender::Run,this);
 }
 void Publish(std::vector<uint8_t>&bytes,std::vector<pyrowave_packet>&packets,size_t count,uint32_t id,uint64_t utc,Clock::time_point started,const SenderStageTimes&stages,uint32_t magic=FullDatagramMagic){
  std::lock_guard<std::mutex> lock(mutex);const auto now=Clock::now();
  {std::lock_guard<std::mutex> metrics(metricsMutex);
   if(previousPublish!=Clock::time_point{})publishIntervals.push_back(std::chrono::duration<double,std::milli>(now-previousPublish).count());
   if(available)overwriteAges.push_back(std::chrono::duration<double,std::milli>(now-pending.published).count());
  }
  previousPublish=now;if(available){droppedFrames.fetch_add(1);if(replacedFrames.size()<MaxReplacedFrames)replacedFrames.push_back(pending.id);}pending.published=now;
  bytes.swap(pending.bytes);packets.swap(pending.packets);pending.count=count;pending.id=id;pending.magic=magic;pending.utc=utc;pending.started=started;pending.stages=stages;pending.stages.published=trace->Enabled()?StageUtcUs():0;available=true;ready.notify_one();
  if(HANDLE port=wakePort.load())PostQueuedCompletionStatus(port,0,1,nullptr);
 }
 void Samples(std::vector<double>&send,std::vector<double>&total,std::vector<double>&submit,std::vector<double>&calls,std::vector<double>&slots,std::vector<double>&prepare){std::lock_guard<std::mutex> lock(metricsMutex);send.swap(sendSamples);total.swap(totalSamples);submit.swap(submitSamples);calls.swap(callSamples);slots.swap(slotSamples);prepare.swap(prepareSamples);}
 void LoadSamples(std::vector<SendLoadSample>&load){load.clear();std::lock_guard<std::mutex> lock(metricsMutex);load.swap(loadSamples);}
 void QueueSamples(std::vector<double>&intervals,std::vector<double>&ages){std::lock_guard<std::mutex> lock(metricsMutex);intervals.swap(publishIntervals);ages.swap(overwriteAges);}
 void Stop(){ {std::lock_guard<std::mutex> lock(mutex);stopping=true;}ready.notify_one();capacityReady.notify_all();if(HANDLE port=wakePort.load())PostQueuedCompletionStatus(port,0,1,nullptr);if(worker.joinable())worker.join(); }
 ~DatagramSender(){Stop();}
};

#ifdef SIDEWAVE_DATAGRAM_UNIT_TEST
} // The loopback regression exercises the exact production sender class.
#else
bool check(pyrowave_result result, const char *operation)
{
	if (result == PYROWAVE_SUCCESS)
		return true;
	std::fprintf(stderr, "%s failed: PyroWave result %d\n", operation, int(result));
	return false;
}

double percentile(std::vector<double> values, double p)
{
	if (values.empty())
		return 0.0;
	std::sort(values.begin(), values.end());
	const auto index = size_t(std::ceil(p * double(values.size()))) - 1;
	return values[std::min(index, values.size() - 1)];
}

void update_patch(ID3D11DeviceContext *context, ID3D11Texture2D *texture,
				  std::vector<uint8_t> &patch, int x, uint64_t frame)
{
	constexpr int patchWidth = 192;
	constexpr int patchHeight = 240;
	for (int y = 0; y < patchHeight; ++y)
	{
		for (int px = 0; px < patchWidth; ++px)
		{
			const size_t offset = (size_t(y) * patchWidth + px) * 4;
			const bool border = px < 8 || y < 8 || px >= patchWidth - 8 || y >= patchHeight - 8;
			const bool checker = ((px / 24) ^ (y / 24) ^ int(frame / 16)) & 1;
			patch[offset + 0] = border ? 0 : (checker ? 32 : 240);
			patch[offset + 1] = border ? 255 : (checker ? 240 : 32);
			patch[offset + 2] = border ? 255 : 48;
			patch[offset + 3] = 255;
		}
	}
	D3D11_BOX box = {};
	box.left = UINT(x);
	box.top = 600;
	box.front = 0;
	box.right = UINT(x + patchWidth);
	box.bottom = 600 + patchHeight;
	box.back = 1;
	context->UpdateSubresource(texture, 0, &box, patch.data(), patchWidth * 4, 0);
}
}

int wmain(int argc, wchar_t **argv)
{
	SetProcessDPIAware();
	ApplyStreamScheduling("Sender",false);
	std::thread(ReadHostCommands).detach();
	std::wstring captureDisplay;
	std::wstring sendHost;
	unsigned short sendPort = 55165;
	int measureSeconds = MeasureSeconds;
	int Fps = DefaultFps;
	int CaptureFps = DefaultFps;
 int captureOverride = 0;double linkBudgetMbps=0;bool legacyCapturePacing=false,constantFrameRate=false;
	double captureRefreshHz = 0;
	size_t maxFrameBytes = DefaultMaxFrameBytes;
	size_t packetBoundary = PacketBytes;
	bool chroma444 = false;
	size_t sendWindow = 64;
	bool udpSegmented = false;
	int sendBufferBytes = -1;
	bool sendIocp = false;
	bool sendRio = false;
	bool fec = false;
 bool sendInterleaved=false;
 double sendPacingMbps=0;
 bool captureBackpressure=false;
 bool sendPipelined=false;
 bool sendSkipImmediate=false;
	bool sendContiguous = false;
	bool sendConnected = false;
 std::wstring sendBindHost;
 bool sendDeadlineControl=true;
 bool partialFrames=false;
 int qualityFloor=0;
 bool encodePipeline=true;
 bool captureOnUpdate=false;
 bool clientCursor=false;
	bool captureRequested = false;
	bool sendRequested = false;
 bool traceStages=false;
#ifdef SIDEWAVE_TEST_STAGE_TRACE_DEFAULT
 traceStages=true;
#endif
	std::wstring secretFile;
	for (int i = 1; i < argc; ++i)
	{
		if (std::wstring(argv[i]) == L"--capture-display" && i + 1 < argc) { captureRequested = true; captureDisplay = argv[++i]; }
		else if (std::wstring(argv[i]) == L"--send-host" && i + 1 < argc) { sendRequested = true; sendHost = argv[++i]; }
		else if (std::wstring(argv[i]) == L"--width" && i+1<argc) Width=_wtoi(argv[++i]);
		else if (std::wstring(argv[i]) == L"--height" && i+1<argc) Height=_wtoi(argv[++i]);
		else if (std::wstring(argv[i]) == L"--unencrypted-video") encryptedVideo=false;
  else if (std::wstring(argv[i]) == L"--trace-stages") traceStages=true;
		else if (std::wstring(argv[i]) == L"--secret-file" && i+1<argc) secretFile=argv[++i];
		else if (std::wstring(argv[i]) == L"--port" && i + 1 < argc) sendPort = (unsigned short)_wtoi(argv[++i]);
		else if (std::wstring(argv[i]) == L"--target-fps" && i + 1 < argc)
		{
			Fps = _wtoi(argv[++i]);
			if (Fps != 60 && Fps != 120 && Fps != 165 && Fps != 240) return 1;
		}
		else if (std::wstring(argv[i]) == L"--capture-fps" && i+1<argc) {
   captureOverride=_wtoi(argv[++i]);if(captureOverride<1||captureOverride>240)return 1;
  }
  else if (std::wstring(argv[i]) == L"--link-budget-mbps" && i+1<argc) {
   linkBudgetMbps=_wtof(argv[++i]);if(!std::isfinite(linkBudgetMbps)||linkBudgetMbps<1||linkBudgetMbps>100000)return 1;
  }
  else if (std::wstring(argv[i]) == L"--capture-fixed-phase")legacyCapturePacing=true;
  else if (std::wstring(argv[i]) == L"--capture-catch-up")legacyCapturePacing=false;
  else if (std::wstring(argv[i]) == L"--constant-frame-rate")constantFrameRate=true;
  else if (std::wstring(argv[i]) == L"--capture-backpressure")captureBackpressure=true;
  else if (std::wstring(argv[i]) == L"--send-pipelined")sendPipelined=true;
  else if (std::wstring(argv[i]) == L"--send-skip-immediate")sendSkipImmediate=true;
  else if (std::wstring(argv[i]) == L"--measure-seconds" && i + 1 < argc)
		{
			const int requested = _wtoi(argv[++i]);
			measureSeconds = requested == 0 ? 0 : std::max(1, std::min(3600, requested));
		}
		else if (std::wstring(argv[i]) == L"--max-frame-bytes" && i + 1 < argc) maxFrameBytes = size_t(std::max(65536, std::min(4*1048576, _wtoi(argv[++i]))));
		else if (std::wstring(argv[i]) == L"--packet-bytes" && i + 1 < argc) packetBoundary = size_t(std::max(1380, std::min(32768, _wtoi(argv[++i]))));
		else if (std::wstring(argv[i]) == L"--chroma444") chroma444 = true;
		else if (std::wstring(argv[i]) == L"--send-window" && i+1<argc) sendWindow=size_t(std::max(16,std::min(1024,_wtoi(argv[++i]))));
		else if (std::wstring(argv[i]) == L"--udp-segmented") udpSegmented=true;
		else if (std::wstring(argv[i]) == L"--send-buffer-bytes" && i+1<argc) sendBufferBytes=std::max(0,std::min(4*1024*1024,_wtoi(argv[++i])));
		else if (std::wstring(argv[i]) == L"--send-iocp") sendIocp=true;
		else if (std::wstring(argv[i]) == L"--send-rio") sendRio=true;
		else if (std::wstring(argv[i]) == L"--fec") fec=true;
  else if (std::wstring(argv[i]) == L"--send-interleaved") sendInterleaved=true;
  else if (std::wstring(argv[i]) == L"--send-pacing-mbps" && i+1<argc) {sendPacingMbps=_wtof(argv[++i]);if(!std::isfinite(sendPacingMbps)||sendPacingMbps<0||sendPacingMbps>100000)return 1;}
		else if (std::wstring(argv[i]) == L"--send-contiguous") sendContiguous=true;
		else if (std::wstring(argv[i]) == L"--send-connected") sendConnected=true;
  else if (std::wstring(argv[i]) == L"--send-bind-host" && i+1<argc)sendBindHost=argv[++i];
  else if (std::wstring(argv[i]) == L"--no-send-deadline-control") sendDeadlineControl=false;
  else if (std::wstring(argv[i]) == L"--partial-frames") partialFrames=true;
  else if (std::wstring(argv[i]) == L"--quality-floor" && i+1<argc) qualityFloor=_wtoi(argv[++i]);
  else if (std::wstring(argv[i]) == L"--no-encode-pipeline") encodePipeline=false;
  else if (std::wstring(argv[i]) == L"--capture-on-update") captureOnUpdate=true;
  else if (std::wstring(argv[i]) == L"--client-cursor") clientCursor=true;
		else { std::fprintf(stderr, "invalid arguments\n"); return 1; }
	}
#ifdef SIDEWAVE_TEST_RIO_DEFAULT
 // Development comparison build; never enabled in portable release packaging.
 sendRio=true;sendIocp=false;udpSegmented=false;sendConnected=false;
#endif
	if(Width<640||Width>3840||Height<480||Height>2160||Width%2||Height%2||secretFile.empty()||!captureRequested||!sendRequested)return 1;
	try{videoCrypto.SetEncrypted(encryptedVideo);videoCrypto.Load(secretFile.c_str());}catch(const std::exception&e){fprintf(stderr,"%s\n",e.what());return 1;}
	sendContiguous=!sendRio;
	if ((captureRequested || sendRequested) && (captureDisplay.empty() || sendHost.empty()))
	{
		std::fprintf(stderr, "desktop capture and UDP send must both be configured; refusing to run the synthetic benchmark\n");
		return 1;
	}
	CaptureFps = captureOverride>0?std::min(Fps,captureOverride):Fps;
	SOCKET udp = INVALID_SOCKET;
	sockaddr_in remote = {};
	if (!sendHost.empty())
	{
		WSADATA wsa = {}; if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return 1;
		if(sendRio&&(sendIocp||udpSegmented)){std::fprintf(stderr,"RIO must be tested independently of IOCP/segmentation\n");return 1;}
		if(sendContiguous&&sendRio){std::fprintf(stderr,"contiguous slots must be tested independently of RIO/segmentation\n");return 1;}
		if(sendConnected&&sendRio){std::fprintf(stderr,"connected sends must be tested independently of RIO/segmentation\n");return 1;}
		udp = sendRio?WSASocketW(AF_INET,SOCK_DGRAM,IPPROTO_UDP,nullptr,0,WSA_FLAG_REGISTERED_IO):socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
		remote.sin_family = AF_INET; remote.sin_port = htons(sendPort);
		if (udp == INVALID_SOCKET || InetPtonW(AF_INET, sendHost.c_str(), &remote.sin_addr) != 1) { std::fprintf(stderr, "bad UDP destination\n"); return 1; }
  if(!sendBindHost.empty()){
   sockaddr_in local{};local.sin_family=AF_INET;
   if(InetPtonW(AF_INET,sendBindHost.c_str(),&local.sin_addr)!=1||bind(udp,reinterpret_cast<sockaddr*>(&local),sizeof(local))){std::fprintf(stderr,"UDP source bind failed: %d\n",WSAGetLastError());return 1;}
  }
		if(sendConnected&&connect(udp,reinterpret_cast<sockaddr*>(&remote),sizeof(remote))!=0){std::fprintf(stderr,"UDP connect failed: %d\n",WSAGetLastError());return 1;}
		if(udpSegmented && WSASetUdpSendMessageSize(udp,DWORD(WireDatagramBytes()))!=0){std::fprintf(stderr,"UDP segmentation unavailable: %d\n",WSAGetLastError());return 1;}
		if(sendBufferBytes>=0 && setsockopt(udp,SOL_SOCKET,SO_SNDBUF,reinterpret_cast<const char*>(&sendBufferBytes),sizeof(sendBufferBytes))!=0){std::fprintf(stderr,"UDP send buffer unavailable: %d\n",WSAGetLastError());return 1;}
		int optionBytes=sizeof(sendBufferBytes);getsockopt(udp,SOL_SOCKET,SO_SNDBUF,reinterpret_cast<char*>(&sendBufferBytes),&optionBytes);
		std::fprintf(stderr,"UDP send buffer: %d bytes; segmentation: %s; window: %llu\n",sendBufferBytes,udpSegmented?"enabled":"disabled",(unsigned long long)sendWindow);
	}

	ComPtr<IDXGIFactory1> factory;
	if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory))))
		return 2;
	ComPtr<IDXGIAdapter1> adapter;
	DXGI_ADAPTER_DESC1 adapterDesc = {};
	for(UINT index=0;;++index)
	{
		ComPtr<IDXGIAdapter1> candidate;
		if(factory->EnumAdapters1(index,&candidate)==DXGI_ERROR_NOT_FOUND)break;
		DXGI_ADAPTER_DESC1 desc{};candidate->GetDesc1(&desc);
		for(UINT o=0;;++o)
		{
			ComPtr<IDXGIOutput> output;
			if(candidate->EnumOutputs(o,&output)==DXGI_ERROR_NOT_FOUND)break;
			DXGI_OUTPUT_DESC od{};
			if(SUCCEEDED(output->GetDesc(&od))&&captureDisplay==od.DeviceName){adapter=candidate;adapterDesc=desc;break;}
		}
		if(adapter)break;
	}
	if (!adapter)
	{
		std::fprintf(stderr, "The selected desktop output has no DXGI capture adapter\n");
		return 3;
	}

	ComPtr<IDXGIOutput1> captureOutput;
	std::wstring captureDisplayText = L"synthetic_texture";
	if (!captureDisplay.empty())
	{
		for (UINT outputIndex = 0; ; ++outputIndex)
		{
			ComPtr<IDXGIOutput> candidate;
			if (adapter->EnumOutputs(outputIndex, &candidate) == DXGI_ERROR_NOT_FOUND)
				break;
			DXGI_OUTPUT_DESC outputDesc = {};
			if (SUCCEEDED(candidate->GetDesc(&outputDesc)) && captureDisplay == outputDesc.DeviceName)
			{
				if (FAILED(candidate.As(&captureOutput)))
					return 3;
				captureDisplayText = outputDesc.DeviceName;
				break;
			}
		}
		if (!captureOutput)
		{
			std::fwprintf(stderr, L"DXGI output %ls is not attached to the selected capture adapter\n", captureDisplay.c_str());
			return 3;
		}
	}

	ComPtr<ID3D11Device> d3dDevice;
	ComPtr<ID3D11DeviceContext> d3dContext;
	ComPtr<ID3D11Device5> d3dDevice5;
	ComPtr<ID3D11DeviceContext4> d3dContext4;
	const HRESULT d3dResult = D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
											D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION,
											&d3dDevice, nullptr, &d3dContext);
	if (FAILED(d3dResult) || FAILED(d3dDevice.As(&d3dDevice5)) || FAILED(d3dContext.As(&d3dContext4)))
	{
		std::fprintf(stderr, "Failed to create D3D11.4 device/context: 0x%08lx\n", (unsigned long)d3dResult);
		return 4;
	}
	ComPtr<IDXGIOutputDuplication> duplication;
	if (captureOutput)
	{
		if (FAILED(captureOutput->DuplicateOutput(d3dDevice.Get(), &duplication)))
		{
			std::fwprintf(stderr, L"Desktop Duplication could not open %ls\n", captureDisplay.c_str());
			return 4;
		}
		DXGI_OUTDUPL_DESC dupDesc = {};
		duplication->GetDesc(&dupDesc);
		if (dupDesc.ModeDesc.Width != Width || dupDesc.ModeDesc.Height != Height ||
		    dupDesc.ModeDesc.RefreshRate.Denominator == 0 ||
		    dupDesc.ModeDesc.RefreshRate.Numerator == 0)
		{
			std::fprintf(stderr, "Capture output does not match the selected mode\n");
			return 4;
		}
		captureRefreshHz = double(dupDesc.ModeDesc.RefreshRate.Numerator) / dupDesc.ModeDesc.RefreshRate.Denominator;
		if(!constantFrameRate)CaptureFps = std::max(1,std::min(CaptureFps,int(std::round(captureRefreshHz))));
		std::fprintf(stderr, "Desktop capture mode: %dx%d at %.3f Hz; requested ceiling: %d FPS\n", Width, Height, captureRefreshHz, Fps);
	}

	pyrowave_device device = nullptr;
	if (!check(pyrowave_create_device_by_compat(0, 0, nullptr, nullptr,
						reinterpret_cast<const pyrowave_luid *>(&adapterDesc.AdapterLuid), VK_QUEUE_GLOBAL_PRIORITY_MEDIUM, &device), "create matching Vulkan device"))
		return 5;

	D3D11_TEXTURE2D_DESC textureDesc = {};
	textureDesc.Width = Width;
	textureDesc.Height = Height;
	textureDesc.MipLevels = 1;
	textureDesc.ArraySize = 1;
	textureDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
	textureDesc.SampleDesc.Count = 1;
	textureDesc.Usage = D3D11_USAGE_DEFAULT;
	textureDesc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
	textureDesc.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED;
	ComPtr<ID3D11Texture2D> texture;
	DesktopPointer desktopPointer;
 // Client cursor: the pointer is not composed into video; a separate socket
 // sends sealed position/shape datagrams that bypass the frame pipeline.
 using CursorSeal=size_t(*)(const void*,size_t,const void*,size_t,unsigned char*);
 std::unique_ptr<RemoteCursorSender<CursorSeal>> remoteCursor;
 if(clientCursor&&duplication&&udp!=INVALID_SOCKET){
  DXGI_OUTPUT_DESC od{};captureOutput->GetDesc(&od);
  SOCKET cursorSocket=::socket(AF_INET,SOCK_DGRAM,IPPROTO_UDP);
  sockaddr_in local{};local.sin_family=AF_INET;
  if(cursorSocket==INVALID_SOCKET||(!sendBindHost.empty()&&(InetPtonW(AF_INET,sendBindHost.c_str(),&local.sin_addr)!=1||bind(cursorSocket,reinterpret_cast<sockaddr*>(&local),sizeof(local))))){std::fprintf(stderr,"Cursor socket failed: %d\n",WSAGetLastError());return 1;}
  remoteCursor.reset(new RemoteCursorSender<CursorSeal>(cursorSocket,remote,od.DesktopCoordinates,od.Monitor,
   [](const void*h,size_t hn,const void*p,size_t pn,unsigned char*out){return videoCrypto.Seal(h,hn,p,pn,out);}));
 }
	if (FAILED(d3dDevice->CreateTexture2D(&textureDesc, nullptr, &texture)))
	{
		std::fprintf(stderr, "Failed to create shareable BGRA texture\n");
		return 6;
	}
	ComPtr<IDXGIResource1> textureResource;
	if (FAILED(texture.As(&textureResource)))
		return 7;
	HANDLE textureHandle = nullptr;
	if (FAILED(textureResource->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &textureHandle)))
	{
		std::fprintf(stderr, "D3D11 BGRA shared texture handle is unavailable\n");
		return 8;
	}

	ComPtr<ID3D11Fence> fence;
	HANDLE fenceHandle = nullptr;
	if (FAILED(d3dDevice5->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&fence))) ||
	    FAILED(fence->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &fenceHandle)))
	{
		std::fprintf(stderr, "D3D11 shared fence is unavailable\n");
		return 9;
	}

	pyrowave_image image = nullptr;
	VkImageCreateInfo vkImageInfo = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
	vkImageInfo.imageType = VK_IMAGE_TYPE_2D;
	vkImageInfo.extent = { uint32_t(Width), uint32_t(Height), 1 };
	vkImageInfo.format = VK_FORMAT_B8G8R8A8_UNORM;
	vkImageInfo.mipLevels = 1;
	vkImageInfo.arrayLayers = 1;
	vkImageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
	vkImageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
	vkImageInfo.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
	vkImageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	pyrowave_image_create_info imageInfo = {};
	imageInfo.device = device;
	imageInfo.handle_type = VK_EXTERNAL_MEMORY_HANDLE_TYPE_D3D11_TEXTURE_BIT;
	imageInfo.external_handle = reinterpret_cast<pyrowave_os_handle>(textureHandle);
	imageInfo.image_create_info = &vkImageInfo;
	if (!check(pyrowave_image_create(&imageInfo, &image), "import D3D11 texture into Vulkan"))
		return 10;

	pyrowave_sync_object sync = nullptr;
	pyrowave_sync_object_create_info syncInfo = {};
	syncInfo.device = device;
	syncInfo.external_handle = reinterpret_cast<pyrowave_os_handle>(fenceHandle);
	syncInfo.handle_type = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_D3D11_FENCE_BIT;
	syncInfo.semaphore_type = VK_SEMAPHORE_TYPE_TIMELINE;
	if (!check(pyrowave_sync_object_create(&syncInfo, &sync), "import D3D11 timeline fence"))
		return 11;

	pyrowave_encoder_create_info encoderInfo = {};
	encoderInfo.device = device;
	encoderInfo.width = Width;
	encoderInfo.height = Height;
	encoderInfo.chroma = chroma444 ? PYROWAVE_CHROMA_SUBSAMPLING_444 : PYROWAVE_CHROMA_SUBSAMPLING_420;
	pyrowave_encoder encoder = nullptr;
	if (!check(pyrowave_encoder_create(&encoderInfo, &encoder), "create 2K encoder"))
		return 12;
	pyrowave_image_view inputView = {};
	if (!check(pyrowave_image_get_image_view(image, VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_USAGE_SAMPLED_BIT, &inputView), "get texture view"))
		return 13;
	pyrowave_scaled_encode_info scaleInfo = {};
	scaleInfo.view = inputView;
	scaleInfo.input_color_space = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
	scaleInfo.output_color_space = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
	scaleInfo.intermediate_plane_format = VK_FORMAT_R8_UNORM;
	scaleInfo.ycbcr_chroma_midpoint = 128.0f / 255.0f;
	pyrowave_gpu_external_reference externalImage = { image, VK_QUEUE_FAMILY_EXTERNAL };
	pyrowave_gpu_sync_operation acquire = {};
	acquire.images = &externalImage;
	acquire.num_images = 1;
	acquire.sync.semaphore = pyrowave_sync_object_get_semaphore(sync);
	pyrowave_gpu_sync_operation release = {};
	release.sync.semaphore = pyrowave_sync_object_get_semaphore(sync);

 // Partial frames: changed regions are encoded 1:1 from the captured texture
 // with crop_rect by a cached encoder per size class. Anything that fits no
 // class, lacks damage metadata or follows a sender-queue drop is a full frame.
 if(partialFrames&&!duplication){std::fprintf(stderr,"--partial-frames requires desktop capture\n");return 1;}
 // An encoder holds one frame until its bitstream has been read back, so a
 // size gets a second instance when the next frame of that size is submitted
 // while the previous one is still on the GPU (see the encode pipeline below).
 // The deque keeps the slots, and their busy flags, at stable addresses.
 struct EncoderSlot{int w=0,h=0;pyrowave_encoder encoder=nullptr;std::atomic<bool> busy{false};};
 std::deque<EncoderSlot> partialEncoders,fullEncoders;
 fullEncoders.emplace_back();fullEncoders.back().w=Width;fullEncoders.back().h=Height;fullEncoders.back().encoder=encoder;
 auto encoderSlotFor=[&](std::deque<EncoderSlot>&slots,int w,int h)->EncoderSlot*{
  int same=0;
  for(auto&e:slots)if(e.w==w&&e.h==h){if(!e.busy.load())return &e;++same;}
  if(same>=2)return nullptr;
  pyrowave_encoder_create_info info=encoderInfo;info.width=w;info.height=h;pyrowave_encoder created=nullptr;
  const auto createStart=Clock::now();
  if(!check(pyrowave_encoder_create(&info,&created),"create encoder"))return nullptr;
  std::fprintf(stderr,"Encoder %dx%d #%d created in %.1f ms\n",w,h,same+1,std::chrono::duration<double,std::milli>(Clock::now()-createStart).count());
  slots.emplace_back();slots.back().w=w;slots.back().h=h;slots.back().encoder=created;return &slots.back();
 };
 // The engine copies every block named in the GPU-written block table without bounds checks
 // (its asserts are compiled out of release builds), so one corrupt entry becomes a wild memcpy
 // and kills the sender. A block is at most 4095 payload words plus an 8-byte header.
 uint64_t rejectedFrames=0;
 auto blockTableProblem=[](const void*table,size_t tableBytes,size_t bitstreamBytes,size_t outputBytes,char*text,size_t textBytes)->bool{
  struct Entry{uint32_t offset,words;};
  const Entry*e=static_cast<const Entry*>(table);const size_t blocks=table?tableBytes/sizeof(Entry):0;
  const uint64_t bitstreamWords=bitstreamBytes/4;uint64_t total=64; // sequence header
  if(!blocks){std::snprintf(text,textBytes,"empty block table");return true;}
  // The sequence number is read through block 0 even when that block carries no data.
  if(uint64_t(e[0].offset)+2>bitstreamWords){std::snprintf(text,textBytes,"block 0 header offset %u beyond %llu words",e[0].offset,(unsigned long long)bitstreamWords);return true;}
  for(size_t i=0;i<blocks;++i){
   if(!e[i].words)continue;
   if(e[i].words<2||e[i].words>8192||uint64_t(e[i].offset)+e[i].words>bitstreamWords){
    std::snprintf(text,textBytes,"block %zu of %zu offset %u words %u in %llu words",i,blocks,e[i].offset,e[i].words,(unsigned long long)bitstreamWords);return true;}
   total+=uint64_t(e[i].words)*4;
  }
  if(total>outputBytes){std::snprintf(text,textBytes,"%llu bytes exceed the %zu byte output buffer",(unsigned long long)total,outputBytes);return true;}
  return false;
 };
 // Full-width strips (scrolling rows, wide animations) get their own class.
 // The tall classes cover a browser or document content area, which is
 // repainted as one rectangle a little shorter than the output.
 const int PartialWidths[]={256,512,768,1024,1536,2048,2304,Width},PartialHeights[]={128,256,384,512,640,768,896,1024,1152,1280,Height};
 auto unite=[](RECT&into,bool&valid,const RECT&r){
  if(r.right<=r.left||r.bottom<=r.top)return;
  if(!valid){into=r;valid=true;return;}
  into.left=std::min(into.left,r.left);into.top=std::min(into.top,r.top);into.right=std::max(into.right,r.right);into.bottom=std::max(into.bottom,r.bottom);
 };
 std::vector<uint8_t> damageMetadata;
 RECT frameDamage{};bool frameDamageValid=false,damageUnknown=true;
 RECT damageHistory[2]{};bool damageHistoryValid[2]{};
 RECT lastPointer{};bool lastPointerValid=false;
 // Encoded keep-alive of an unchanged desktop. Re-encoding it every frame
 // blocks this thread on the GPU readback (several ms behind a game), during
 // which a real desktop update cannot be captured. Valid until the next
 // successful capture changes the snapshot.
 // The cache belongs to the encode pipeline thread; snapshotGeneration names
 // the captured snapshot it was encoded from.
 std::vector<uint8_t> keepAliveBytes;std::vector<pyrowave_packet> keepAlivePackets;VkRect2D keepAliveCrop{};bool keepAliveCached=false;
 uint64_t keepAliveGeneration=0,snapshotGeneration=0;
 uint64_t keepAliveReused=0,pointerOnlyUpdates=0;
 std::vector<double> livePipelineWaitMs;uint64_t pipelineOverlaps=0;
 // A lost partial frame can only leave stale pixels inside its own damage, so
 // the once-a-second repair resends the union of the damage since the last
 // repair instead of the whole output. A full frame occupies the link for a
 // whole frame time and delays every update behind it; it remains as a slower
 // backstop for a receiver that lost its canvas.
 RECT refreshRegion{};bool refreshRegionValid=false;uint64_t refreshSinceFrame=0,repairFrames=0;
 // Everything encoded at the motion budget is resent in fine detail once it
 // has been still for a moment, one strip per frame that carries no new
 // damage. A single large frame would delay the first update after a short
 // pause, such as between two notches of the mouse wheel. The strips repair
 // lost damage as well, so nothing else is resent while the picture is still.
 constexpr int DetailStripHeight=128;
 const int detailStripCount=std::min(32,(Height+DetailStripHeight-1)/DetailStripHeight);
 auto detailStripTop=[&](int i){return std::max(0,std::min(i*DetailStripHeight,Height-DetailStripHeight));};
 // unconfirmed: sent once and possibly lost; confirming: being sent again.
 uint32_t detailStrips=0,unconfirmedStrips=0,confirmingStrips=0;uint64_t detailTouched[32]{},lastDamageFrame=0,detailStripFrames=0;
 // Damage since the last slow repair, which covers a repair that was lost
 // itself. Resending the whole output for that softened text that had not
 // changed at all.
 RECT staleRegion{};bool staleRegionValid=false;uint64_t lastStaleRepair=0;
 uint64_t lastFullFrame=0;
 // Region of each recent frame, by frame number. A frame replaced in the send
 // mailbox never left, so the next frame must cover its region again. Sending
 // a full frame for that instead lengthened the queue exactly while the link
 // was stalled, and one stall cascaded into dozens of full frames.
 struct SentRegion{uint64_t frame=UINT64_MAX;bool full=false;RECT region{};};
 SentRegion sentRegions[64];std::vector<uint32_t> replacedFrames;
 uint64_t totalPartialFrames=0,totalFullFrames=0;std::vector<double> livePartialArea;
 // Why a full frame was sent: no damage metadata, periodic refresh, sender drop, or damage too large.
 uint64_t fullUnknown=0,fullPeriodic=0,fullDropped=0,fullLarge=0,damageWithoutMetadata=0;std::vector<double> liveDamageArea;

	std::vector<uint8_t> initial(size_t(Width) * Height * 4);
	const uint8_t bars[8][3] = {{24,24,24},{24,24,235},{24,235,24},{24,235,235},{235,24,24},{235,24,235},{235,235,24},{235,235,235}};
	for (int y = 0; y < Height; ++y)
	{
		for (int x = 0; x < Width; ++x)
		{
			const int bar = std::min(7, x * 8 / Width);
			const int shade = ((y / 240) & 1) ? 0 : -16;
			const size_t offset = (size_t(y) * Width + x) * 4;
			initial[offset + 0] = uint8_t(std::max(0, std::min(255, int(bars[bar][0]) + shade)));
			initial[offset + 1] = uint8_t(std::max(0, std::min(255, int(bars[bar][1]) + shade)));
			initial[offset + 2] = uint8_t(std::max(0, std::min(255, int(bars[bar][2]) + shade)));
			initial[offset + 3] = 255;
		}
	}
	d3dContext->UpdateSubresource(texture.Get(), 0, nullptr, initial.data(), Width * 4, 0);
	std::vector<uint8_t> patch(192 * 240 * 4);
	std::vector<uint8_t> bitstream(maxFrameBytes + 65536);
	std::vector<pyrowave_packet> packets(maxFrameBytes / PacketBytes + 2048);
 wchar_t traceRuntime[32768]{};DWORD traceLength=GetEnvironmentVariableW(L"SIDEWAVE_RUNTIME",traceRuntime,32768);
 StageTraceWriter stageTrace(traceStages&&traceLength&&traceLength<32768?std::wstring(traceRuntime)+L"\\sender-stages.jsonl":L"");
	std::unique_ptr<DatagramSender> networkSender;
	if(sendPacingMbps>0&&(udpSegmented||sendRio)){std::fprintf(stderr,"Datagram pacing requires the normal IOCP transport\n");return 1;}
	if (udp != INVALID_SOCKET) networkSender.reset(new DatagramSender(udp, remote, bitstream.size(), packets.size(),sendWindow,udpSegmented,sendIocp,sendRio,fec,sendInterleaved,sendPacingMbps,sendContiguous,sendConnected,sendPipelined,sendSkipImmediate,&stageTrace));
	pyrowave_rate_control rate = { maxFrameBytes };
 // A frame is displayed only after its last datagram arrives, so the time it
 // spends on the wire is latency. Bound it by 10 ms at low frame rates:
 // filling a whole 60 FPS period (14 ms, 600+ Mbps) added that much delay to
 // busy desktops and left no margin, so frames were dropped, while the 165 FPS
 // period (6 ms, ~200 KB frames) made small text visibly blurry at 60 FPS.
 double sendLimitCapMs=10.0;
 {wchar_t text[32]{};DWORD n=GetEnvironmentVariableW(L"SIDEWAVE_SEND_LIMIT_MS",text,32);if(n&&n<32){const double v=_wtof(text);if(std::isfinite(v)&&v>=3.0&&v<=20.0)sendLimitCapMs=v;}}
 const double sendLimitMs=std::min(1000.0/CaptureFps,sendLimitCapMs);
 // Never exceed what the paced link carries in three quarters of the limit: the
 // rest absorbs scheduling jitter, so ordinary seconds need no correction.
 size_t sendBudgetCeiling=size_t(maxFrameBytes*(sendLimitMs*CaptureFps/1000.0)),sendBudgetStart=size_t(maxFrameBytes*(sendLimitMs*0.80*CaptureFps/1000.0));
 double pacedMsPerByte=0;
 if(sendPacingMbps>0){
  const size_t paced=PacedFrameBytes(sendPacingMbps,sendLimitMs*0.75,FragmentPayloadBytes,sizeof(DatagramHeader)+(encryptedVideo?32:16)+28+38,packetBoundary,fec);
  pacedMsPerByte=sendLimitMs*0.75/double(paced);sendBudgetCeiling=std::min(sendBudgetCeiling,paced);
 }
 SendBudgetControl sendBudget(sendBudgetStart,sendBudgetCeiling,sendLimitMs,pacedMsPerByte);std::vector<SendLoadSample> liveLoadSamples;
 size_t sendDeadlineBudget=sendDeadlineControl?sendBudget.Budget():maxFrameBytes;double sendMedianMs=0;
 // Bytes for a whole output at the quality that a small changing region gets.
 const double detailFrameBytes=double(Width)*Height*(chroma444?0.45:0.30);
 const double wireBytesPerFrame=linkBudgetMbps>0?linkBudgetMbps*1000000.0/8.0/CaptureFps:0;
 double lastEstimatedWireMbps=0;
	uint64_t timeline = 0;
	std::vector<double> captureMs, encodeMs, packetizeMs, totalMs;
	const auto start = Clock::now();
	const auto measureStart = start + std::chrono::seconds(measureSeconds > 0 ? WarmupSeconds : 0);
	const auto end = measureSeconds > 0 ? start + std::chrono::seconds(WarmupSeconds + measureSeconds) : Clock::time_point::max();
	uint64_t packetBytes = 0;
	uint64_t udpBytes = 0;
	uint64_t measuredFrames = 0;
	uint64_t captureTimeouts = 0;
	uint64_t liveCaptureFrames = 0, liveCaptureTimeouts = 0, liveUdpFrames = 0, liveUdpBytes = 0;
 uint64_t totalEncodedFrames=0,totalEncodedBytes=0;
 std::vector<double> liveEncodedBytes;
 uint64_t liveRepeatedFrames=0;bool haveDesktopFrame=false;uint64_t lastDesktopUtcMs=0;Clock::time_point lastDesktopSourceStart{};
	std::vector<double> liveCaptureMs, liveEncodeMs, liveFrameToUdpMs;
	std::vector<double> livePacketizeMs, liveSendMs, liveSourceAgeMs,liveGpuReadbackMs,liveCpuPacketizeMs,livePacingWaitMs;
 std::vector<double> liveBackpressureMs,liveSubmitMs,liveCallMs,liveSlotMs,livePrepareMs;uint64_t totalBackpressureFrames=0;
 std::vector<double> livePublishIntervals,liveOverwriteAges;
 uint64_t liveAccumulatedSourceFrames=0;
	auto liveReportStart = start;
 wchar_t runtimeBuffer[32768]{};DWORD runtimeLength=GetEnvironmentVariableW(L"SIDEWAVE_RUNTIME",runtimeBuffer,32768);
 std::wstring liveStatsPath;
 if(runtimeLength&&runtimeLength<32768)liveStatsPath=std::wstring(runtimeBuffer)+L"\\sender-live.json";
 else{wchar_t legacy[MAX_PATH]{};DWORD length=GetEnvironmentVariableW(L"LOCALAPPDATA",legacy,MAX_PATH);liveStatsPath=length&&length<MAX_PATH?std::wstring(legacy)+L"\\SideWave\\runtime\\sender-live.json":L"sender-live.json";}
	PyrowaveLiveStatsWriter liveStatsWriter(liveStatsPath);
	auto writeLiveStats = [&]() {
		const auto now = Clock::now();
		const double interval = std::chrono::duration<double>(now - liveReportStart).count();
		if (interval < 0.95)
			return;
		if(networkSender){liveUdpFrames=networkSender->sentFrames.exchange(0);liveUdpBytes=networkSender->sentBytes.exchange(0);networkSender->Samples(liveSendMs,liveFrameToUdpMs,liveSubmitMs,liveCallMs,liveSlotMs,livePrepareMs);}
  if(networkSender)networkSender->QueueSamples(livePublishIntervals,liveOverwriteAges);
  sendMedianMs=percentile(liveSendMs,0.5);
  if(sendDeadlineControl&&networkSender){
   // Adapt frame quality, never the selected FPS, to keep the bounded mailbox
   // from overwriting. Samples carry the real frame size, so receiver-loss
   // scaling cannot make this control grow the budget back.
   networkSender->LoadSamples(liveLoadSamples);
   sendBudget.Observe(liveLoadSamples,rate.maximum_bitstream_size);sendDeadlineBudget=sendBudget.Budget();
   rate.maximum_bitstream_size=std::min(size_t(rate.maximum_bitstream_size),sendDeadlineBudget);
  }
		char json[8192];
		int length = std::snprintf(json, sizeof(json),
			"{\"pid\":%lu,\"elapsed_s\":%.3f,\"interval_s\":%.3f,\"capture_fps\":%.3f,\"capture_timeouts_per_s\":%.3f,\"udp_send_fps\":%.3f,\"udp_mbps\":%.3f,\"capture_p95_ms\":%.3f,\"encode_p50_ms\":%.3f,\"encode_p95_ms\":%.3f,\"frame_to_udp_p95_ms\":%.3f,\"max_frame_bytes\":%llu,\"packet_boundary\":%llu,\"packetize_p95_ms\":%.3f,\"udp_send_p95_ms\":%.3f,\"source_age_p95_ms\":%.3f,\"send_window\":%llu,\"network_queue_dropped_frames\":%llu,\"send_buffer_bytes\":%d,\"udp_segmented\":%s}\n",
			GetCurrentProcessId(), std::chrono::duration<double>(now - start).count(), interval,
			double(liveCaptureFrames) / interval, double(liveCaptureTimeouts) / interval,
			double(liveUdpFrames) / interval, double(liveUdpBytes) * 8.0 / interval / 1000000.0,
			percentile(liveCaptureMs, 0.95), percentile(liveEncodeMs, 0.50), percentile(liveEncodeMs, 0.95),
			percentile(liveFrameToUdpMs, 0.95), (unsigned long long)maxFrameBytes,
			(unsigned long long)packetBoundary, percentile(livePacketizeMs, 0.95), percentile(liveSendMs, 0.95), percentile(liveSourceAgeMs, 0.95),
			(unsigned long long)sendWindow, (unsigned long long)(networkSender ? networkSender->droppedFrames.load() : 0),sendBufferBytes,udpSegmented?"true":"false");
		if(length>1 && length<int(sizeof(json))){
			length-=2;
			length+=std::snprintf(json+length,sizeof(json)-length,",\"send_transport\":\"%s\",\"encrypted_video\":%s,\"fec\":%s,\"send_contiguous\":%s,\"send_connected\":%s,\"target_fps\":%d,\"capture_refresh_hz\":%.3f,\"capture_limit_fps\":%d,\"capture_rate_limited\":%s}\n",sendRio?"rio":sendIocp?"iocp":"events",encryptedVideo?"true":"false",fec?"true":"false",sendContiguous?"true":"false",sendConnected?"true":"false",Fps,captureRefreshHz,CaptureFps,duplication?"true":"false");
		}
  if(length>1&&length<int(sizeof(json))){
   length-=2;
   length+=std::snprintf(json+length,sizeof(json)-length,",\"gpu_readback_p95_ms\":%.3f,\"cpu_packetize_p95_ms\":%.3f,\"capture_pacing_wait_p95_ms\":%.3f,\"source_accumulated_frames\":%llu,\"requested_frame_bytes\":%llu,\"effective_frame_bytes\":%llu,\"link_budget_mbps\":%.3f,\"estimated_wire_mbps\":%.3f,\"capture_pacing_mode\":\"%s\"}\n",percentile(liveGpuReadbackMs,0.95),percentile(liveCpuPacketizeMs,0.95),percentile(livePacingWaitMs,0.95),(unsigned long long)liveAccumulatedSourceFrames,(unsigned long long)maxFrameBytes,(unsigned long long)rate.maximum_bitstream_size,linkBudgetMbps,lastEstimatedWireMbps,legacyCapturePacing?"fixed_phase":"bounded_catch_up");
  }
  if(length>1&&length<int(sizeof(json))){
   length-=2;
   length+=std::snprintf(json+length,sizeof(json)-length,",\"send_deadline_control\":%s,\"send_deadline_budget_bytes\":%llu,\"udp_send_p50_ms\":%.3f}\n",sendDeadlineControl?"true":"false",(unsigned long long)sendDeadlineBudget,sendMedianMs);
  }
  if(length>1&&length<int(sizeof(json))){
   length-=2;
   length+=std::snprintf(json+length,sizeof(json)-length,",\"frame_rate_policy\":\"%s\",\"capture_on_update\":%s,\"repeated_capture_fps\":%.3f,\"capture_timestamp_kind\":\"%s\"}\n",constantFrameRate?"constant":"desktop_updates",captureOnUpdate?"true":"false",double(liveRepeatedFrames)/interval,"desktop_update");
  }
		if(length>1&&length<int(sizeof(json))){
   length-=2;
   length+=std::snprintf(json+length,sizeof(json)-length,",\"encoded_frames_total\":%llu,\"encoded_bytes_total\":%llu,\"udp_sent_frames_total\":%llu,\"udp_sent_bytes_total\":%llu,\"encoded_frame_bytes_p50\":%.0f,\"encoded_frame_bytes_p95\":%.0f,\"encoded_frame_bytes_max\":%.0f,\"sampled_utc_ms\":%llu,\"fec_interleaved\":%s,\"send_pacing_mbps\":%.3f,\"capture_backpressure\":%s,\"capture_backpressure_frames_total\":%llu,\"capture_backpressure_wait_p95_ms\":%.3f,\"process_priority_class\":%lu,\"send_iocp_pipelined\":%s,\"udp_submit_p95_ms\":%.3f,\"udp_submit_max_ms\":%.3f,\"udp_completion_max_ms\":%.3f,\"udp_call_max_ms\":%.3f,\"udp_slot_wait_max_ms\":%.3f,\"udp_prepare_gap_max_ms\":%.3f,\"udp_slot_reuse_bypasses_total\":%llu,\"udp_skip_immediate_enabled\":%s,\"udp_immediate_sends_total\":%llu,\"udp_pending_sends_total\":%llu}\n",(unsigned long long)totalEncodedFrames,(unsigned long long)totalEncodedBytes,(unsigned long long)(networkSender?networkSender->totalSentFrames.load():0),(unsigned long long)(networkSender?networkSender->totalBytes.load():0),percentile(liveEncodedBytes,0.50),percentile(liveEncodedBytes,0.95),percentile(liveEncodedBytes,1.0),(unsigned long long)UtcMs(),fec&&sendInterleaved?"true":"false",sendPacingMbps,captureBackpressure?"true":"false",(unsigned long long)totalBackpressureFrames,percentile(liveBackpressureMs,0.95),GetPriorityClass(GetCurrentProcess()),sendPipelined&&sendIocp&&sendContiguous&&!udpSegmented&&!sendRio?"true":"false",percentile(liveSubmitMs,0.95),percentile(liveSubmitMs,1.0),percentile(liveSendMs,1.0),percentile(liveCallMs,1.0),percentile(liveSlotMs,1.0),percentile(livePrepareMs,1.0),(unsigned long long)(networkSender?networkSender->slotReuseBypasses.load():0),networkSender&&networkSender->immediateCompletionEnabled.load()?"true":"false",(unsigned long long)(networkSender?networkSender->immediateSends.load():0),(unsigned long long)(networkSender?networkSender->pendingSends.load():0));
  }
  if(length>1&&length<int(sizeof(json))){
   length-=2;
   length+=std::snprintf(json+length,sizeof(json)-length,",\"publish_interval_min_ms\":%.3f,\"publish_interval_p95_ms\":%.3f,\"publish_interval_max_ms\":%.3f,\"overwrite_pending_age_p50_ms\":%.3f,\"overwrite_pending_age_max_ms\":%.3f}\n",livePublishIntervals.empty()?0:*std::min_element(livePublishIntervals.begin(),livePublishIntervals.end()),percentile(livePublishIntervals,0.95),percentile(livePublishIntervals,1.0),percentile(liveOverwriteAges,0.50),percentile(liveOverwriteAges,1.0));
  }
  if(length>1&&length<int(sizeof(json))){
   length-=2;
   length+=std::snprintf(json+length,sizeof(json)-length,",\"udp_buffer_pressure_retries_total\":%llu}\n",(unsigned long long)(networkSender?networkSender->bufferPressureRetries.load():0));
  }
  if(length>1&&length<int(sizeof(json))){
   length-=2;
   length+=std::snprintf(json+length,sizeof(json)-length,",\"budget_scale\":%.3f}\n",runtimeBudgetScale.load(std::memory_order_relaxed));
  }
  if(length>1&&length<int(sizeof(json))){
   double areaMean=0;for(double a:livePartialArea)areaMean+=a;if(!livePartialArea.empty())areaMean/=double(livePartialArea.size());
   length-=2;
   length+=std::snprintf(json+length,sizeof(json)-length,",\"partial_frames_enabled\":%s,\"partial_frames_total\":%llu,\"full_frames_total\":%llu,\"partial_frames_live\":%llu,\"partial_area_ratio_mean\":%.4f,\"partial_encoders\":%llu,\"rejected_encoder_frames_total\":%llu}\n",partialFrames?"true":"false",(unsigned long long)totalPartialFrames,(unsigned long long)totalFullFrames,(unsigned long long)livePartialArea.size(),areaMean,(unsigned long long)partialEncoders.size(),(unsigned long long)rejectedFrames);
  }
  if(length>1&&length<int(sizeof(json))){
   double damageMean=0,damageMax=0;for(double a:liveDamageArea){damageMean+=a;damageMax=std::max(damageMax,a);}if(!liveDamageArea.empty())damageMean/=double(liveDamageArea.size());
   length-=2;
   length+=std::snprintf(json+length,sizeof(json)-length,",\"full_reason_unknown_total\":%llu,\"full_reason_periodic_total\":%llu,\"full_reason_dropped_total\":%llu,\"full_reason_large_total\":%llu,\"damage_without_metadata_total\":%llu,\"damage_area_ratio_mean\":%.4f,\"damage_area_ratio_max\":%.4f,\"damage_samples_live\":%llu}\n",(unsigned long long)fullUnknown,(unsigned long long)fullPeriodic,(unsigned long long)fullDropped,(unsigned long long)fullLarge,(unsigned long long)damageWithoutMetadata,damageMean,damageMax,(unsigned long long)liveDamageArea.size());
  }
  if(length>1&&length<int(sizeof(json))){
   length-=2;
   length+=std::snprintf(json+length,sizeof(json)-length,",\"client_cursor\":%s,\"cursor_positions_sent_total\":%llu,\"cursor_shapes_sent_total\":%llu,\"cursor_send_errors_total\":%llu,\"cursor_shape_queries\":%u,\"cursor_last_shape_hr\":%u,\"cursor_last_shape_size\":%u}\n",remoteCursor?"true":"false",(unsigned long long)(remoteCursor?remoteCursor->Positions():0),(unsigned long long)(remoteCursor?remoteCursor->Shapes():0),(unsigned long long)(remoteCursor?remoteCursor->Errors():0),remoteCursor?remoteCursor->shapeQueries.load():0u,remoteCursor?remoteCursor->lastShapeResult.load():0u,remoteCursor?remoteCursor->lastShapeSize.load():0u);
  }
  if(length>1&&length<int(sizeof(json))){
   length-=2;
   length+=std::snprintf(json+length,sizeof(json)-length,",\"keepalive_reused_total\":%llu,\"pointer_only_updates_total\":%llu,\"repair_frames_total\":%llu,\"detail_strips_total\":%llu}\n",(unsigned long long)keepAliveReused,(unsigned long long)pointerOnlyUpdates,(unsigned long long)repairFrames,(unsigned long long)detailStripFrames);
  }
  if(length>1&&length<int(sizeof(json))){
   length-=2;
   length+=std::snprintf(json+length,sizeof(json)-length,",\"encode_pipeline\":%s,\"encode_pipeline_wait_p95_ms\":%.3f,\"encode_pipeline_overlaps_total\":%llu,\"full_encoders\":%llu}\n",encodePipeline?"true":"false",percentile(livePipelineWaitMs,0.95),(unsigned long long)pipelineOverlaps,(unsigned long long)fullEncoders.size());
  }
  livePartialArea.clear();liveDamageArea.clear();livePipelineWaitMs.clear();
		if(length>0&&length<int(sizeof(json)))liveStatsWriter.Publish(json,size_t(length));
  liveEncodedBytes.clear();
		liveCaptureFrames = liveCaptureTimeouts = liveUdpFrames = liveUdpBytes = 0;liveRepeatedFrames=0;
		liveCaptureMs.clear(); liveEncodeMs.clear(); liveFrameToUdpMs.clear();
		livePacketizeMs.clear();liveGpuReadbackMs.clear();liveCpuPacketizeMs.clear();livePacingWaitMs.clear();liveAccumulatedSourceFrames=0; liveSendMs.clear(); liveSourceAgeMs.clear();
   liveBackpressureMs.clear();liveSubmitMs.clear();liveCallMs.clear();liveSlotMs.clear();livePrepareMs.clear();
   livePublishIntervals.clear();liveOverwriteAges.clear();
		liveReportStart = now;
  if(stageTrace.Enabled())pyrowave_device_report_performance_stats(device,StageProfileMessage,&stageTrace,false);
	};
 // Encode pipeline. The GPU finishes an encode only after the work it was
 // already running, several ms when a game renders on it. Waiting for that
 // on the capture thread kept it from acquiring the next desktop update, so
 // readback, packetizing and publishing of a submitted frame run on this
 // thread while capture continues. Frames are published in submission order;
 // at most two are in flight, each on its own encoder instance. The results
 // return to the capture thread, which still owns the rate control.
 struct EncodeJob{EncoderSlot*slot=nullptr;bool partial=false,keepAlive=false,reuse=false,publish=false,measured=false;VkRect2D crop{};uint64_t generation=0;uint32_t id=0;uint64_t utc=0;Clock::time_point frameStart,sourceStart;SenderStageTimes stages;double budgetScale=1.0;};
 struct EncodeResult{bool partial=false,usable=true,reuse=false,measured=false;uint64_t frameBytes=0,wireBytes=0;double budgetScale=1.0,readbackMs=0,packetizeMs=0,cpuPacketizeMs=0,frameMs=0,sourceMs=0;};
 std::mutex pipelineMutex;std::condition_variable pipelineWork,pipelineDone;
 std::deque<EncodeJob> pipelineJobs;std::vector<EncodeResult> pipelineResults;size_t pipelineInFlight=0;bool pipelineStopping=false;int pipelineError=0;
 auto runPipeline=[&]{
  uint64_t rejected=0;
  for(;;){
   EncodeJob job;
   {std::unique_lock<std::mutex> lock(pipelineMutex);pipelineWork.wait(lock,[&]{return pipelineStopping||!pipelineJobs.empty();});
    if(pipelineJobs.empty())return;
    job=pipelineJobs.front();pipelineJobs.pop_front();}
   EncodeResult result;result.partial=job.partial;result.reuse=job.reuse;result.measured=job.measured;result.budgetScale=job.budgetScale;
   size_t packetCount=0;int failure=0;
   if(job.reuse){
    // The snapshot has not changed since this keep-alive was encoded; the
    // receiver decodes every frame independently, so the same bytes are valid.
    if(keepAliveCached&&keepAliveBytes.size()<=bitstream.size()&&keepAlivePackets.size()<=packets.size()){
     std::memcpy(bitstream.data(),keepAliveBytes.data(),keepAliveBytes.size());
     std::copy(keepAlivePackets.begin(),keepAlivePackets.end(),packets.begin());
     packetCount=keepAlivePackets.size();
    }
   }else{
    const auto readbackStart=Clock::now();
    const void* mappedBitstream=nullptr;const void* mappedMetadata=nullptr;size_t mappedSize=0,metadataSize=0;
    if(!check(pyrowave_encoder_get_mapped_raw_bitstream(job.slot->encoder,&mappedBitstream,&mappedSize,&mappedMetadata,&metadataSize),"wait for encoded GPU frame"))failure=15;
    const auto readbackEnd=Clock::now();
    if(stageTrace.Enabled())job.stages.t2=StageUtcUs();
    // Partial frames reserve packet 0 and 16 bytes for the region descriptor.
    const size_t descriptorBytes=job.partial?16:0,firstPacket=job.partial?1:0;
    char tableProblem[192]={};
    if(!failure){
     result.usable=!blockTableProblem(mappedMetadata,metadataSize,mappedSize,bitstream.size()-descriptorBytes,tableProblem,sizeof(tableProblem));
     if(result.usable){
      if(!check(pyrowave_encoder_compute_num_packets(job.slot->encoder,packetBoundary,&packetCount),"compute packet count"))failure=15;
      // An impossible packet count is the same corrupt block table seen from another side.
      else if(packetCount+1>packets.size()){
       std::snprintf(tableProblem,sizeof(tableProblem),"packet count %zu exceeds provisioned capacity %zu",packetCount,packets.size());
       result.usable=false;
      }
     }
    }
    if(failure){result.usable=false;packetCount=0;}
    else if(!result.usable){
     // Drop the frame and resynchronise with a full one instead of copying wild memory.
     ++rejected;
     if(rejected<=10||rejected%100==0)
      std::fprintf(stderr,"Rejected corrupt encoder output #%llu: %s (partial=%d crop=%ux%u)\n",(unsigned long long)rejected,tableProblem,job.partial?1:0,job.partial?job.crop.extent.width:0u,job.partial?job.crop.extent.height:0u);
     packetCount=0;
    }
    else if(!check(pyrowave_encoder_packetize(job.slot->encoder,packets.data()+firstPacket,packetBoundary,&packetCount,
                                              bitstream.data()+descriptorBytes,bitstream.size()-descriptorBytes),"packetize GPU frame")){failure=17;result.usable=false;packetCount=0;}
    else if(job.partial){
     const uint16_t descriptor[4]={uint16_t(job.crop.offset.x),uint16_t(job.crop.offset.y),uint16_t(job.crop.extent.width),uint16_t(job.crop.extent.height)};
     std::memcpy(bitstream.data(),descriptor,sizeof(descriptor));
     for(size_t i=1;i<=packetCount;++i)packets[i].offset+=descriptorBytes;
     packets[0]={0,sizeof(descriptor)};++packetCount;
    }
    const auto packetizeEnd=Clock::now();
    result.readbackMs=std::chrono::duration<double,std::milli>(readbackEnd-readbackStart).count();
    result.packetizeMs=std::chrono::duration<double,std::milli>(packetizeEnd-readbackStart).count();
    result.cpuPacketizeMs=std::chrono::duration<double,std::milli>(packetizeEnd-readbackEnd).count();
    if(job.keepAlive&&job.partial&&result.usable){
     size_t used=0;for(size_t i=0;i<packetCount;++i)used=std::max(used,size_t(packets[i].offset)+size_t(packets[i].size));
     if(used<=bitstream.size()){
      keepAliveBytes.assign(bitstream.begin(),bitstream.begin()+used);keepAlivePackets.assign(packets.begin(),packets.begin()+packetCount);
      std::lock_guard<std::mutex> lock(pipelineMutex);keepAliveCrop=job.crop;keepAliveGeneration=job.generation;keepAliveCached=true;
     }
    }
   }
   for(size_t i=0;i<packetCount;++i)result.frameBytes+=packets[i].size;
   if(stageTrace.Enabled())job.stages.packetized=StageUtcUs();
   // Include encryption, IPv4/UDP and Ethernet framing/IFG in the link budget.
   for(size_t i=0;i<packetCount;++i){
    const uint64_t fragments=(packets[i].size+FragmentPayloadBytes-1)/FragmentPayloadBytes;
    result.wireBytes+=((udpSegmented||sendRio)?fragments*FragmentPayloadBytes:packets[i].size)+fragments*(sizeof(DatagramHeader)+(encryptedVideo?32:16)+28+38);
    if(fec)result.wireBytes+=FragmentPayloadBytes+sizeof(DatagramHeader)+(encryptedVideo?32:16)+28+38;
   }
   if(job.publish&&result.usable&&packetCount){
    if(packetCount>UINT16_MAX){std::fprintf(stderr,"packet count overflow\n");failure=21;}
    else networkSender->Publish(bitstream,packets,packetCount,job.id,job.utc,job.sourceStart,job.stages,job.partial?PartialDatagramMagic:FullDatagramMagic);
   }
   const auto finished=Clock::now();
   result.frameMs=std::chrono::duration<double,std::milli>(finished-job.frameStart).count();
   result.sourceMs=std::chrono::duration<double,std::milli>(finished-job.sourceStart).count();
   {std::lock_guard<std::mutex> lock(pipelineMutex);
    if(failure&&!pipelineError)pipelineError=failure;
    if(job.slot)job.slot->busy.store(false);
    pipelineResults.push_back(result);--pipelineInFlight;}
   pipelineDone.notify_all();
  }
 };
 auto waitPipeline=[&](size_t allowed){std::unique_lock<std::mutex> lock(pipelineMutex);pipelineDone.wait(lock,[&]{return pipelineInFlight<=allowed;});};
 std::vector<EncodeResult> finishedFrames;
 auto drainPipeline=[&]{
  {std::lock_guard<std::mutex> lock(pipelineMutex);finishedFrames.swap(pipelineResults);}
  for(const auto&r:finishedFrames){
   if(!r.reuse){liveGpuReadbackMs.push_back(r.readbackMs);livePacketizeMs.push_back(r.packetizeMs);liveCpuPacketizeMs.push_back(r.cpuPacketizeMs);}
   if(!r.usable){++rejectedFrames;damageUnknown=true;}
   ++totalEncodedFrames;totalEncodedBytes+=r.frameBytes;liveEncodedBytes.push_back(double(r.frameBytes));
   // Quality changes to fit the link; the capture FPS target never changes here.
   if(!r.partial)lastEstimatedWireMbps=double(r.wireBytes)*8.0*CaptureFps/1000000.0;
   // Compare at the unscaled budget so receiver-loss scaling is not undone here.
   const double unscaledWireBytes=double(r.wireBytes)/r.budgetScale;
   if(wireBytesPerFrame>0&&!r.partial&&r.usable){
    if(unscaledWireBytes>wireBytesPerFrame*1.01)
     rate.maximum_bitstream_size=std::max<size_t>(65536,size_t(double(rate.maximum_bitstream_size)*wireBytesPerFrame/unscaledWireBytes*0.99))&~size_t(3);
    else if(unscaledWireBytes<wireBytesPerFrame*0.98&&rate.maximum_bitstream_size<std::min(maxFrameBytes,sendDeadlineBudget))
     rate.maximum_bitstream_size=std::min(std::min(maxFrameBytes,sendDeadlineBudget),rate.maximum_bitstream_size+std::max<size_t>(256,rate.maximum_bitstream_size/200))&~size_t(3);
   }
   if(!networkSender)liveFrameToUdpMs.push_back(r.frameMs);
   if(r.measured){packetizeMs.push_back(r.packetizeMs);totalMs.push_back(r.sourceMs);packetBytes+=r.frameBytes;++measuredFrames;}
  }
  finishedFrames.clear();
 };
 // Declared after everything the thread uses: an early return joins it first.
 struct PipelineThread{
  std::thread thread;std::mutex&mutex;std::condition_variable&work;bool&stopping;
  PipelineThread(std::mutex&m,std::condition_variable&w,bool&s):mutex(m),work(w),stopping(s){}
  void Stop(){if(!thread.joinable())return;{std::lock_guard<std::mutex> lock(mutex);stopping=true;}work.notify_all();thread.join();}
  ~PipelineThread(){Stop();}
 } pipelineThread(pipelineMutex,pipelineWork,pipelineStopping);
 pipelineThread.thread=std::thread(runPipeline);
	const uint64_t totalFrames = measureSeconds > 0 ? uint64_t(Fps) * uint64_t(WarmupSeconds + measureSeconds) : UINT64_MAX;
	// DWM may compose this virtual output at another monitor's refresh rate.
	// Lower profiles must limit real capture/encode work, not just set a mode.
	// A fixed phase and a high-resolution wait keep timer error from accumulating;
	// Constant cadence refreshes the latest snapshot even without desktop damage.
	// Freshness mailboxes still prevent overload from building a latency queue.
	HANDLE captureTimer = nullptr;
	const bool limitCapture = bool(duplication);
	if (limitCapture)
	{
		captureTimer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
		if (!captureTimer) captureTimer = CreateWaitableTimerW(nullptr, FALSE, nullptr);
		if (!captureTimer) { std::fprintf(stderr, "capture pacing timer unavailable: %lu\n", GetLastError()); return 23; }
	}
	const auto capturePeriod = std::chrono::nanoseconds(1000000000ll / CaptureFps);
	auto nextCapture = Clock::now();
	auto lastCaptureStart = Clock::time_point{};
	for (uint64_t frame = 0; frame < totalFrames && (!duplication || Clock::now() < end); ++frame)
	{
		drainPipeline();
		writeLiveStats();
		if(networkSender&&networkSender->error.load()){std::fprintf(stderr,"UDP send failed: %d\n",networkSender->error.load());return 22;}
  {int failed=0;{std::lock_guard<std::mutex> lock(pipelineMutex);failed=pipelineError;}if(failed)return failed;}
		const auto pacingBegin=Clock::now();
  // Update-driven cadence: wait inside AcquireNextFrame until the deadline, so
  // a desktop update is captured immediately instead of at the next fixed
  // phase; the deadline still sends a repeated snapshot to keep the FPS.
  const bool updateDriven=captureOnUpdate&&constantFrameRate&&haveDesktopFrame&&duplication;
  // Pointer-only updates can arrive at the mouse polling rate; keep at least
  // 0.95 of the frame period between captures so the rate stays bounded.
  // A desktop that updates faster than the target (DWM may compose this
  // output at another monitor's rate) is then sent at most 5% above it; 0.8
  // allowed 25%, which overran the per-frame wire budget and dropped frames.
  const auto earliestCapture=lastCaptureStart+capturePeriod*19/20;
  if (limitCapture && updateDriven && earliestCapture > Clock::now())
  {
   LARGE_INTEGER due{};
   due.QuadPart = -std::max<int64_t>(1, std::chrono::duration_cast<std::chrono::nanoseconds>(earliestCapture - Clock::now()).count() / 100);
   if (!SetWaitableTimer(captureTimer, &due, 0, nullptr, nullptr, FALSE) || WaitForSingleObject(captureTimer, INFINITE) != WAIT_OBJECT_0)
   { std::fprintf(stderr, "capture spacing wait failed: %lu\n", GetLastError()); return 23; }
  }
  if (limitCapture && !updateDriven && nextCapture > Clock::now())
		{
			LARGE_INTEGER due{};
			due.QuadPart = -std::max<int64_t>(1, std::chrono::duration_cast<std::chrono::nanoseconds>(nextCapture - Clock::now()).count() / 100);
			if (!SetWaitableTimer(captureTimer, &due, 0, nullptr, nullptr, FALSE) || WaitForSingleObject(captureTimer, INFINITE) != WAIT_OBJECT_0)
			{ std::fprintf(stderr, "capture pacing wait failed: %lu\n", GetLastError()); return 23; }
		}
		livePacingWaitMs.push_back(std::chrono::duration<double,std::milli>(Clock::now()-pacingBegin).count());
  const auto capacityBegin=Clock::now();
  if(captureBackpressure&&networkSender&&networkSender->WaitForCapacity(capturePeriod))++totalBackpressureFrames;
  liveBackpressureMs.push_back(std::chrono::duration<double,std::milli>(Clock::now()-capacityBegin).count());
  const auto frameStart = Clock::now();
  SenderStageTimes stages{};
  if(stageTrace.Enabled())stages.pacingWait=uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(frameStart-pacingBegin).count());
		const auto captureStart = Clock::now();
		auto copyStart = captureStart;
		auto sourceStart = captureStart;
		uint64_t captureUtcMs = UtcMs();
		if (duplication)
		{
			DXGI_OUTDUPL_FRAME_INFO captureInfo = {};
			ComPtr<IDXGIResource> desktopResource;
			// Wake on the actual desktop update. Zero-timeout polling at a second
			// 165 Hz phase can miss alternating frames after coarse timer wakeups.
			UINT acquireTimeout=constantFrameRate?1:20;
   // Round up: a repeat must never pre-empt an update due at the deadline.
   if(updateDriven)acquireTimeout=UINT(std::max<int64_t>(0,(std::chrono::duration_cast<std::chrono::microseconds>(nextCapture-Clock::now()).count()+999)/1000));
			HRESULT acquireResult = duplication->AcquireNextFrame(acquireTimeout, &captureInfo, &desktopResource);
   // With a client-drawn pointer a pointer-only update changes no pixel of
   // the video. Consume it here and keep waiting: sent as a frame it would
   // take a frame slot and hold the next desktop update back by the capture
   // spacing below.
   while(updateDriven&&remoteCursor&&SUCCEEDED(acquireResult)&&!captureInfo.LastPresentTime.QuadPart&&!captureInfo.AccumulatedFrames&&!captureInfo.TotalMetadataBufferSize){
    remoteCursor->UpdateShape(duplication.Get(),captureInfo);desktopResource.Reset();duplication->ReleaseFrame();++pointerOnlyUpdates;
    captureInfo={};
    acquireTimeout=UINT(std::max<int64_t>(0,(std::chrono::duration_cast<std::chrono::microseconds>(nextCapture-Clock::now()).count()+999)/1000));
    acquireResult=duplication->AcquireNextFrame(acquireTimeout,&captureInfo,&desktopResource);
   }
			if (acquireResult == DXGI_ERROR_WAIT_TIMEOUT)
			{
				++captureTimeouts;
				++liveCaptureTimeouts;
    if(!constantFrameRate||!haveDesktopFrame){if(constantFrameRate)nextCapture=Clock::now()+capturePeriod;continue;}
			}
			if (FAILED(acquireResult) && acquireResult!=DXGI_ERROR_WAIT_TIMEOUT)
			{
				std::fprintf(stderr, "Desktop Duplication AcquireNextFrame failed: 0x%08lx\n", (unsigned long)acquireResult);
				return 20;
			}
			copyStart = Clock::now();
   // Only a real capture starts the spacing interval. A repeated snapshot
   // must not: the update that follows it would wait up to 0.8 periods.
   if(SUCCEEDED(acquireResult))lastCaptureStart=copyStart;
   if(stageTrace.Enabled()){stages.t0=StageUtcUs();stages.acquireWait=uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(copyStart-captureStart).count());stages.accumulated=captureInfo.AccumulatedFrames;}
			if (limitCapture)
			{
				if(legacyCapturePacing){do { nextCapture += capturePeriod; } while (nextCapture <= copyStart);}
    // Phase follows the update. The extra margin lets the next update of a
    // continuously refreshing desktop arrive first instead of being preceded
    // by a redundant repeat; static desktops return to the exact cadence.
    else if(updateDriven&&SUCCEEDED(acquireResult))nextCapture=copyStart+capturePeriod+std::chrono::milliseconds(2);
    else{
     // Retain at most one deadline of catch-up credit. Do not skip an
     // additional whole interval solely because capture/encode woke late.
     nextCapture+=capturePeriod;
     if(copyStart-nextCapture>capturePeriod)nextCapture=copyStart;
    }
    if(SUCCEEDED(acquireResult))liveAccumulatedSourceFrames+=std::max<UINT>(1,captureInfo.AccumulatedFrames);
			}
			// Timestamp the actual source desktop update, before capture/encode.
			// LastPresentTime uses the local QPC clock, not the laptop UTC clock.
   // Preserve the actual source update time in repeated frames. System
   // display feedback counts latency once per distinct displayed source.
			LARGE_INTEGER sourceUpdated{};
			// A client-drawn pointer is not in the video, so pointer moves are not source updates.
			sourceUpdated.QuadPart=remoteCursor?captureInfo.LastPresentTime.QuadPart:std::max(captureInfo.LastPresentTime.QuadPart,captureInfo.LastMouseUpdateTime.QuadPart);
			if (sourceUpdated.QuadPart > 0)
			{
				LARGE_INTEGER qpcNow{}, qpcFrequency{};
				QueryPerformanceCounter(&qpcNow); QueryPerformanceFrequency(&qpcFrequency);
				const double ageMs = std::max(0.0, double(qpcNow.QuadPart - sourceUpdated.QuadPart) * 1000.0 / qpcFrequency.QuadPart);
    captureUtcMs = UtcMs() - uint64_t(ageMs);sourceStart = Clock::now() - std::chrono::nanoseconds(int64_t(ageMs * 1000000.0));
				liveSourceAgeMs.push_back(ageMs);
    // Space from when this capture was due, not from when this thread got
    // to it: the update itself, or the earliest allowed time if it arrived
    // before that. A late wake-up (encode or GPU readback of the previous
    // frame) would otherwise push the next update of a desktop refreshing
    // exactly at the target rate behind the spacing, frame after frame.
    if(SUCCEEDED(acquireResult)&&updateDriven)lastCaptureStart=std::min(copyStart,std::max(earliestCapture,sourceStart));
    if(stageTrace.Enabled())stages.source=StageUtcUs()-uint64_t(ageMs*1000.0);
			}
   if(remoteCursor&&SUCCEEDED(acquireResult)&&!captureInfo.LastPresentTime.QuadPart&&haveDesktopFrame){captureUtcMs=lastDesktopUtcMs;sourceStart=lastDesktopSourceStart;}
   if(SUCCEEDED(acquireResult)){
			ComPtr<ID3D11Texture2D> desktopTexture;
			if (FAILED(desktopResource.As(&desktopTexture)))
				return 20;
			d3dContext->CopyResource(texture.Get(), desktopTexture.Get());++snapshotGeneration;
			if(remoteCursor)remoteCursor->UpdateShape(duplication.Get(),captureInfo);
			else desktopPointer.Draw(d3dDevice.Get(),d3dContext.Get(),duplication.Get(),texture.Get(),captureInfo,Width,Height);
   if(partialFrames){
    // Move and dirty rectangles must be read before ReleaseFrame.
    if(captureInfo.TotalMetadataBufferSize){
     damageMetadata.resize(captureInfo.TotalMetadataBufferSize);UINT used=0;
     if(SUCCEEDED(duplication->GetFrameMoveRects(UINT(damageMetadata.size()),reinterpret_cast<DXGI_OUTDUPL_MOVE_RECT*>(damageMetadata.data()),&used))){
      const auto*moves=reinterpret_cast<const DXGI_OUTDUPL_MOVE_RECT*>(damageMetadata.data());
      for(UINT i=0;i<used/sizeof(DXGI_OUTDUPL_MOVE_RECT);++i){
       const RECT&d=moves[i].DestinationRect;unite(frameDamage,frameDamageValid,d);
       const RECT s{moves[i].SourcePoint.x,moves[i].SourcePoint.y,moves[i].SourcePoint.x+(d.right-d.left),moves[i].SourcePoint.y+(d.bottom-d.top)};unite(frameDamage,frameDamageValid,s);
      }
     }else damageUnknown=true;
     used=0;
     if(SUCCEEDED(duplication->GetFrameDirtyRects(UINT(damageMetadata.size()),reinterpret_cast<RECT*>(damageMetadata.data()),&used))){
      const auto*dirty=reinterpret_cast<const RECT*>(damageMetadata.data());
      for(UINT i=0;i<used/sizeof(RECT);++i)unite(frameDamage,frameDamageValid,dirty[i]);
     }else damageUnknown=true;
    }else if(captureInfo.LastPresentTime.QuadPart){damageUnknown=true;++damageWithoutMetadata;}
    // The pointer is composed by us, so its old and new boxes are damage too.
    RECT pointer{};const bool pointerValid=!remoteCursor&&desktopPointer.Bounds(Width,Height,pointer);
    if(pointerValid!=lastPointerValid||captureInfo.PointerShapeBufferSize||(pointerValid&&!EqualRect(&pointer,&lastPointer))){
     if(lastPointerValid)unite(frameDamage,frameDamageValid,lastPointer);
     if(pointerValid)unite(frameDamage,frameDamageValid,pointer);
    }
    lastPointer=pointer;lastPointerValid=pointerValid;
   }
			duplication->ReleaseFrame();haveDesktopFrame=true;lastDesktopUtcMs=captureUtcMs;lastDesktopSourceStart=sourceStart;
   }else{++liveRepeatedFrames;captureUtcMs=lastDesktopUtcMs;sourceStart=lastDesktopSourceStart;}
		}
		else
			update_patch(d3dContext.Get(), texture.Get(), patch, int(uint64_t(frame) * 19 % (Width - 192)), uint64_t(frame));
		acquire.sync.value = ++timeline;
		d3dContext4->Signal(fence.Get(), timeline);
		const auto captureEnd = Clock::now();
		++liveCaptureFrames;
		liveCaptureMs.push_back(std::chrono::duration<double, std::milli>(captureEnd - copyStart).count());

		const auto encodeStart = Clock::now();
  if(stageTrace.Enabled())stages.t1=StageUtcUs();
  // At most one earlier frame may still be on the GPU when this one is
  // submitted; without the pipeline every frame completes before the next.
  size_t framesInFlight=0;
  {const auto waitStart=Clock::now();
   {std::unique_lock<std::mutex> lock(pipelineMutex);pipelineDone.wait(lock,[&]{return pipelineInFlight<(encodePipeline?size_t(2):size_t(1));});framesInFlight=pipelineInFlight;}
   livePipelineWaitMs.push_back(std::chrono::duration<double,std::milli>(Clock::now()-waitStart).count());}
  EncoderSlot*frameSlot=nullptr;pyrowave_rate_control frameRate=rate;
  // Receiver-loss scaling shrinks the encoded frame. rate stays the unscaled
  // budget that the link and send-deadline controls below keep adjusting.
  const double budgetScale=runtimeBudgetScale.load(std::memory_order_relaxed);
  frameRate.maximum_bitstream_size=std::max<size_t>(65536,size_t(double(rate.maximum_bitstream_size)*budgetScale))&~size_t(3);
  VkRect2D crop{};bool partialFrame=false,keepAlive=false,detailFrame=false;
  if(partialFrames){
   RECT lostRegion{};bool lostRegionValid=false,dropNeedsFull=false;
   if(networkSender)networkSender->TakeReplaced(replacedFrames);else replacedFrames.clear();
   if(replacedFrames.size()>=DatagramSender::MaxReplacedFrames)dropNeedsFull=true;
   const bool fullLeft=std::find(replacedFrames.begin(),replacedFrames.end(),uint32_t(lastFullFrame))==replacedFrames.end();
   for(const uint32_t id:replacedFrames){
    if(fullLeft&&int32_t(uint32_t(lastFullFrame)-id)>0)continue; // a later full frame covers it
    const SentRegion&lost=sentRegions[id%64];
    if(uint32_t(lost.frame)!=id||lost.full)dropNeedsFull=true;
    else unite(lostRegion,lostRegionValid,lost.region);
   }
   if(frameDamageValid){if(!refreshRegionValid)refreshSinceFrame=frame;unite(refreshRegion,refreshRegionValid,frameDamage);}
   if(frameDamageValid)unite(staleRegion,staleRegionValid,frameDamage);
   // Every second while the stream starts (the first full frame may be lost
   // before the receiver is ready). The receiver keeps its canvas afterwards,
   // so later ones are a rare backstop and never interrupt a still picture.
   const bool starting=frame<uint64_t(CaptureFps)*5;
   const uint64_t fullInterval=uint64_t(CaptureFps)*(starting?1:300);
   if(frameDamageValid||damageUnknown)lastDamageFrame=frame;
   const uint64_t settleFrames=std::max<uint64_t>(3,uint64_t(CaptureFps)*3/20);
   const bool settled=constantFrameRate&&frame-lastDamageFrame>=settleFrames;
   // A link that cannot carry the normal budget gets proportionally less detail.
   const double detailBytes=std::max(double(rate.maximum_bitstream_size),detailFrameBytes*(sendDeadlineControl?sendBudget.Headroom():1.0))*budgetScale;
   bool full=damageUnknown||frame==0||(frame-lastFullFrame>=fullInterval&&(starting||!settled))||dropNeedsFull;
   if(damageUnknown)++fullUnknown;else if(dropNeedsFull)++fullDropped;else if(full)++fullPeriodic;
   if(frameDamageValid)liveDamageArea.push_back(double(frameDamage.right-frameDamage.left)*(frameDamage.bottom-frameDamage.top)/(double(Width)*Height));
   // Resend the previous two frames' damage so one lost partial frame heals.
   RECT region=frameDamage;bool regionValid=frameDamageValid;
   for(int i=0;i<2;++i)if(damageHistoryValid[i])unite(region,regionValid,damageHistory[i]);
   if(lostRegionValid)unite(region,regionValid,lostRegion);
   // A picture that stays still for a second gets its strips once more, in
   // case one of them was lost.
   if(!detailStrips&&unconfirmedStrips&&settled&&frame-lastDamageFrame>=uint64_t(CaptureFps)){
    detailStrips=confirmingStrips=unconfirmedStrips;unconfirmedStrips=0;
   }
   int detailStrip=-1;
   if(!full&&constantFrameRate&&!frameDamageValid&&!lostRegionValid)
    for(int i=0;i<detailStripCount&&detailStrip<0;++i)if((detailStrips>>i&1)&&frame-detailTouched[i]>=settleFrames)detailStrip=i;
   const bool detail=detailStrip>=0;
   // All damage is resent once more within a second of first appearing.
   const bool repair=!full&&!detail&&!settled&&refreshRegionValid&&frame-refreshSinceFrame>=uint64_t(CaptureFps);
   if(repair){unite(region,regionValid,refreshRegion);++repairFrames;}
   if(!full&&!detail&&!settled&&staleRegionValid&&frame-lastStaleRepair>=uint64_t(CaptureFps)*5){
    unite(region,regionValid,staleRegion);staleRegionValid=false;lastStaleRepair=frame;
   }
   if(detail){
    region={0,detailStripTop(detailStrip),Width,std::min(Height,detailStripTop(detailStrip)+DetailStripHeight)};regionValid=true;
    const uint32_t strip=1u<<detailStrip;detailStrips&=~strip;++detailStripFrames;
    if(confirmingStrips&strip)confirmingStrips&=~strip;else unconfirmedStrips|=strip;
    // Every damaged strip has been resent since it last changed.
    if(!detailStrips)refreshRegionValid=staleRegionValid=false;
   }
   if(!full){
    if(!regionValid){region={0,0,1,1};regionValid=true;keepAlive=true;} // cadence keep-alive
    const int bw=region.right-region.left,bh=region.bottom-region.top;int cw=0,ch=0;
    for(int w:PartialWidths)if(w>=bw&&w<=Width){cw=w;break;}
    for(int h:PartialHeights)if(h>=bh&&h<=Height){ch=h;break;}
    // Beyond about four fifths of the output a partial frame saves little.
    if(cw&&ch&&double(cw)*ch<=0.82*double(Width)*Height){
     const int x=std::max(0,std::min(Width-cw,int(region.left)-(cw-bw)/2))&~1,y=std::max(0,std::min(Height-ch,int(region.top)-(ch-bh)/2))&~1;
     if(EncoderSlot*partial=encoderSlotFor(partialEncoders,cw,ch)){
      crop={{x,y},{uint32_t(cw),uint32_t(ch)}};partialFrame=true;frameSlot=partial;
      // At least the bits per pixel of the full-frame budget. A small region
      // gets full detail while it stays within half the time of a full frame.
      const double area=double(cw)*ch/(double(Width)*Height),budget=double(rate.maximum_bitstream_size)*budgetScale;
      const double regionBytes=detail?std::max(16384.0,budget*0.5):std::max(16384.0,std::max(budget*area,std::min(detailBytes*area,budget*0.5)));
      frameRate.maximum_bitstream_size=size_t(regionBytes)&~size_t(3);detailFrame=detail;
      livePartialArea.push_back(double(cw)*ch/(double(Width)*Height));
     }
    }
    if(!partialFrame)++fullLarge;
   }
   if(partialFrame)++totalPartialFrames;
   else{
    ++totalFullFrames;lastFullFrame=frame;damageUnknown=false;damageHistoryValid[0]=damageHistoryValid[1]=false;
    staleRegionValid=false;lastStaleRepair=frame;}
   if(!detail&&!keepAlive)for(int i=0;i<detailStripCount;++i)
    if(!partialFrame||(crop.offset.y<detailStripTop(i)+DetailStripHeight&&crop.offset.y+int(crop.extent.height)>detailStripTop(i))){
     const uint32_t strip=1u<<i;detailStrips|=strip;unconfirmedStrips&=~strip;confirmingStrips&=~strip;detailTouched[i]=frame;
    }
   // This frame's own damage starts the next repair interval: the repair or
   // full frame that carried it can be lost as well.
   if(!partialFrame||repair){refreshRegionValid=frameDamageValid;if(frameDamageValid){refreshRegion=frameDamage;refreshSinceFrame=frame;}}
   // Damage that needed one of the largest classes is not resent by the next
   // two frames: that would turn one large update into three. Like a full
   // frame it is healed by the repair above, or at once by the next frame of
   // a region that keeps changing.
   const bool largeDamage=partialFrame&&frameDamageValid&&double(crop.extent.width)*crop.extent.height>0.75*double(Width)*Height&&
    double(frameDamage.right-frameDamage.left)*(frameDamage.bottom-frameDamage.top)>0.5*double(Width)*Height;
   if(partialFrame&&!detail){damageHistory[1]=damageHistory[0];damageHistoryValid[1]=damageHistoryValid[0];damageHistory[0]=frameDamage;damageHistoryValid[0]=frameDamageValid&&!largeDamage;}
   frameDamageValid=false;
  }
  scaleInfo.crop_rect=partialFrame?&crop:nullptr;
  auto encodeEnd=encodeStart;
  bool reuseKeepAlive=false;
  if(keepAlive&&partialFrame){
   std::lock_guard<std::mutex> lock(pipelineMutex);
   reuseKeepAlive=keepAliveCached&&keepAliveGeneration==snapshotGeneration&&
    crop.offset.x==keepAliveCrop.offset.x&&crop.offset.y==keepAliveCrop.offset.y&&crop.extent.width==keepAliveCrop.extent.width&&crop.extent.height==keepAliveCrop.extent.height;
  }
  if(reuseKeepAlive){frameSlot=nullptr;++keepAliveReused;}
  else{
   if(!partialFrame){
    frameSlot=encoderSlotFor(fullEncoders,Width,Height);
    // No second full-frame encoder: fall back to one frame at a time.
    if(!frameSlot){waitPipeline(0);framesInFlight=0;frameSlot=&fullEncoders.front();}
   }
   if(framesInFlight)++pipelineOverlaps;
   release.sync.value = ++timeline;
   // Large moving pictures stop at the floor instead of filling the budget with
   // detail nobody sees; the strips of a still picture restore all of it.
   const bool floorOn=qualityFloor>0&&!detailFrame&&frameRate.maximum_bitstream_size>150000;
   pyrowave_encoder_set_quality_floor(frameSlot->encoder,floorOn?qualityFloor:0);
   if (!check(pyrowave_encoder_encode_gpu_scaled(frameSlot->encoder, &acquire, &release, &scaleInfo, &frameRate), "GPU encode"))
    return 14;
   encodeEnd = Clock::now();
   if(stageTrace.Enabled())stages.t1Return=StageUtcUs();
   liveEncodeMs.push_back(std::chrono::duration<double, std::milli>(encodeEnd - encodeStart).count());
   // Queued on the D3D11 context: the next copy into the shared texture runs
   // on the GPU only after this encode has read it.
   if (FAILED(d3dContext4->Wait(fence.Get(), timeline)))
   {
    std::fprintf(stderr, "D3D11 wait for Vulkan encode failed\n");
    return 18;
   }
   frameSlot->busy.store(true);
  }
  {
   EncodeJob job;job.slot=frameSlot;job.partial=partialFrame;job.keepAlive=keepAlive;job.reuse=reuseKeepAlive;job.crop=crop;job.generation=snapshotGeneration;
   job.publish=udp != INVALID_SOCKET && frameStart >= measureStart && frameStart < end;
   job.measured=measureSeconds > 0 && frameStart >= measureStart && frameStart < end;
   job.id=uint32_t(frame);job.utc=captureUtcMs;job.frameStart=frameStart;job.sourceStart=sourceStart;job.stages=stages;job.budgetScale=budgetScale;
   if(job.publish)sentRegions[frame%64]={frame,!partialFrame,{LONG(crop.offset.x),LONG(crop.offset.y),LONG(crop.offset.x+crop.extent.width),LONG(crop.offset.y+crop.extent.height)}};
   if(job.measured)
   {
    captureMs.push_back(std::chrono::duration<double, std::milli>(captureEnd - copyStart).count());
    encodeMs.push_back(std::chrono::duration<double, std::milli>(encodeEnd - encodeStart).count());
   }
   {std::lock_guard<std::mutex> lock(pipelineMutex);pipelineJobs.push_back(job);++pipelineInFlight;}
   pipelineWork.notify_one();
  }
  if(!encodePipeline){waitPipeline(0);drainPipeline();}
		const auto target = start + std::chrono::nanoseconds((int64_t(frame) + 1) * 1000000000ll / Fps);
		if (!duplication && target > Clock::now())
			std::this_thread::sleep_until(target);
	}
	waitPipeline(0);drainPipeline();pipelineThread.Stop();
	writeLiveStats();
	if (captureTimer) CloseHandle(captureTimer);
	if(networkSender){networkSender->Stop();udpBytes=networkSender->totalBytes.load();}
	const double elapsed = std::chrono::duration<double>(Clock::now() - measureStart).count();
	std::wstring jsonCaptureDisplayText;
	for (wchar_t ch : captureDisplayText)
	{
		if (ch == L'\\' || ch == L'"')
			jsonCaptureDisplayText.push_back(L'\\');
		jsonCaptureDisplayText.push_back(ch);
	}
	std::printf("{\"codec\":\"PyroWave\",\"gpu_shared_texture\":true,\"source\":\"%ls\",\"adapter_vendor\":%u,\"width\":%d,\"height\":%d,\"target_fps\":%d,\"warmup_s\":%d,\"measure_s\":%d,\"max_frame_bytes\":%llu,\"measured_frames\":%llu,\"capture_timeouts\":%llu,\"elapsed_s\":%.3f,\"fps\":%.3f,\"packet_bytes\":%llu,\"udp_bytes\":%llu,\"mean_bitrate_mbps\":%.3f,\"capture_p95_ms\":%.3f,\"encode_p50_ms\":%.3f,\"encode_p95_ms\":%.3f,\"packetize_p95_ms\":%.3f,\"encode_to_packets_p50_ms\":%.3f,\"encode_to_packets_p95_ms\":%.3f,\"frame_to_udp_p95_ms\":%.3f}\n",
	            jsonCaptureDisplayText.c_str(), adapterDesc.VendorId, Width, Height, Fps, WarmupSeconds, measureSeconds, (unsigned long long)maxFrameBytes,
	            (unsigned long long)measuredFrames, (unsigned long long)captureTimeouts, elapsed, measuredFrames / elapsed,
	            (unsigned long long)packetBytes, (unsigned long long)udpBytes,
	            double(packetBytes) * 8.0 / elapsed / 1000000.0,
	            percentile(captureMs, 0.95), percentile(encodeMs, 0.50), percentile(encodeMs, 0.95),
	            percentile(packetizeMs, 0.95), percentile(totalMs, 0.50), percentile(totalMs, 0.95), percentile(totalMs, 0.95));

	for(auto&e:partialEncoders)pyrowave_encoder_destroy(e.encoder);
	for(auto&e:fullEncoders)pyrowave_encoder_destroy(e.encoder);
	pyrowave_sync_object_destroy(sync);
	pyrowave_image_destroy(image);
	pyrowave_device_destroy(device);
	CloseHandle(fenceHandle);
	CloseHandle(textureHandle);
	if (udp != INVALID_SOCKET) { closesocket(udp); WSACleanup(); }
	return measuredFrames >= uint64_t(Fps * measureSeconds * 0.90) ? 0 : 19;
}
#endif
