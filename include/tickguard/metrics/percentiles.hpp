// Exact percentiles over recorded samples (nearest-rank definition).
// Samples are stored, not bucketed, so p99.9 and max are exact for the run.

#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <stdexcept>
#include <vector>

namespace tg::metrics {

struct Summary {
    std::size_t count{0};
    double min{0};
    double p50{0};
    double p90{0};
    double p99{0};
    double p999{0};
    double max{0};
};

// Nearest rank: the smallest sample such that at least q of all samples are <= it.
inline double nearest_rank(const std::vector<double>& sorted, double q) {
    if (sorted.empty()) {
        throw std::invalid_argument("No samples.");
    }
    const auto rank = static_cast<std::size_t>(std::ceil(q * static_cast<double>(sorted.size())));
    return sorted[rank == 0 ? 0 : rank - 1];
}

inline Summary summarize(std::vector<double> samples) {
    std::sort(samples.begin(), samples.end());
    Summary summary;
    summary.count = samples.size();
    summary.min = samples.empty() ? 0.0 : samples.front();
    summary.p50 = nearest_rank(samples, 0.50);
    summary.p90 = nearest_rank(samples, 0.90);
    summary.p99 = nearest_rank(samples, 0.99);
    summary.p999 = nearest_rank(samples, 0.999);
    summary.max = samples.back();
    return summary;
}

inline void print_summary(const char* label, const Summary& s, const char* unit = "ns") {
    std::printf("%-28s n=%zu min=%.0f p50=%.0f p90=%.0f p99=%.0f p99.9=%.0f max=%.0f (%s)\n", label, s.count,
                s.min, s.p50, s.p90, s.p99, s.p999, s.max, unit);
}

}  // namespace tg::metrics
