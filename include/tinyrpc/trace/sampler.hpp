#ifndef TINYRPC_TRACE_SAMPLER_HPP
#define TINYRPC_TRACE_SAMPLER_HPP

#include <cmath>
#include <cstdint>

#include "tinyrpc/codec/frame.hpp"
#include "tinyrpc/constants.hpp"

namespace tinyrpc::trace {

// Decides per request whether its span is exported.
//
// The verdict has to be a function of the trace id alone. Every hop of a trace
// sees the same id, so a deterministic sampler makes the whole trace sampled or
// dropped without a sampling flag on the wire, and without the subscriber having to
// trust a boolean a peer sent.
//
// Called on the reactor threads that serve requests, so an implementation has to
// be safe to call concurrently; the ones below are stateless after construction.
class Sampler {
public:
    Sampler(const Sampler&) = delete;
    Sampler& operator=(const Sampler&) = delete;

    virtual ~Sampler() = default;

    virtual bool should_sample(const codec::TraceId& trace_id) const noexcept = 0;

protected:
    Sampler() = default;
};

class AlwaysOnSampler final : public Sampler {
public:
    bool should_sample(const codec::TraceId&) const noexcept override { return true; }
};

class NeverSampleSampler final : public Sampler {
public:
    bool should_sample(const codec::TraceId&) const noexcept override { return false; }
};

// Keeps a fixed share of traces: ids whose hash falls into the sampled buckets.
// Buckets rather than floating point arithmetic in the hot path, and a share
// expressed as a ratio so the same sampler can be configured per environment.
class RatioSampler final : public Sampler {
public:
    explicit RatioSampler(double ratio) noexcept : threshold_(threshold_for(ratio)) {}

    bool should_sample(const codec::TraceId& trace_id) const noexcept override {
        return bucket_of(trace_id) < threshold_;
    }

private:
    static std::uint32_t threshold_for(double ratio) noexcept {
        if (ratio <= 0.0) {
            return 0;
        }
        if (ratio >= 1.0) {
            return TRACE_SAMPLE_BUCKET_COUNT;
        }
        const double scaled = ratio * static_cast<double>(TRACE_SAMPLE_BUCKET_COUNT);
        const auto buckets = static_cast<std::uint32_t>(std::lround(scaled));
        return buckets > TRACE_SAMPLE_BUCKET_COUNT ? TRACE_SAMPLE_BUCKET_COUNT : buckets;
    }

    // FNV-1a over the 16 id bytes, folded into the bucket range. Self contained and
    // fixed: the same id has to land in the same bucket on every hop and in every
    // process, which rules out a per process hash seed.
    static std::uint32_t bucket_of(const codec::TraceId& trace_id) noexcept {
        constexpr std::uint64_t kOffsetBasis = 0xCBF29CE484222325ULL;
        constexpr std::uint64_t kPrime = 0x100000001B3ULL;
        std::uint64_t hash = kOffsetBasis;
        for (const std::uint8_t byte : trace_id) {
            hash ^= static_cast<std::uint64_t>(byte);
            hash *= kPrime;
        }
        return static_cast<std::uint32_t>(hash % TRACE_SAMPLE_BUCKET_COUNT);
    }

    std::uint32_t threshold_ = 0;
};

}  // namespace tinyrpc::trace

#endif  // TINYRPC_TRACE_SAMPLER_HPP
