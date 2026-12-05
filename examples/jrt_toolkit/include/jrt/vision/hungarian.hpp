// =============================================================================
// jrt/vision/hungarian.hpp   optimal min-cost assignment (Kuhn-Munkres)
// =============================================================================
// O(n^3) Hungarian algorithm (potentials + augmenting paths). Greedy
// association (each track grabs the best detection in order) is the classic
// cause of ID switches when objects cross; this finds the globally optimal
// one-to-one assignment. Per-frame sizes here are tens at most, where the cubic
// solver costs microseconds; lapjv-style solvers only pay off at ~1000+.
//
// cost is row-major rows x cols, finite. Returns assign[row] = col, or -1 when
// the row is unassigned (rows > cols). Non-square inputs are padded with a
// bounded constant strictly above the real maximum: an unbounded "infinity"
// pad makes the strict comparisons tie and walk off the array. Every perfect
// matching on the padded square uses the same number of pad cells, so the pad
// adds a constant and does not change which real assignment is optimal.
// =============================================================================
#pragma once
#include <vector>

namespace jrt::vision {

inline std::vector<int> hungarian(const std::vector<float>& cost, int rows, int cols) {
    if (rows <= 0 || cols <= 0) return std::vector<int>(rows < 0 ? 0 : size_t(rows), -1);
    const int n = rows > cols ? rows : cols;
    double maxc = 0.0;
    for (float x : cost)
        if (double(x) > maxc) maxc = double(x);
    const double PAD = maxc + 1.0;
    const double INF = PAD * (2.0 * n + 4.0) + 1.0;
    std::vector<std::vector<double>> a(size_t(n) + 1, std::vector<double>(size_t(n) + 1, 0.0));
    for (int i = 1; i <= n; ++i)
        for (int j = 1; j <= n; ++j)
            a[size_t(i)][size_t(j)] =
                (i <= rows && j <= cols) ? double(cost[size_t(i - 1) * size_t(cols) + size_t(j - 1)]) : PAD;

    std::vector<double> u(size_t(n) + 1, 0.0), v(size_t(n) + 1, 0.0);
    std::vector<int> p(size_t(n) + 1, 0), way(size_t(n) + 1, 0);
    for (int i = 1; i <= n; ++i) {
        p[0] = i;
        int j0 = 0;
        std::vector<double> minv(size_t(n) + 1, INF);
        std::vector<char> used(size_t(n) + 1, 0);
        do {
            used[size_t(j0)] = 1;
            const int i0 = p[size_t(j0)];
            double delta = INF;
            int j1 = -1;
            for (int j = 1; j <= n; ++j)
                if (!used[size_t(j)]) {
                    const double cur = a[size_t(i0)][size_t(j)] - u[size_t(i0)] - v[size_t(j)];
                    if (cur < minv[size_t(j)]) {
                        minv[size_t(j)] = cur;
                        way[size_t(j)] = j0;
                    }
                    if (minv[size_t(j)] < delta) {
                        delta = minv[size_t(j)];
                        j1 = j;
                    }
                }
            for (int j = 0; j <= n; ++j) {
                if (used[size_t(j)]) {
                    u[size_t(p[size_t(j)])] += delta;
                    v[size_t(j)] -= delta;
                } else {
                    minv[size_t(j)] -= delta;
                }
            }
            j0 = j1;
        } while (p[size_t(j0)] != 0);
        do {
            const int j1 = way[size_t(j0)];
            p[size_t(j0)] = p[size_t(j1)];
            j0 = j1;
        } while (j0);
    }
    std::vector<int> assign(size_t(rows), -1);
    for (int j = 1; j <= n; ++j) {
        const int i = p[size_t(j)];
        if (i >= 1 && i <= rows && j <= cols) assign[size_t(i - 1)] = j - 1;
    }
    return assign;
}

}  // namespace jrt::vision
