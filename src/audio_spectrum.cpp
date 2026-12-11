#include "audio_spectrum.h"

#include <obs.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <complex>
#include <mutex>
#include <thread>

namespace obsffgl {
namespace {
constexpr unsigned kSampleRate = 48000;
constexpr size_t kWindow = 4096, kHop = 1024, kRing = 16384;
constexpr double kPi = 3.14159265358979323846;
// Supported builds require lock-free audio callback and snapshot atomics.
static_assert(std::atomic<float>::is_always_lock_free);
static_assert(std::atomic<unsigned>::is_always_lock_free);

// Logarithmic bands, with 8 low and 20 mid bins matching Macroblock's
// documented low/mid/high split. This is not a claim of Resolume parity.
double edge(size_t index) {
  if(index<=8) return 20.0*std::pow(250.0/20.0,index/8.0);
  if(index<=28) return 250.0*std::pow(10.0,(index-8)/20.0);
  return 2500.0*std::pow(8.0,(index-28)/36.0);
}

class Analyzer {
 public:
  Analyzer() {
    for(size_t i=0;i<kWindow;i++) {
      window_[i]=float(0.5-0.5*std::cos(2*kPi*i/(kWindow-1)));
      sum_+=window_[i];
    }
    for(size_t i=0;i<kWindow/2;i++) {
      const auto phase=-2*kPi*i/kWindow;
      twiddle_[i]={float(std::cos(phase)),float(std::sin(phase))};
    }
    for(size_t i=0;i<kSpectrumBins;i++) {
      const double lo=edge(i)*kWindow/kSampleRate,hi=edge(i+1)*kWindow/kSampleRate;
      first_[i]=std::clamp<size_t>(size_t(std::ceil(lo)),1,kWindow/2);
      last_[i]=std::clamp<size_t>(size_t(std::ceil(hi))-1,first_[i],kWindow/2);
    }
  }
  void append(float sample) {
    pcm_[pos_]=std::isfinite(sample)?sample:0.f;
    pos_=(pos_+1)%kWindow;
  }
  Spectrum analyze() {
    for(size_t i=0,j=0;i<kWindow;i++) {
      fft_[j]={pcm_[(pos_+i)%kWindow]*window_[i],0};
      size_t bit=kWindow/2;
      for(;bit && (j&bit);bit>>=1)j^=bit;
      j^=bit;
    }
    for(size_t len=2;len<=kWindow;len*=2)
      for(size_t i=0;i<kWindow;i+=len)
        for(size_t j=0;j<len/2;j++) {
          auto u=fft_[i+j],v=fft_[i+j+len/2]*twiddle_[j*kWindow/len];
          fft_[i+j]=u+v;fft_[i+j+len/2]=u-v;
        }
    Spectrum result{};
    for(size_t b=0;b<result.size();b++) {
      float peak=0;
      for(size_t i=first_[b];i<=last_[b];i++)peak=std::max(peak,std::abs(fft_[i]));
      result[b]=std::clamp(2*peak/sum_,0.f,1.f);
    }
    return result;
  }
 private:
  size_t pos_=0;
  float sum_=0;
  std::array<float,kWindow> window_{},pcm_{};
  std::array<std::complex<float>,kWindow> fft_{};
  std::array<std::complex<float>,kWindow/2> twiddle_{};
  std::array<size_t,kSpectrumBins> first_{},last_{};
};
}

class AudioSpectrum {
 public:
  explicit AudioSpectrum(unsigned mix):mix_(mix) {
    for(auto& bin:bins_)bin.store(0.f,std::memory_order_relaxed);
    output_=obs_get_audio();
    if(!output_) {
      blog(LOG_WARNING,"[obs-ffgl] OBS audio is unavailable for spectrum track %u",mix_+1);
      return;
    }
    audio_convert_info conversion{};
    conversion.samples_per_sec=kSampleRate;
    conversion.format=AUDIO_FORMAT_FLOAT_PLANAR;
    conversion.speakers=SPEAKERS_MONO;
    connected_=audio_output_connect(output_,mix_,&conversion,callback,this);
    if(!connected_)
      blog(LOG_WARNING,"[obs-ffgl] could not connect spectrum track %u",mix_+1);
    if(connected_) {
      try {
        worker_=std::thread([this]{run();});
      } catch(...) {
        audio_output_disconnect(output_,mix_,callback,this);
        connected_=false;
        blog(LOG_WARNING,"[obs-ffgl] could not start spectrum worker for track %u",mix_+1);
      }
    }
  }
  ~AudioSpectrum() {
    if(connected_)audio_output_disconnect(output_,mix_,callback,this);
    stop_.store(true,std::memory_order_release);
    if(worker_.joinable())worker_.join();
  }
  bool connected() const {return connected_;}
  bool read(Spectrum& result) const {
    auto before=sequence_.load(std::memory_order_acquire);
    if(before&1)return false;
    Spectrum local{};
    for(size_t i=0;i<local.size();i++)local[i]=bins_[i].load(std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_acquire);
    if(before!=sequence_.load(std::memory_order_relaxed))return false;
    result=local;return true;
  }
 private:
  static void callback(void* opaque,size_t,struct audio_data* data) {
    auto& self=*static_cast<AudioSpectrum*>(opaque);
    if(!data||!data->data[0])return;
    const auto* samples=reinterpret_cast<const float*>(data->data[0]);
    // Only this producer advances write_; acquiring read_ observes slots
    // already consumed and released by the reader. A stale read is conservative.
    const unsigned w=self.write_.load(std::memory_order_relaxed);
    const unsigned r=self.read_.load(std::memory_order_acquire);
    const unsigned count=std::min<unsigned>(data->frames,kRing-(w-r));
    for(unsigned i=0;i<count;i++)self.ring_[(w+i)%kRing]=samples[i];
    self.write_.store(w+count,std::memory_order_release);
  }
  void publish(const Spectrum& spectrum) {
    sequence_.fetch_add(1,std::memory_order_acq_rel);
    for(size_t i=0;i<spectrum.size();i++)bins_[i].store(spectrum[i],std::memory_order_relaxed);
    sequence_.fetch_add(1,std::memory_order_release);
  }
  void run() {
    Analyzer analyzer;
    unsigned accumulated=0;
    auto last=std::chrono::steady_clock::now();
    bool expired=false;
    while(!stop_.load(std::memory_order_acquire)) {
      unsigned r=read_.load(std::memory_order_relaxed);
      const unsigned w=write_.load(std::memory_order_acquire);
      if(r!=w) {
        last=std::chrono::steady_clock::now();
        expired=false;
        while(r!=w) {
          analyzer.append(ring_[r%kRing]);++r;++accumulated;
        }
        read_.store(r,std::memory_order_release);
        if(accumulated>=kHop) {
          publish(analyzer.analyze());accumulated=0;
        }
      } else if(!expired && std::chrono::steady_clock::now()-last>std::chrono::milliseconds(200)) {
        publish(Spectrum{});expired=true;
        analyzer=Analyzer{};accumulated=0;
      }
      // Poll off the real-time callback; never take a mutex or wake a
      // condition variable from the OBS audio thread. 10ms is below one hop.
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
  }
  audio_t* output_=nullptr;
  unsigned mix_=0;
  bool connected_=false;
  std::thread worker_;
  std::atomic<bool> stop_{false};
  std::array<float,kRing> ring_{};
  std::atomic<unsigned> read_{0},write_{0},sequence_{0};
  std::array<std::atomic<float>,kSpectrumBins> bins_{};
};

std::shared_ptr<AudioSpectrum> acquireAudioSpectrum(unsigned mix) {
  if(mix>=MAX_AUDIO_MIXES)return {};
  static std::mutex mutex;
  static std::array<std::weak_ptr<AudioSpectrum>,MAX_AUDIO_MIXES> cache;
  std::lock_guard<std::mutex> lock(mutex);
  if(auto existing=cache[mix].lock())return existing;
  auto created=std::make_shared<AudioSpectrum>(mix);
  if(!created->connected())return {};
  cache[mix]=created;return created;
}
bool readAudioSpectrum(const std::shared_ptr<AudioSpectrum>& source,Spectrum& result) {
  if(!source){result={};return true;}
  return source->read(result);
}
float spectrumElement(const Spectrum& spectrum,unsigned index,unsigned count) {
  if(!count||index>=count)return 0;
  if(count<=kSpectrumBins) {
    const size_t lo=index*kSpectrumBins/count;
    const size_t hi=(index+1)*kSpectrumBins/count;
    return *std::max_element(spectrum.begin()+lo,spectrum.begin()+hi);
  }
  const float x=float(index)*(kSpectrumBins-1)/(count-1);
  const size_t lo=size_t(x),hi=std::min(lo+1,kSpectrumBins-1);
  return spectrum[lo]+(spectrum[hi]-spectrum[lo])*(x-lo);
}
}
