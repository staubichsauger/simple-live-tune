#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>

namespace simplelivetune::dsp {

// Lowest and highest value seen over roughly the last windowSeconds, and how
// the values are distributed between them, in constant time and memory. Resolution is one eighth of the window.
class RecentRange {
public:
    void prepare(double updateRateHz, double windowSeconds)
    {
        updatesPerBucket_ = std::max(1, static_cast<int>(std::lround(updateRateHz * windowSeconds / kBuckets)));
        reset();
    }

    void reset()
    {
        buckets_.fill({});
        bucket_ = 0;
        updates_ = 0;
    }

    void add(float value)
    {
        skip();
        auto& bucket = buckets_[bucket_];
        bucket.low = std::min(bucket.low, value);
        bucket.high = std::max(bucket.high, value);
        bucket.count += 1.0;
        bucket.sum += value;
        bucket.squares += static_cast<double>(value) * value;
    }

    // Let one update pass without a value.
    void skip()
    {
        if (updates_ == updatesPerBucket_) {
            updates_ = 0;
            bucket_ = (bucket_ + 1) % kBuckets;
            buckets_[bucket_] = {};
        }
        ++updates_;
    }

    [[nodiscard]] bool empty() const { return low() > high(); }
    [[nodiscard]] float low() const { return total().low; }
    [[nodiscard]] float high() const { return total().high; }
    [[nodiscard]] float middle() const
    {
        const auto all = total();
        return 0.5f * (all.low + all.high);
    }

    // Mean squared distance from the middle of the range, relative to its
    // ends: 1 when the values sit at either end, 0.5 for a sine wave.
    [[nodiscard]] float squareness() const
    {
        const auto all = total();
        const auto middle = 0.5 * (static_cast<double>(all.low) + all.high);
        const auto halfRange = 0.5 * (static_cast<double>(all.high) - all.low);
        if (all.count < 1.0 || halfRange <= 0.0)
            return 0.0f;
        const auto meanSquare = (all.squares - 2.0 * middle * all.sum) / all.count + middle * middle;
        return static_cast<float>(meanSquare / (halfRange * halfRange));
    }

private:
    static constexpr std::size_t kBuckets = 8;

    struct Bucket {
        float low = std::numeric_limits<float>::max();
        float high = std::numeric_limits<float>::lowest();
        double count = 0.0;
        double sum = 0.0;
        double squares = 0.0;
    };

    [[nodiscard]] Bucket total() const
    {
        Bucket all;
        for (const auto& bucket : buckets_) {
            all.low = std::min(all.low, bucket.low);
            all.high = std::max(all.high, bucket.high);
            all.count += bucket.count;
            all.sum += bucket.sum;
            all.squares += bucket.squares;
        }
        return all;
    }

    std::array<Bucket, kBuckets> buckets_ {};
    std::size_t bucket_ = 0;
    int updates_ = 0;
    int updatesPerBucket_ = 1;
};

} // namespace simplelivetune::dsp
