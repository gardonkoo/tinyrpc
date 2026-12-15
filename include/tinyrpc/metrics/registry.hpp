#ifndef TINYRPC_METRICS_REGISTRY_HPP
#define TINYRPC_METRICS_REGISTRY_HPP

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"

namespace tinyrpc::metrics {

// Upper bounds of the default latency histogram, in seconds. They span the range
// a unary handler realistically occupies, from one microsecond to five seconds,
// and stay dense where the measurements actually cluster.
inline constexpr std::array<double, 21> kDefaultHistogramBounds{
    0.000001, 0.0000025, 0.000005, 0.00001, 0.000025, 0.00005, 0.0001,
    0.00025,  0.0005,    0.001,    0.0025,  0.005,    0.01,    0.025,
    0.05,     0.1,       0.25,     0.5,     1.0,      2.5,     5.0};

// One bucket per bound plus the +Inf overflow bucket.
inline constexpr std::size_t METRICS_HISTOGRAM_BUCKET_COUNT = kDefaultHistogramBounds.size() + 1;

// Process wide metric registry with a Prometheus text renderer.
//
// Counters are monotonic, gauges move both ways, and histograms accumulate
// observations into fixed buckets. Every sample is keyed by its name plus an
// optional label set, so a scrape emits one # HELP / # TYPE block per family
// followed by one line per label combination. Names and label names are syntax
// checked and length limited, so user supplied text can never break the
// exposition format.
//
// Look a series up once and keep the pointer: add/set/observe on it are lock
// free, which is what the request path uses. The string based helpers are for
// call sites that touch a metric once and prefer the shorter form.
class Registry {
    // One label name and value, in the canonical order -- sorted by name -- that both the series
    // key and the rendered text are built from. Declared here rather than below so a series can
    // keep its own copy of the label set next to the text it renders to.
    using LabelPair = std::pair<std::string, std::string>;

public:
    enum class Type { Counter, Gauge, Histogram };

    // One key/value pair on a sample. Values are escaped when rendered.
    struct Label {
        std::string_view name;
        std::string_view value;
    };

    using Labels = std::initializer_list<Label>;

    // One series as it stood when snapshot() was taken: descriptors, label pairs and values,
    // copied out of the registry.
    //
    // A copy rather than a view, because both encoders walk the whole table and then spend
    // time formatting it -- the Prometheus renderer into a string, the OTLP pusher into a
    // request body and then a network round trip. Holding the registry lock across that would
    // stall every thread recording into it, and a scrape is not worth a stalled request path.
    // At the documented ceiling the copy is a few hundred kilobytes.
    struct Sample {
        std::string name;
        std::string help;
        Type type = Type::Counter;
        std::vector<std::pair<std::string, std::string>> labels;
        std::uint64_t counter = 0;
        double gauge = 0.0;
        std::uint64_t count = 0;
        std::uint64_t sum_nanoseconds = 0;
        // Per-bucket counts, not cumulative: index i holds the observations that landed in
        // bucket i and the last entry holds the overflow. Prometheus wants cumulative counts,
        // so its renderer adds them up; OTLP wants them the way they are stored here.
        std::array<std::uint64_t, METRICS_HISTOGRAM_BUCKET_COUNT> buckets{};
    };

    // A resolved series. Handles are owned by the registry and stay valid until
    // it is destroyed; recording into one takes no lock and allocates nothing.
    class Series {
    public:
        Series(const Series&) = delete;
        Series& operator=(const Series&) = delete;

        Type type() const noexcept { return type_; }

        const std::string& name() const noexcept { return name_; }

        // Counter: adds `delta`, which must be positive to stay monotonic.
        void add(std::uint64_t delta = 1) noexcept {
            counter_.fetch_add(delta, std::memory_order_relaxed);
        }

        // Gauge: replaces the current value.
        void set(double value) noexcept { gauge_.store(value, std::memory_order_relaxed); }

        // Histogram: records one observation in seconds.
        void observe(double seconds) noexcept {
            if (!(seconds > 0.0)) {
                seconds = 0.0;
            }
            std::size_t index = 0;
            while (index < kDefaultHistogramBounds.size() &&
                   kDefaultHistogramBounds[index] < seconds) {
                ++index;
            }
            buckets_[index].fetch_add(1, std::memory_order_relaxed);
            sum_ns_.fetch_add(static_cast<std::uint64_t>(std::llround(seconds * 1e9)),
                              std::memory_order_relaxed);
            count_.fetch_add(1, std::memory_order_relaxed);
        }

        std::uint64_t counter() const noexcept { return counter_.load(std::memory_order_relaxed); }

        double gauge() const noexcept { return gauge_.load(std::memory_order_relaxed); }

        std::uint64_t count() const noexcept { return count_.load(std::memory_order_relaxed); }

        std::uint64_t sum_nanoseconds() const noexcept {
            return sum_ns_.load(std::memory_order_relaxed);
        }

        std::uint64_t bucket(std::size_t index) const noexcept {
            return index < buckets_.size() ? buckets_[index].load(std::memory_order_relaxed) : 0;
        }

    private:
        friend class Registry;

        Series(Type type, std::string name, std::string help, std::vector<LabelPair> labels,
               std::string label_text)
            : type_(type),
              name_(std::move(name)),
              help_(std::move(help)),
              labels_(std::move(labels)),
              label_text_(std::move(label_text)) {
            for (auto& bucket : buckets_) {
                bucket.store(0, std::memory_order_relaxed);
            }
        }

        Type type_;
        std::string name_;
        std::string help_;
        // The label set twice: as pairs, which is what an encoder walks, and as the canonical
        // text the Prometheus renderer appends verbatim. Keeping both is a few bytes per series
        // against re-escaping the text on every scrape and re-parsing it for every push.
        std::vector<LabelPair> labels_;
        std::string label_text_;
        std::atomic<std::uint64_t> counter_{0};
        std::atomic<double> gauge_{0.0};
        std::array<std::atomic<std::uint64_t>, METRICS_HISTOGRAM_BUCKET_COUNT> buckets_{};
        std::atomic<std::uint64_t> sum_ns_{0};
        std::atomic<std::uint64_t> count_{0};
    };

    // Looks up or creates the series for (name, labels). Calling it from a hot
    // path defeats the purpose: resolve once, then use the pointer.
    Expected<Series*> series(std::string_view name, std::string_view help, Type type,
                             Labels labels = Labels{}) {
        std::vector<LabelPair> sorted;
        std::string label_text;
        if (!normalize_labels(labels, sorted, label_text)) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        std::string key = make_key(name, sorted);
        std::lock_guard<std::mutex> lock(mutex_);
        const auto iterator = series_.find(key);
        if (iterator != series_.end()) {
            if (iterator->second->type() != type) {
                return ErrorCode::INVALID_ARGUMENT;
            }
            return iterator->second.get();
        }
        if (!is_valid_name(name)) {
            return ErrorCode::INVALID_ARGUMENT;
        }
        if (series_.size() >= METRICS_MAX_METRIC_COUNT) {
            return ErrorCode::LIMIT_EXCEEDED;
        }
        // Series has a private constructor, so it is created here and not
        // through make_unique, which the friend declaration does not cover.
        std::unique_ptr<Series> created(new Series(
            type, std::string(name), std::string(help.substr(0, METRICS_MAX_HELP_LENGTH)),
            std::move(sorted), std::move(label_text)));
        Series* handle = created.get();
        series_.emplace(std::move(key), std::move(created));
        return handle;
    }

    Expected<void> add_counter(std::string_view name, std::string_view help,
                               std::uint64_t delta = 1) {
        return add_counter(name, help, Labels{}, delta);
    }

    Expected<void> add_counter(std::string_view name, std::string_view help, Labels labels,
                               std::uint64_t delta = 1) {
        if (delta == 0) {
            return make_ok();
        }
        const Expected<Series*> sample = series(name, help, Type::Counter, labels);
        if (!sample) {
            return sample.error();
        }
        sample.value()->add(delta);
        return make_ok();
    }

    Expected<void> set_gauge(std::string_view name, std::string_view help, double value) {
        return set_gauge(name, help, Labels{}, value);
    }

    Expected<void> set_gauge(std::string_view name, std::string_view help, Labels labels,
                             double value) {
        const Expected<Series*> sample = series(name, help, Type::Gauge, labels);
        if (!sample) {
            return sample.error();
        }
        sample.value()->set(value);
        return make_ok();
    }

    Expected<void> observe_histogram(std::string_view name, std::string_view help, double value) {
        return observe_histogram(name, help, Labels{}, value);
    }

    Expected<void> observe_histogram(std::string_view name, std::string_view help, Labels labels,
                                     double value) {
        const Expected<Series*> sample = series(name, help, Type::Histogram, labels);
        if (!sample) {
            return sample.error();
        }
        sample.value()->observe(value);
        return make_ok();
    }

    // Unlabeled lookups, convenient for tests and for the simple counters that
    // are not on the request path.
    std::uint64_t counter(std::string_view name) const {
        const Series* sample = find_unlabeled(name);
        return sample == nullptr ? 0 : sample->counter();
    }

    double gauge(std::string_view name) const {
        const Series* sample = find_unlabeled(name);
        return sample == nullptr ? 0.0 : sample->gauge();
    }

    // Number of series, not families: every label combination counts.
    std::size_t size() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return series_.size();
    }

    // Every series, copied, in the map's order: one family's series stay adjacent because the
    // key sorts that way. Taken under the lock and released before the caller formats
    // anything, which is the contract the two encoders are written against.
    std::vector<Sample> snapshot() const {
        std::lock_guard<std::mutex> lock(mutex_);
        std::vector<Sample> samples;
        samples.reserve(series_.size());
        for (const auto& entry : series_) {
            const Series& stored = *entry.second;
            Sample sample;
            sample.name = stored.name_;
            sample.help = stored.help_;
            sample.type = stored.type_;
            sample.labels = stored.labels_;
            sample.counter = stored.counter();
            sample.gauge = stored.gauge();
            sample.count = stored.count();
            sample.sum_nanoseconds = stored.sum_nanoseconds();
            for (std::size_t index = 0; index < sample.buckets.size(); ++index) {
                sample.buckets[index] = stored.bucket(index);
            }
            samples.push_back(std::move(sample));
        }
        return samples;
    }

    // Prometheus text exposition: one family header per name, then one sample
    // (or one bucket/sum/count group for a histogram) per label combination.
    std::string render() const {
        std::lock_guard<std::mutex> lock(mutex_);
        std::string output;
        output.reserve(series_.size() * 96U);
        std::string_view current_family;
        for (const auto& entry : series_) {
            const Series& sample = *entry.second;
            if (sample.name_ != current_family) {
                current_family = sample.name_;
                output += "# HELP ";
                output += sample.name_;
                output += ' ';
                output += sample.help_.empty() ? sample.name_ : sample.help_;
                output += "\n# TYPE ";
                output += sample.name_;
                output += ' ';
                output += type_name(sample.type_);
                output += '\n';
            }
            if (sample.type_ == Type::Histogram) {
                append_histogram(output, sample);
                continue;
            }
            output += sample.name_;
            output += sample.label_text_;
            output += ' ';
            output += sample.type_ == Type::Counter ? std::to_string(sample.counter())
                                                    : format_double(sample.gauge());
            output += '\n';
        }
        return output;
    }

    static bool is_valid_name(std::string_view name) noexcept {
        if (name.empty() || name.size() > METRICS_MAX_NAME_LENGTH) {
            return false;
        }
        const auto first = static_cast<unsigned char>(name[0]);
        if (!((first >= 'a' && first <= 'z') || (first >= 'A' && first <= 'Z') || first == '_')) {
            return false;
        }
        for (const char character : name) {
            const auto value = static_cast<unsigned char>(character);
            if (!((value >= 'a' && value <= 'z') || (value >= 'A' && value <= 'Z') ||
                  (value >= '0' && value <= '9') || value == '_' || value == ':')) {
                return false;
            }
        }
        return true;
    }

private:
    const Series* find_unlabeled(std::string_view name) const {
        const std::string key = make_key(name, {});
        std::lock_guard<std::mutex> lock(mutex_);
        const auto iterator = series_.find(key);
        return iterator == series_.end() ? nullptr : iterator->second.get();
    }

    static const char* type_name(Type type) noexcept {
        switch (type) {
            case Type::Counter:
                return "counter";
            case Type::Gauge:
                return "gauge";
            case Type::Histogram:
                return "histogram";
        }
        return "counter";
    }

    // Prometheus accepts either form, but a bucket bound must survive the round
    // trip exactly; std::to_string() would turn 2.5 us into 3 us.
    static std::string format_double(double value) {
        char buffer[32];
        const int written = std::snprintf(buffer, sizeof(buffer), "%.9g", value);
        if (written <= 0) {
            return std::string();
        }
        return std::string(buffer, static_cast<std::size_t>(written));
    }

    // Nanoseconds rendered as a plain decimal number of seconds, without the
    // trailing zeros that would make two scrapes of the same value differ.
    static std::string format_seconds(std::uint64_t nanoseconds) {
        char buffer[32];
        const int written =
            std::snprintf(buffer, sizeof(buffer), "%llu.%09llu",
                          static_cast<unsigned long long>(nanoseconds / 1000000000ULL),
                          static_cast<unsigned long long>(nanoseconds % 1000000000ULL));
        if (written <= 0) {
            return std::string("0");
        }
        std::string text(buffer, static_cast<std::size_t>(written));
        while (text.size() > 1 && text.back() == '0') {
            text.pop_back();
        }
        if (!text.empty() && text.back() == '.') {
            text.pop_back();
        }
        return text;
    }

    static bool is_valid_label_name(std::string_view name) noexcept {
        if (name.empty() || name.size() > METRICS_MAX_NAME_LENGTH) {
            return false;
        }
        const auto first = static_cast<unsigned char>(name[0]);
        if (!((first >= 'a' && first <= 'z') || (first >= 'A' && first <= 'Z') || first == '_')) {
            return false;
        }
        for (const char character : name) {
            const auto value = static_cast<unsigned char>(character);
            if (!((value >= 'a' && value <= 'z') || (value >= 'A' && value <= 'Z') ||
                  (value >= '0' && value <= '9') || value == '_')) {
                return false;
            }
        }
        return true;
    }

    static std::string escape_label_value(std::string_view value) {
        std::string escaped;
        escaped.reserve(value.size());
        for (const char character : value) {
            switch (character) {
                case '\\':
                    escaped += "\\\\";
                    break;
                case '"':
                    escaped += "\\\"";
                    break;
                case '\n':
                    escaped += "\\n";
                    break;
                default:
                    escaped += character;
                    break;
            }
        }
        return escaped;
    }

    // Sorts labels by name so the same logical series always maps to one key,
    // and renders the canonical `{a="b",c="d"}` text (empty when there are none).
    static bool normalize_labels(Labels labels, std::vector<LabelPair>& sorted,
                                 std::string& label_text) {
        if (labels.size() > METRICS_MAX_LABEL_COUNT) {
            return false;
        }
        sorted.reserve(labels.size());
        for (const Label& label : labels) {
            if (!is_valid_label_name(label.name)) {
                return false;
            }
            sorted.emplace_back(std::string(label.name), std::string(label.value));
        }
        std::sort(sorted.begin(), sorted.end(),
                  [](const LabelPair& lhs, const LabelPair& rhs) { return lhs.first < rhs.first; });
        for (std::size_t index = 1; index < sorted.size(); ++index) {
            if (sorted[index].first == sorted[index - 1].first) {
                return false;
            }
        }
        label_text = render_label_text(sorted);
        return true;
    }

    // The key starts with the family name followed by a separator that sorts
    // below every character a name may contain, so one family's series stay
    // adjacent in the map and render() can emit a single header per family.
    static std::string make_key(std::string_view name, const std::vector<LabelPair>& sorted) {
        std::string key(name);
        key.push_back('\x01');
        for (const auto& [label_name, label_value] : sorted) {
            key += label_name;
            key.push_back('\x02');
            // Length prefixed so a value containing a separator cannot collide
            // with a different label set.
            key += std::to_string(label_value.size());
            key.push_back('\x02');
            key += label_value;
            key.push_back('\x03');
        }
        return key;
    }

    static std::string render_label_text(const std::vector<LabelPair>& sorted) {
        if (sorted.empty()) {
            return std::string();
        }
        std::string text = "{";
        for (std::size_t index = 0; index < sorted.size(); ++index) {
            if (index != 0) {
                text += ',';
            }
            text += sorted[index].first;
            text += "=\"";
            text += escape_label_value(sorted[index].second);
            text += '"';
        }
        text += '}';
        return text;
    }

    static std::string with_le(const std::string& label_text, const std::string& bound) {
        if (label_text.empty()) {
            return "{le=\"" + bound + "\"}";
        }
        std::string text = label_text;
        text.pop_back();  // drop the closing brace
        text += ",le=\"";
        text += bound;
        text += "\"}";
        return text;
    }

    static void append_histogram(std::string& output, const Series& sample) {
        std::uint64_t cumulative = 0;
        for (std::size_t index = 0; index < kDefaultHistogramBounds.size(); ++index) {
            cumulative += sample.bucket(index);
            output += sample.name_;
            output += "_bucket";
            output += with_le(sample.label_text_, format_double(kDefaultHistogramBounds[index]));
            output += ' ';
            output += std::to_string(cumulative);
            output += '\n';
        }
        cumulative += sample.bucket(kDefaultHistogramBounds.size());
        output += sample.name_;
        output += "_bucket";
        output += with_le(sample.label_text_, "+Inf");
        output += ' ';
        output += std::to_string(cumulative);
        output += '\n';
        output += sample.name_;
        output += "_sum";
        output += sample.label_text_;
        output += ' ';
        output += format_seconds(sample.sum_nanoseconds());
        output += '\n';
        output += sample.name_;
        output += "_count";
        output += sample.label_text_;
        output += ' ';
        output += std::to_string(sample.count());
        output += '\n';
    }

    mutable std::mutex mutex_;
    std::map<std::string, std::unique_ptr<Series>> series_;
};

}  // namespace tinyrpc::metrics

#endif  // TINYRPC_METRICS_REGISTRY_HPP
