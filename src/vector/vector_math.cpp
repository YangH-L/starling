#include "starling/vector/vector_math.hpp"

#include <cmath>
#include <cstring>

namespace starling::vector {

double cosine(const std::vector<float>& a, const std::vector<float>& b) {
    if (a.size() != b.size() || a.empty()) return 0.0;
    double dot = 0, na = 0, nb = 0;
    for (size_t i = 0; i < a.size(); ++i) {
        dot += double(a[i]) * b[i];
        na  += double(a[i]) * a[i];
        nb  += double(b[i]) * b[i];
    }
    if (na == 0 || nb == 0) return 0.0;
    return dot / (std::sqrt(na) * std::sqrt(nb));
}

std::vector<double> normalized_doubles(const std::vector<float>& vector) {
    double norm=0;
    for (float element : vector) {
        if (!std::isfinite(element)) {
            return {};
        }
        norm += double(element) * element;
    }
    const double scale=norm==0?0:1/std::sqrt(norm);
    std::vector<double> out;
    out.reserve(vector.size());
    for (float element : vector) {
        out.push_back(double(element) * scale);
    }
    return out;
}
double NormalizedVectorCache::score(const std::vector<double>& query,const std::string& blob) {
    if (query.empty() || blob.size() != query.size() * sizeof(float)) {
        return 0;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    auto cached = normalized_.find(blob);
    if (cached == normalized_.end()) {
        const std::size_t cost=blob.size()+query.size()*sizeof(double)+128;
        constexpr std::size_t cap = std::size_t{128} * 1024U * 1024U;
        if(bytes_>cap || cost>cap-bytes_) {normalized_.clear();bytes_=0;}
        if(cost>cap) {
            const auto vector=normalized_doubles(from_blob(blob));double dot=0;
            if (vector.size() != query.size()) {
                return 0;
            }
            for (std::size_t i = 0; i < query.size(); ++i) {
                dot += query[i] * vector[i];
            }
            return dot;
        }
        cached = normalized_.emplace(blob, normalized_doubles(from_blob(blob))).first;
        bytes_+=cost;
    }
    if (cached->second.size() != query.size()) {
        return 0;
    }
    double dot=0;
    for (std::size_t i = 0; i < query.size(); ++i) {
        dot += query[i] * cached->second[i];
    }
    return dot;
}

std::string to_blob(const std::vector<float>& v) {
    std::string out;
    out.resize(v.size() * sizeof(float));
    std::memcpy(out.data(), v.data(), out.size());  // little-endian host (x86/arm64)
    return out;
}

std::vector<float> from_blob(const std::string& blob) {
    std::vector<float> v(blob.size() / sizeof(float));
    std::memcpy(v.data(), blob.data(), v.size() * sizeof(float));
    return v;
}

std::vector<float> normalize(const std::vector<float>& v) {
    double n = 0;
    for (float x : v) n += double(x) * x;
    if (n == 0) return v;
    const double inv = 1.0 / std::sqrt(n);
    std::vector<float> out(v.size());
    for (size_t i = 0; i < v.size(); ++i) out[i] = float(v[i] * inv);
    return out;
}

}  // namespace starling::vector
