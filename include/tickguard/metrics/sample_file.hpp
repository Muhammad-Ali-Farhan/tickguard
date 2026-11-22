// Raw latency samples written to text files (one value per line, in ns) so the
// report can draw full distributions instead of a few summary percentiles.

#pragma once

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

namespace tg::metrics {

inline void write_samples(const std::string& path, const std::vector<double>& samples_ns) {
    std::FILE* file = std::fopen(path.c_str(), "w");
    if (file == nullptr) {
        throw std::runtime_error("cannot write " + path + ": " + std::strerror(errno));
    }
    for (const double value : samples_ns) {
        std::fprintf(file, "%.0f\n", value);
    }
    if (std::fclose(file) != 0) {
        throw std::runtime_error("error closing " + path);
    }
}

}  // namespace tg::metrics
