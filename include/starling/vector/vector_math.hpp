#pragma once
#include <cstdint>
#include <string>
#include <vector>
#include <unordered_map>
#include <mutex>

namespace starling::vector {

// cosine ∈ [-1,1]; 任一零向量或尺寸不一致返回 0。
double cosine(const std::vector<float>& a, const std::vector<float>& b);

// Double precision normalization preserves the legacy cosine score to rounding error.
std::vector<double> normalized_doubles(const std::vector<float>& vector);
// Content-addressed, bounded, per-index cache: no DB identity or ACL is cached.
// Every search still applies its authorization predicates before looking up a vector.
class NormalizedVectorCache {
public:
    double score(const std::vector<double>& query, const std::string& blob);
private:
    std::unordered_map<std::string,std::vector<double>> normalized_;
    std::size_t bytes_=0;
    std::mutex mutex_;
};

// float32 little-endian 紧凑序列化 ↔ BLOB（std::string 当字节容器）。
std::string  to_blob(const std::vector<float>& v);
std::vector<float> from_blob(const std::string& blob);

// 归一化（零向量原样返回）。
std::vector<float> normalize(const std::vector<float>& v);

}  // namespace starling::vector
