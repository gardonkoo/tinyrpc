#ifndef TINYRPC_METRICS_REGISTRY_HPP
#define TINYRPC_METRICS_REGISTRY_HPP

#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <string_view>

#include "tinyrpc/constants.hpp"
#include "tinyrpc/error_code.hpp"
#include "tinyrpc/expected.hpp"

namespace tinyrpc::metrics {

// Process wide metric registry with a Prometheus text renderer.
//
// Counters are monotonic, gauges can move both ways. Both are keyed by name and
// carry a fixed type string, so /metrics can emit valid # HELP / # TYPE blocks.
// The registry enforces METRICS_MAX_METRIC_COUNT and syntax checks names to
// keep user supplied labels out of the exposition format.
class Registry {
public:
    enum class Type { Counter, Gauge };

    Expected<void> add_counter(std::string_view name, std::string_view help,
                               std::uint64_t delta = 1) {
        if (delta == 0) {
            return make_ok();
        }
        std::lock_guard<std::mutex> lock(mutex_);
        Metric* metric = find_or_create(name, help, Type::Counter);
        if (metric == nullptr) {
            return ErrorCode::LIMIT_EXCEEDED;
        }
        metric->counter += delta;
        return make_ok();
    }

    Expected<void> set_gauge(std::string_view name, std::string_view help, double value) {
        std::lock_guard<std::mutex> lock(mutex_);
        Metric* metric = find_or_create(name, help, Type::Gauge);
        if (metric == nullptr) {
            return ErrorCode::LIMIT_EXCEEDED;
        }
        metric->gauge = value;
        return make_ok();
    }

    std::uint64_t counter(std::string_view name) const {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto iterator = metrics_.find(std::string(name));
        return iterator == metrics_.end() ? 0 : iterator->second.counter;
    }

    double gauge(std::string_view name) const {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto iterator = metrics_.find(std::string(name));
        return iterator == metrics_.end() ? 0.0 : iterator->second.gauge;
    }

    std::size_t size() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return metrics_.size();
    }

    // Prometheus text exposition, one family per registered metric.
    std::string render() const {
        std::lock_guard<std::mutex> lock(mutex_);
        std::string output;
        output.reserve(metrics_.size() * 96);
        for (const auto& entry : metrics_) {
            const Metric& metric = entry.second;
            output += "# HELP ";
            output += entry.first;
            output += ' ';
            output += metric.help.empty() ? entry.first : metric.help;
            output += "\n# TYPE ";
            output += entry.first;
            output += metric.type == Type::Counter ? " counter\n" : " gauge\n";
            output += entry.first;
            output += ' ';
            output += format_value(metric);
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
            const bool allowed = (value >= 'a' && value <= 'z') || (value >= 'A' && value <= 'Z') ||
                                 (value >= '0' && value <= '9') || value == '_' || value == ':';
            if (!allowed) {
                return false;
            }
        }
        return true;
    }

private:
    struct Metric {
        Type type = Type::Counter;
        std::string help;
        std::uint64_t counter = 0;
        double gauge = 0.0;
    };

    static std::string format_value(const Metric& metric) {
        if (metric.type == Type::Counter) {
            return std::to_string(metric.counter);
        }
        std::string text = std::to_string(metric.gauge);
        return text;
    }

    Metric* find_or_create(std::string_view name, std::string_view help, Type type) {
        if (!is_valid_name(name)) {
            return nullptr;
        }
        const auto iterator = metrics_.find(std::string(name));
        if (iterator != metrics_.end()) {
            return &iterator->second;
        }
        if (metrics_.size() >= METRICS_MAX_METRIC_COUNT) {
            return nullptr;
        }
        Metric metric;
        metric.type = type;
        metric.help.assign(help.substr(0, METRICS_MAX_HELP_LENGTH));
        return &metrics_.emplace(std::string(name), std::move(metric)).first->second;
    }

    mutable std::mutex mutex_;
    std::map<std::string, Metric> metrics_;
};

}  // namespace tinyrpc::metrics

#endif  // TINYRPC_METRICS_REGISTRY_HPP
