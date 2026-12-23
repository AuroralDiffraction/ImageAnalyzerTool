#include "core/NoiseModel.h"

#include <cmath>
#include <limits>
#include <vector>

namespace iat {

namespace {

struct Bin {
    double mean = 0.0;
    double variance = 0.0;
    double count = 0.0;
};

// Weighted least-squares line through the bins. The spread of a variance
// estimate grows with the variance, so the weights are count / variance².
NoiseModel fitLine(std::vector<Bin> bins, bool rejectOutliers)
{
    NoiseModel m;
    bins.erase(std::remove_if(bins.begin(), bins.end(),
                              [](const Bin& b) { return !(b.count > 0.0) || !std::isfinite(b.variance); }),
               bins.end());
    // Bins without any variation (clipped values, coarse steps) say nothing
    // as long as others have some.
    std::vector<Bin> used;
    for (const Bin& b : bins)
        if (b.variance > 0.0)
            used.push_back(b);
    if (bins.empty())
        return m;
    m.valid = true;
    if (used.empty())
        return m;  // no noise at all
    m.floor = used.front().variance;
    for (const Bin& b : used)
        m.floor = std::min(m.floor, b.variance);
    m.floor *= 0.25;  // the darkest group is not quite the darkest level

    const auto fit = [&m](const std::vector<Bin>& b) {
        m.offset = m.slope = 0.0;
        for (int round = 0; round < 4; ++round) {
            double sw = 0.0, sx = 0.0, sy = 0.0, sxx = 0.0, sxy = 0.0;
            for (const Bin& i : b) {
                const double v = round == 0 ? i.variance : m.variance(i.mean);
                const double w = i.count / (v * v);
                sw += w;
                sx += w * i.mean;
                sy += w * i.variance;
            }
            const double mx = sx / sw, my = sy / sw;
            for (const Bin& i : b) {
                const double v = round == 0 ? i.variance : m.variance(i.mean);
                const double w = i.count / (v * v);
                sxx += w * (i.mean - mx) * (i.mean - mx);
                sxy += w * (i.mean - mx) * (i.variance - my);
            }
            m.slope = b.size() >= 3 && sxx > 0.0 ? std::max(0.0, sxy / sxx) : 0.0;
            m.offset = my - m.slope * mx;
        }
    };
    fit(used);
    if (rejectOutliers && used.size() >= 6) {
        // Texture only ever adds: drop the groups far above the line.
        std::vector<Bin> kept;
        for (const Bin& b : used)
            if (b.variance <= 2.0 * m.variance(b.mean))
                kept.push_back(b);
        if (kept.size() * 3 >= used.size() * 2 && kept.size() < used.size())
            fit(kept);
    }
    return m;
}

struct Sample {
    double value;
    double noise;
};

} // namespace

NoiseModel measureNoise(const ImageStack& stack)
{
    const int frames = stack.frameCount();
    if (frames < 2)
        return {};
    const qsizetype plane = qsizetype(stack.rows()) * stack.cols();
    std::vector<double> mean(std::size_t(plane), 0.0), m2(std::size_t(plane), 0.0);
    std::vector<double> top(std::size_t(plane), -std::numeric_limits<double>::infinity());
    double largest = -std::numeric_limits<double>::infinity();
    dispatchElementType(stack.elementType(), [&](auto tag) {
        using T = decltype(tag);
        for (int z = 0; z < frames; ++z) {
            const char* p = stack.rawData().constData() + qsizetype(sizeof(T)) * plane * z;
            for (qsizetype i = 0; i < plane; ++i) {
                const std::size_t k = std::size_t(i);
                const double v = static_cast<double>(loadAs<T>(p + sizeof(T) * i));
                const double d = v - mean[k];  // Welford
                mean[k] += d / (z + 1);
                m2[k] += d * (v - mean[k]);
                top[k] = std::max(top[k], v);
            }
        }
    });
    for (double t : top)
        if (std::isfinite(t))
            largest = std::max(largest, t);

    std::vector<Sample> s;
    s.reserve(std::size_t(plane));
    for (std::size_t i = 0; i < mean.size(); ++i)
        if (std::isfinite(m2[i]) && top[i] < largest)
            s.push_back({mean[i], m2[i] / (frames - 1)});
    if (s.empty()) {
        NoiseModel none;
        none.valid = true;  // every pixel has the same, constant value
        none.frames = frames;
        return none;
    }
    std::sort(s.begin(), s.end(), [](const Sample& a, const Sample& b) { return a.value < b.value; });
    const std::size_t groups = std::clamp<std::size_t>(s.size() / 200, 1, 64);
    std::vector<Bin> bins;
    for (std::size_t g = 0; g < groups; ++g) {
        const auto begin = s.begin() + std::ptrdiff_t(s.size() * g / groups);
        const auto end = s.begin() + std::ptrdiff_t(s.size() * (g + 1) / groups);
        std::vector<Sample> part(begin, end);
        const std::size_t keep = part.size() - part.size() / 100;
        std::nth_element(part.begin(), part.begin() + std::ptrdiff_t(keep - 1), part.end(),
                         [](const Sample& a, const Sample& b) { return a.noise < b.noise; });
        Bin b;
        for (std::size_t i = 0; i < keep; ++i) {
            b.mean += part[i].value;
            b.variance += part[i].noise;
        }
        b.count = double(keep);
        b.mean /= b.count;
        b.variance /= b.count;
        bins.push_back(b);
    }
    NoiseModel m = fitLine(bins, false);
    m.frames = frames;
    return m;
}

NoiseModel estimateNoiseModel(const Image2D& image)
{
    const int w = image.width(), h = image.height();
    if (w < 3 || h < 3)
        return {};
    const int step = std::max(1, int(std::sqrt(double(image.pixelCount()) / 250000.0)));
    std::vector<Sample> s;
    const double* d = image.constData();
    for (int y = 1; y < h - 1; y += step) {
        const double* r0 = d + qsizetype(y - 1) * w;
        const double* r1 = r0 + w;
        const double* r2 = r1 + w;
        for (int x = 1; x < w - 1; x += step) {
            const double corners = r0[x - 1] + r0[x + 1] + r2[x - 1] + r2[x + 1];
            const double sides = r0[x] + r2[x] + r1[x - 1] + r1[x + 1];
            const double l = corners - 2.0 * sides + 4.0 * r1[x];  // standard deviation 6 σ
            if (std::isfinite(l))
                s.push_back({(corners + sides + r1[x]) / 9.0, std::abs(l)});
        }
    }
    if (s.empty())
        return {};
    std::sort(s.begin(), s.end(), [](const Sample& a, const Sample& b) { return a.value < b.value; });
    const std::size_t groups = std::clamp<std::size_t>(s.size() / 200, 1, 16);
    std::vector<Bin> bins;
    for (std::size_t g = 0; g < groups; ++g) {
        const std::size_t begin = s.size() * g / groups, end = s.size() * (g + 1) / groups;
        std::vector<double> v;
        Bin b;
        for (std::size_t i = begin; i < end; ++i) {
            b.mean += s[i].value;
            v.push_back(s[i].noise);
        }
        b.count = double(end - begin);
        b.mean /= b.count;
        std::nth_element(v.begin(), v.begin() + std::ptrdiff_t(v.size() / 2), v.end());
        const double sigma = v[v.size() / 2] / (0.6745 * 6.0);
        b.variance = sigma * sigma;
        bins.push_back(b);
    }
    return fitLine(bins, true);
}

} // namespace iat
