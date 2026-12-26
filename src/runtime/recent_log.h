#pragma once
// One game process, one monotonic clock. Freeze a short mutable tail and
// share completed blocks. Formatting and storage both run off-thread.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>
#include <cstdint>

namespace rt::diagnostics {
constexpr double windowSeconds=1800.;
constexpr unsigned blockSeconds=10;
struct Line { double at; std::string text; };
struct Present { double at; uint64_t surface; bool mission; };
struct Block {
  explicit Block(uint64_t n):index(n){}
  uint64_t index;
  std::vector<Line> lines;
  std::vector<Present> frames;
  size_t used=0;
  unsigned dropped=0;
  double lastDropped=0;
};
struct Sample {
  unsigned frames=0,intervals=0,slow=0,severe=0,mission=0;
  double total=0,worst=0;
  void add(const Present& now,const Present* prev){
    ++frames;
    if(now.mission)++mission;
    if(!prev || prev->surface!=now.surface || prev->mission!=now.mission)return;
    const double gap=(now.at-prev->at)*1000.;
    if(gap<=0)return;
    ++intervals;total+=gap;
    worst=std::max(worst,gap);
    slow+=gap>=50.;severe+=gap>=100.;
  }
  double fps() const{return total>0?1000.*intervals/total:0.;}
};
struct Snapshot {
  double start=0,end=0;
  std::vector<std::shared_ptr<const Block>> blocks;
  bool write(FILE* out) const {
    const size_t seconds=std::max<size_t>(1,size_t(std::ceil(end-start)));
    std::vector<Sample> bins(seconds);
    const Present* previous=nullptr;
    Sample all,tail;
    unsigned dropped=0,lines=0;
    for(const auto& b:blocks){
      if(b->lastDropped>=start)dropped+=b->dropped;
      for(const auto& f:b->frames){
        if(f.at<start || f.at>end)continue;
        all.add(f,previous);
        // Align the last bin to the press. Count stalls spanning seconds.
        auto index=seconds-1-std::min(seconds-1,size_t(end-f.at));
        bins[index].add(f,previous);
        if(f.at>=end-10.)tail.add(f,previous && previous->at>=end-10.?previous:nullptr);
        previous=&f;
      }
    }
    std::fprintf(out,"# monotonic_start_s=%.6f monotonic_end_s=%.6f duration_s=%.6f limit_s=1800\n",
                 start,end,end-start);
    std::fprintf(out,"# Successful EGL swaps. FPS excludes changes of surface or scene mode.\n");
    std::fprintf(out,"# frames=%u last_frame_age_ms=%.3f burst_lines_omitted=%u\n",
                 all.frames,previous?(end-previous->at)*1000.:-1.,dropped);
    std::fprintf(out,"# last_10s frames=%u fps=%.3f worst_ms=%.3f gaps_ge_50ms=%u gaps_ge_100ms=%u\n",
                 tail.frames,tail.fps(),tail.worst,tail.slow,tail.severe);
    std::fprintf(out,"\n# Frame history by second (0 fps means no comparable intervals)\n"
                     "# until_game_s,frames,mission_frames,fps,worst_ms,ge_50ms,ge_100ms\n");
    for(size_t i=0;i<seconds;++i){
      const auto& m=bins[i];
      std::fprintf(out,"%.6f,%u,%u,%.3f,%.3f,%u,%u\n",
                   end-double(seconds-i-1),m.frames,m.mission,m.fps(),m.worst,m.slow,m.severe);
    }
    std::fprintf(out,"\n# Per-frame detail for final 15 seconds\n# game_s,mode,gap_ms\n");
    previous=nullptr;
    for(const auto& b:blocks)for(const auto& f:b->frames){
      if(f.at<start || f.at>end)continue;
      if(f.at>=end-15.){
        const double ms=previous && previous->mission==f.mission && previous->surface==f.surface?
                        (f.at-previous->at)*1000.:0.;
        std::fprintf(out,"%.6f,%s,%.3f\n",f.at,f.mission?"mission":"menu/video",ms);
      }
      previous=&f;
    }
    std::fprintf(out,"\n# ACFA runtime log\n");
    for(const auto& b:blocks)for(const auto& row:b->lines){
      if(row.at<start || row.at>end)continue;
      if(std::fwrite(row.text.data(),1,row.text.size(),out)!=row.text.size())return false;
      ++lines;
    }
    std::fprintf(out,"# END ACFA capture lines=%u frames=%u\n",lines,all.frames);
    return !std::ferror(out);
  }
};

class History {
  std::mutex mutex;
  std::deque<std::shared_ptr<Block>> blocks;
  Block& current(double t) {
    const auto index=uint64_t(t)/blockSeconds;
    if(blocks.empty() || index>blocks.back()->index){
      blocks.push_back(std::make_shared<Block>(index));
      while(blocks.front()->index+uint64_t(windowSeconds)/blockSeconds<index)blocks.pop_front();
    }
    return *blocks.back();
  }
public:
  void line(double t,std::string_view head,std::string_view text,bool important) {
    std::lock_guard lock(mutex);
    auto& b=current(t);
    // Bound bursts independently for every ten seconds. Reserve space for
    // performance and error messages. Frame timing has its own storage.
    constexpr size_t budget=128*1024,reserve=24*1024;
    const size_t cost=sizeof(Line)+head.size()+text.size()+1;
    if(b.used+cost>budget+(important?reserve:0)){
      ++b.dropped;b.lastDropped=t;return;
    }
    std::string row;
    row.reserve(head.size()+text.size()+1);
    row.append(head).append(text).push_back('\n');
    b.lines.push_back({t,std::move(row)});
    b.used+=cost;
  }
  void frame(double t,uint64_t surface,bool mission) {
    std::lock_guard lock(mutex);
    auto& f=current(t).frames;
    if(f.empty())f.reserve(320);
    f.push_back({t,surface,mission});
  }
  std::unique_ptr<Snapshot> freeze(double t) {
    auto s=std::make_unique<Snapshot>();
    s->start=std::max(0.,t-windowSeconds);s->end=t;
    std::lock_guard lock(mutex);
    s->blocks.reserve(blocks.size());
    for(const auto& b:blocks){
      if((b->index+1)*blockSeconds<=s->start)continue;
      if(b==blocks.back())s->blocks.push_back(std::make_shared<Block>(*b));
      else s->blocks.push_back(b);
    }
    return s;
  }
};
inline History& recent(){static History history;return history;}
} // namespace rt::diagnostics
