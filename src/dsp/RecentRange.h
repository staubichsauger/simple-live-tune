#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>

namespace simplelivetune::dsp {

// Lowest and highest value seen over roughly the last windowSeconds, in
// constant time and memory. Resolution is one eighth of the window.
class RecentRange {
public:
    void prepare(double updateRateHz, double windowSeconds)
    {
        updatesPerBucket_ = std::max(1, static_cast<int>(std::lround(updateRateHz * windowSeconds / kBuckets)));
        reset();
    }

    void reset()
    {
        low_.fill(kEmptyLow);
        high_.fill(kEmptyHigh);
        bucket_ = 0;
        updates_ = 0;
    }

    void add(float value)
    {
        skip();
        low_[bucket_] = std::min(low_[bucket_], value);
        high_[bucket_] = std::max(high_[bucket_], value);
    }

    // Let one update pass without a value.
    void skip()
    {
        if (updates_ == updatesPerBucket_) {
            updates_ = 0;
            bucket_ = (bucket_ + 1) % kBuckets;
            low_[bucket_] = kEmptyLow;
            high_[bucket_] = kEmptyHigh;
        }
        ++updates_;
    }

    [[nodiscard]] bool empty() const { return low() > high(); }
    [[nodiscard]] float low() const { return *std::min_element(low_.begin(), low_.end()); }
    [[nodiscard]] float high() const { return *std::max_element(high_.begin(), high_.end()); }

private:
    static constexpr std::size_t kBuckets = 8;
    static constexpr float kEmptyLow = std::numeric_limits<float>::max();
    static constexpr float kEmptyHigh = std::numeric_limits<float>::lowest();

    std::array<float, kBuckets> low_ {};
    std::array<float, kBuckets> high_ {};
    std::size_t bucket_ = 0;
    int updates_ = 0;
    int updatesPerBucket_ = 1;
};

} // namespace simplelivetune::dsp
