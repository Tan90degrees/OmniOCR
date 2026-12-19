#include "omniocr/tensor.hpp"
#include <algorithm>
#include <cmath>
#include <numeric>
#include <stdexcept>

namespace omniocr {
namespace {
constexpr int side = 800;
constexpr const char* labels[] = {
    "abstract", "algorithm", "aside_text", "chart", "content", "display_formula", "doc_title",
    "figure_title", "footer", "footer_image", "footnote", "formula_number", "header", "header_image",
    "image", "inline_formula", "number", "paragraph_title", "reference", "reference_content",
    "seal", "table", "text", "vertical_text", "vision_footnote"
};

struct Kernel { int pos[4]; double weight[4]; };
std::vector<Kernel> cubic(int length) {
    std::vector<Kernel> axis(side);
    for (int i = 0; i < side; ++i) {
        const double src = (i + .5) * length / side - .5;
        for (int j = 0; j < 4; ++j) {
            const int pixel = int(std::floor(src)) + j - 1;
            const double d = std::abs(pixel - src);
            axis[i].pos[j] = std::clamp(pixel, 0, length - 1);
            axis[i].weight[j] = d <= 1 ? (1.25*d - 2.25)*d*d + 1 : -.75*(d-1)*(d-2)*(d-2);
        }
    }
    return axis;
}

using Matrix = std::vector<std::vector<double>>;

// Break one cycle at its weakest successor edge. Nodes are sorted by query ID.
bool break_cycle(Matrix& edges) {
    const int n = int(edges.size());
    std::vector<int> state(n), parent(n);
    auto visit = [&](auto&& self, int i) -> bool {
        state[i] = 1;
        for (int j = 0; j < n; ++j) {
            if (edges[i][j] <= 0) continue;
            if (!state[j]) {
                parent[j] = i;
                if (self(self, j)) return true;
            } else if (state[j] == 1) {
                double* weakest = &edges[i][j];
                for (int k = i; k != j; k = parent[k])
                    if (edges[parent[k]][k] <= *weakest) weakest = &edges[parent[k]][k];
                *weakest = 0;
                return true;
            }
        }
        state[i] = 2;
        return false;
    };
    for (int i = 0; i < n; ++i) if (!state[i] && visit(visit, i)) return true;
    return false;
}

std::vector<int> reading_order(const std::vector<int>& ids, int q, const float* rel, const float* next) {
    const int n = int(ids.size());
    Matrix edges(n, std::vector<double>(n)), votes = edges;
    std::vector<double> rank(n);
    for (int i = 0; i < n; ++i) for (int j = 0; j < n; ++j) if (i != j) {
        const int k = ids[i]*q + ids[j];
        edges[i][j] = next[k];
        const double x = rel[k], a = std::exp(-std::abs(x));
        votes[i][j] = (x >= 0 ? 1 : a) / (1 + a);
        rank[j] += votes[i][j];
    }
    while (break_cycle(edges)) {}
    std::vector<std::vector<int>> groups;
    std::vector<int> degree(n), order(q);
    std::vector<bool> seen(n);
    for (int i = 0; i < n; ++i) {
        if (seen[i]) continue;
        groups.push_back({i});
        auto& group = groups.back();
        seen[i] = true;
        for (size_t k = 0; k < group.size(); ++k) for (int j = 0; j < n; ++j) {
            int u = group[k];
            if (edges[u][j] > 0) ++degree[j];
            if (!seen[j] && (edges[u][j] > 0 || edges[j][u] > 0)) {
                group.push_back(j);
                seen[j] = true;
            }
        }
        std::sort(group.begin(), group.end());
    }
    auto mean = [&](const auto& group) {
        double sum = 0;
        for (auto i : group) sum += rank[i];
        return sum / group.size();
    };
    std::stable_sort(groups.begin(), groups.end(), [&](const auto& a, const auto& b) { return mean(a) < mean(b); });
    int pos = 0;
    for (const auto& group : groups) {
        for (size_t k = 0; k < group.size(); ++k) {
            int best = -1;
            double highest = -1;
            for (int i : group) if (!degree[i]) {
                double score = 0;
                for (int j : group) if (!degree[j]) score += votes[i][j];
                if (score > highest) { best = i; highest = score; }
            }
            order[ids[best]] = pos++;
            degree[best] = -1;
            for (int j : group) if (edges[best][j] > 0) --degree[j];
        }
    }
    return order;
}

using Point = std::array<double, 2>;
using Polygon = std::vector<Point>;
double cross(Point a, Point b, Point p) {
    return (b[0]-a[0])*(p[1]-a[1]) - (b[1]-a[1])*(p[0]-a[0]);
}
double area(const Polygon& poly) {
    double sum = 0;
    for (size_t i = 2; i < poly.size(); ++i) sum += cross(poly[0], poly[i-1], poly[i]);
    return sum / 2;
}

// Clip a convex polygon against the four half-planes of another detection.
double intersection(Polygon poly, const Polygon& clip) {
    const int sign = area(clip) > 0 ? 1 : -1;
    for (size_t i = 0; i < 4 && !poly.empty(); ++i) {
        auto distance = [&](Point p) { return sign * cross(clip[i], clip[(i+1)%4], p); };
        Polygon result;
        auto a = poly.back();
        for (auto b : poly) {
            double da = distance(a), db = distance(b);
            if ((da < 0) != (db < 0)) {
                double t = da / (da-db);
                result.push_back({a[0]+t*(b[0]-a[0]), a[1]+t*(b[1]-a[1])});
            }
            if (db >= 0) result.push_back(b);
            a = b;
        }
        poly.swap(result);
    }
    return std::abs(area(poly));
}

struct Detection {
    int cls, query;
    float score;
    Polygon polygon;
    double size;
};
int index_of(float value, int limit) {
    if (!(value >= 0 && value < limit && std::floor(value) == value))
        throw std::runtime_error("invalid V4 count, label or query index");
    return int(value);
}
Json decode_page(const Image& image, const float* rows, int count, const float* queries,
                 const float* rel, const float* next, int q, const Json& decoder) {
    const double w = image.width, h = image.height;
    const float threshold = decoder.value("score_threshold", .5f);
    std::vector<int> ids;
    std::vector<Detection> candidates;
    for (int i = 0; i < count; ++i) {
        const float* row = rows + i*10;
        if (row[0] == -1 || row[1] <= threshold) continue;
        if (row[1] > 1) throw std::runtime_error("invalid V4 score");
        Polygon points;
        for (int j = 2; j < 10; j += 2)
            points.push_back({std::clamp(double(row[j]), 0., w), std::clamp(double(row[j+1]), 0., h)});
        const double size = std::abs(area(points));
        if (size < 1e-6) continue;
        ids.push_back(index_of(queries[i], q));
        candidates.push_back({index_of(row[0], std::size(labels)), ids.back(), row[1], std::move(points), size});
    }
    std::sort(ids.begin(), ids.end());
    ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
    auto order = reading_order(ids, q, rel, next);
    if (decoder.value("layout_nms", true)) {
        std::stable_sort(candidates.begin(), candidates.end(), [](auto& a, auto& b) { return a.score > b.score; });
        std::vector<Detection> kept;
        for (auto& a : candidates) {
            auto overlaps = [&](const Detection& b) {
                double common = intersection(a.polygon, b.polygon);
                return common > (a.cls == b.cls ? .60 : .98) * (a.size+b.size-common);
            };
            if (std::none_of(kept.begin(), kept.end(), overlaps)) kept.push_back(std::move(a));
        }
        candidates.swap(kept);
    }
    auto full_page = [&](const Detection& d) { return d.cls == 14 && d.size > w*h*(w > h ? .82 : .93); };
    if (!std::all_of(candidates.begin(), candidates.end(), full_page))
        candidates.erase(std::remove_if(candidates.begin(), candidates.end(), full_page), candidates.end());
    Json boxes = Json::array();
    for (auto& d : candidates)
        boxes.push_back({{"label", labels[d.cls]}, {"score", d.score}, {"order", order[d.query]},
                         {"polygon_points", std::move(d.polygon)}});
    return {{"boxes", std::move(boxes)}};
}
} // namespace

Image resize_v4(const Image& image) {
    if (image.width <= 0 || image.height <= 0 || image.rgb.size() != size_t(image.width)*image.height*3)
        throw std::runtime_error("invalid V4 image");
    Image result{side, side, std::vector<uint8_t>(side*side*3)};
    auto xs = cubic(image.width), ys = cubic(image.height);
    auto dst = result.rgb.begin();
    for (const auto& y : ys) for (const auto& x : xs) {
        double rgb[3]{};
        for (int i = 0; i < 4; ++i) for (int j = 0; j < 4; ++j) {
            const auto* src = &image.rgb[(size_t(y.pos[i])*image.width+x.pos[j])*3];
            const double weight = y.weight[i]*x.weight[j];
            for (int c = 0; c < 3; ++c) rgb[c] += weight*src[c];
        }
        for (double v : rgb) *dst++ = uint8_t(std::clamp(std::round(v), 0., 255.));
    }
    return result;
}

std::vector<Json> decode_v4(const std::vector<Tensor>& outputs, const std::vector<Model::BatchInput>& inputs,
                            size_t batch, const Json& decoder) {
    const auto indices = decoder.value("output_indices", std::vector<size_t>{0,1,2,3,4});
    if (indices.size() != 5) throw std::runtime_error("V4 needs five output indices");
    auto get = [&](size_t i) -> const Tensor& {
        if (indices[i] >= outputs.size()) throw std::runtime_error("missing V4 output");
        const auto& t = outputs[indices[i]];
        for (float x : t.data) if (!std::isfinite(x)) throw std::runtime_error("non-finite V4 output");
        return t;
    };
    const auto& det = get(0);
    const auto& counts = get(1);
    const auto& qi = get(2);
    const auto& rel = get(3);
    const auto& next = get(4);
    const int64_t b = int64_t(batch);
    using Shape = std::vector<int64_t>;
    if (rel.shape.size() != 3 || rel.shape[1] < 1 || rel.shape[1] > 300 ||
        qi.shape.size() != 2 || qi.shape[1] < 1 || qi.shape[1] > 300)
        throw std::runtime_error("invalid V4 query dimensions");
    const int q = int(rel.shape[1]), capacity = int(qi.shape[1]);
    if (counts.shape != Shape{b} || counts.data.size() != batch ||
        qi.shape[0] != b || qi.data.size() != batch*capacity ||
        rel.shape != Shape{b,q,q} || next.shape != rel.shape ||
        rel.data.size() != batch*q*q || next.data.size() != rel.data.size())
        throw std::runtime_error("invalid V4 count, query or reading order tensors");
    size_t total = 0;
    for (float n : counts.data) total += index_of(n, capacity+1);
    if (det.shape != Shape{int64_t(total),10} || det.data.size() != total*10)
        throw std::runtime_error("V4 expects [sum(bbox_num),10] quadrilaterals");
    std::vector<Json> pages;
    size_t offset = 0;
    for (size_t i = 0; i < inputs.size(); ++i) {
        int n = int(counts.data[i]);
        pages.push_back(decode_page(*inputs[i].image, det.data.data()+offset, n, qi.data.data()+i*capacity,
                                    rel.data.data()+i*q*q, next.data.data()+i*q*q, q, decoder));
        offset += n*10;
    }
    return pages;
}
} // namespace omniocr
