#include "starling/vector/pattern_separator.hpp"

#include "starling/vector/vector_math.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>

namespace starling::vector {

SeparationResult separate(
    const std::vector<float>& e,
    const std::vector<std::pair<std::string, std::vector<float>>>& neighbors,
    double theta_sep, double strength)
{
    SeparationResult res;
    double max_sim = 0.0;
    for (const auto& [id, nv] : neighbors) {
        max_sim = std::max(max_sim, cosine(e, nv));
    }

    if (neighbors.empty() || max_sim <= theta_sep) {
        res.index_vector = normalize(e);
        return res;
    }

    // Modified Gram-Schmidt: build an orthonormal basis of span(neighbors) first so
    // subtracting the projection of `e` never overshoots or flips `offset` antipodal
    // when multiple neighbors are collinear or highly correlated.
    const std::size_t dim = e.size();
    std::vector<std::vector<double>> basis;
    basis.reserve(neighbors.size());
    for (const auto& [id, nv] : neighbors) {
        if (nv.size() != dim) {
            continue;
        }
        std::vector<double> direction(dim);
        for (std::size_t i = 0; i < dim; ++i) {
            direction[i] = static_cast<double>(nv[i]);
        }
        for (const auto& basis_vector : basis) {
            double proj = 0.0;
            for (std::size_t i = 0; i < dim; ++i) {
                proj += direction[i] * basis_vector[i];
            }
            for (std::size_t i = 0; i < dim; ++i) {
                direction[i] -= proj * basis_vector[i];
            }
        }
        double norm_sq = 0.0;
        for (double component : direction) {
            norm_sq += component * component;
        }
        if (norm_sq > 1e-18) {
            const double inv = 1.0 / std::sqrt(norm_sq);
            for (double& component : direction) {
                component *= inv;
            }
            basis.push_back(std::move(direction));
        }
    }

    // Orthogonal residual v_perp = e - P_{span(neighbors)}(e); dot(v_perp, e) = ||v_perp||^2 >= 0.
    std::vector<double> v_perp(dim);
    for (std::size_t i = 0; i < dim; ++i) {
        v_perp[i] = static_cast<double>(e[i]);
    }
    for (const auto& basis_vector : basis) {
        double proj = 0.0;
        for (std::size_t i = 0; i < dim; ++i) {
            proj += v_perp[i] * basis_vector[i];
        }
        for (std::size_t i = 0; i < dim; ++i) {
            v_perp[i] -= proj * basis_vector[i];
        }
    }

    std::vector<float> offset(dim);
    for (std::size_t i = 0; i < dim; ++i) {
        offset[i] = static_cast<float>(static_cast<double>(e[i]) + strength * v_perp[i]);
    }
    res.index_vector = normalize(offset);

    for (const auto& [id, nv] : neighbors) {
        res.overlaps.emplace_back(id, cosine(e, nv));
    }
    return res;
}

}  // namespace starling::vector
