// The per-target scale bookkeeping, kept separate from the IL2CPP plumbing on purpose: this is
// the part the photo-mode bug lived in, and a pure state machine can be replayed against the
// scenario that broke it without a running game.
//
// THE BUG THIS EXISTS TO PREVENT
// ------------------------------
// The first version kept ONE "original scale" slot for the whole plugin and dropped it whenever
// the target's identity changed. Photo mode drives a separate model, so entering it changed the
// identity, and the single slot then read the value the plugin had written on the WORLD
// character (2x) as that model's baseline -- so leaving photo mode produced 2x * 2x = 4x.
//
// Keeping one record per transform makes each target remember its own pre-write size, so a world
// character and a photo model can be scaled in either order without either value being mistaken
// for the other's baseline.
#pragma once

#include <array>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

namespace charscale {

struct Vec3f {
    float x, y, z;
    float& Axis(std::size_t index) noexcept {
        return index == 0 ? x : index == 1 ? y : z;
    }
    float Axis(std::size_t index) const noexcept {
        return index == 0 ? x : index == 1 ? y : z;
    }
    bool operator==(const Vec3f&) const = default;
};

// One target: the managed data address it was resolved from, the live Transform we wrote, and
// both the pre-write and the written scale.
struct ScaleRecord {
    std::uint64_t data{};
    std::uint64_t transform{};
    Vec3f original{1.0f, 1.0f, 1.0f};
    Vec3f applied{1.0f, 1.0f, 1.0f};
    bool yielded{};
    std::chrono::steady_clock::time_point seen{};
};

inline bool SameVec(const Vec3f& a, const Vec3f& b) noexcept {
    for (std::size_t axis = 0; axis < 3; ++axis) {
        const float scale = std::max({1.0f, std::fabs(a.Axis(axis)), std::fabs(b.Axis(axis))});
        if (std::fabs(a.Axis(axis) - b.Axis(axis)) > 1e-4f * scale) return false;
    }
    return true;
}

// A bounded table: characters and photo models churn, and an unbounded map of dead addresses
// would grow with every scene change.
class ScaleRecords {
   public:
    static constexpr std::size_t kMaximum = 16;

    std::vector<ScaleRecord>& all() noexcept { return records_; }
    const std::vector<ScaleRecord>& all() const noexcept { return records_; }
    std::size_t size() const noexcept { return records_.size(); }

    ScaleRecord* Find(const std::uint64_t transform) noexcept {
        for (auto& record : records_)
            if (record.transform == transform) return &record;
        return nullptr;
    }

    // Records what the target looked like before this write and returns the record to write
    // through. `current` is what the live transform reports right now.
    //
    // The two conditions below are the whole point of the table:
    //   * a different `data` on the same transform means the object address was REUSED by another
    //     entity, so the scale in front of us belongs to that new entity and is its baseline;
    //   * a meaningful game write yields this target until disable/re-enable, rather than
    //     multiplying an animation's adjustment to our already-scaled value again.
    ScaleRecord& Observe(const std::uint64_t data, const std::uint64_t transform,
                         const Vec3f& current) {
        ScaleRecord* record = Find(transform);
        if (record != nullptr && record->data != data) {
            record->data = data;
            record->original = current;
            record->applied = current;
            record->yielded = false;
        } else if (record != nullptr && !SameVec(current, record->applied)) {
            record->yielded = true;
        }
        if (record == nullptr) {
            EvictOldest();
            ScaleRecord fresh;
            fresh.data = data;
            fresh.transform = transform;
            fresh.original = current;
            fresh.applied = current;
            records_.push_back(fresh);
            record = &records_.back();
        }
        record->seen = std::chrono::steady_clock::now();
        return *record;
    }

    // The scale to write: the recorded original times the factor. Computed in double because the
    // factor has no upper bound, then pinned to the largest finite value the engine's own float
    // field can hold -- a scale that overflows to infinity is not a bigger model, it is a broken
    // matrix.
    static Vec3f Target(const ScaleRecord& record, const double factor) noexcept {
        Vec3f target{};
        for (std::size_t axis = 0; axis < 3; ++axis) {
            const double scaled = static_cast<double>(record.original.Axis(axis)) * factor;
            const float limit = std::numeric_limits<float>::max();
            target.Axis(axis) = !std::isfinite(scaled) || scaled > limit || scaled < -limit
                                    ? (scaled < 0.0 ? -limit : limit)
                                    : static_cast<float>(scaled);
        }
        return target;
    }

    // The largest per-axis ratio, which is what the eye reads as the model's size. A non-uniform
    // localScale has no single ratio, and this is the only one that stays meaningful.
    static double Ratio(const ScaleRecord& record) noexcept {
        if (record.yielded) return 1.0;
        double ratio = 1.0;
        for (std::size_t axis = 0; axis < 3; ++axis) {
            const double original = record.original.Axis(axis);
            if (std::fabs(original) <= 1e-6) continue;
            const double candidate = static_cast<double>(record.applied.Axis(axis)) / original;
            if (std::isfinite(candidate) && candidate > ratio) ratio = candidate;
        }
        return ratio;
    }

    void Clear() noexcept { records_.clear(); }

   private:
    // The oldest record is usually a target that is already gone; writing to an address that no
    // longer resolves is what the resolve check exists to prevent, so nothing is written back.
    void EvictOldest() noexcept {
        if (records_.size() < kMaximum) return;
        auto oldest = records_.begin();
        for (auto it = records_.begin(); it != records_.end(); ++it)
            if (it->seen < oldest->seen) oldest = it;
        records_.erase(oldest);
    }

    std::vector<ScaleRecord> records_;
};

}  // namespace charscale
