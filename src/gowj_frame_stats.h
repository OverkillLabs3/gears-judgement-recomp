// gowj - frame times behind the performance overlay.
//
// Every game of this family counts the same way: lows are the average of the slowest 1% and 0.1% of the
// frames of the last minute, shown after ten seconds. A pause of a quarter of a second or more is loading:
// counting starts over, or the lows would describe the loading for a minute.

#pragma once

#include <algorithm>
#include <cstddef>
#include <functional>
#include <vector>

class FrameStats {
 public:
  struct Summary {
    double fps = 0, frame_ms = 0, low1 = 0, low01 = 0;
    bool lows_ready = false;
  };

  void Add(double now_ms, double frame_ms) {
    if (frame_ms <= 0) return;
    if (frame_ms >= 250) return frames_.clear();
    frames_.push_back({now_ms, frame_ms});
    size_t old = 0;
    while (old < frames_.size() && now_ms - frames_[old].at > 60000) ++old;
    if (old > 256) frames_.erase(frames_.begin(), frames_.begin() + ptrdiff_t(old));  // in blocks
  }

  Summary Get(double now_ms) const {
    Summary s;
    double sum = 0;
    int count = 0;
    for (auto f = frames_.rbegin(); f != frames_.rend() && now_ms - f->at <= 1000; ++f) {
      sum += f->ms;
      ++count;
    }
    if (count == 0) return s;
    s.frame_ms = sum / count;
    s.fps = 1000 / s.frame_ms;
    if (now_ms - frames_.front().at < 10000) return s;
    std::vector<double> times;
    times.reserve(frames_.size());
    for (const auto& f : frames_) times.push_back(f.ms);
    std::sort(times.begin(), times.end(), std::greater<>());
    const auto low = [&](double share) {
      const size_t n = std::max<size_t>(1, size_t(double(times.size()) * share));
      double total = 0;
      for (size_t i = 0; i < n; ++i) total += times[i];
      return 1000 * double(n) / total;
    };
    s.low1 = low(0.01);
    s.low01 = low(0.001);
    s.lows_ready = true;
    return s;
  }

  // The newest `count` frame times, oldest first.
  std::vector<float> Recent(size_t count) const {
    std::vector<float> result;
    for (size_t i = frames_.size() > count ? frames_.size() - count : 0; i < frames_.size(); ++i)
      result.push_back(float(frames_[i].ms));
    return result;
  }

 private:
  struct Frame {
    double at, ms;
  };
  std::vector<Frame> frames_;
};
