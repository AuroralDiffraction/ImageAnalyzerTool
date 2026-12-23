#include "core/Calibration.h"

#include <QCoreApplication>

#include <algorithm>
#include <cmath>
#include <functional>
#include <limits>
#include <thread>
#include <vector>

namespace iat::calibration {

namespace {

constexpr double kNaN = std::numeric_limits<double>::quiet_NaN();

void parallelRows(int rows, const std::function<void(int, int)>& fn)
{
    const int threads = std::clamp(int(std::thread::hardware_concurrency()), 1, 16);
    if (threads == 1 || rows < 64) {
        fn(0, rows);
        return;
    }
    std::vector<std::thread> pool;
    const int chunk = (rows + threads - 1) / threads;
    for (int y = 0; y < rows; y += chunk)
        pool.emplace_back(fn, y, std::min(rows, y + chunk));
    for (std::thread& t : pool)
        t.join();
}

double medianOf(std::vector<double>& v)
{
    if (v.empty())
        return kNaN;
    const auto mid = v.begin() + std::ptrdiff_t(v.size() / 2);
    std::nth_element(v.begin(), mid, v.end());
    if (v.size() % 2)
        return *mid;
    return 0.5 * (*mid + *std::max_element(v.begin(), mid));
}

// Calls fn(pixel index in image order, values of that pixel in every frame).
void forEachPixel(const ImageStack& stack, const std::function<void(qsizetype, std::vector<double>&)>& fn)
{
    const int rows = stack.rows(), cols = stack.cols(), frames = stack.frameCount();
    const qsizetype plane = qsizetype(rows) * cols;
    dispatchElementType(stack.elementType(), [&](auto tag) {
        using T = decltype(tag);
        const char* raw = stack.rawData().constData();
        // Columns are contiguous in the stack.
        parallelRows(cols, [&](int c0, int c1) {
            std::vector<double> v;
            for (int c = c0; c < c1; ++c)
                for (int r = 0; r < rows; ++r) {
                    v.resize(std::size_t(frames));
                    for (int z = 0; z < frames; ++z)
                        v[std::size_t(z)] =
                            static_cast<double>(loadAs<T>(raw + qsizetype(sizeof(T)) * (plane * z + qsizetype(c) * rows + r)));
                    fn(qsizetype(r) * cols + c, v);
                }
        });
    });
}

// image − median of the 5 × 5 pixels around (without the pixel itself).
Image2D localResidual(const Image2D& image)
{
    const int w = image.width(), h = image.height();
    Image2D out(w, h, kNaN);
    double* o = out.data();
    parallelRows(h, [&](int y0, int y1) {
        std::vector<double> v;
        for (int y = y0; y < y1; ++y)
            for (int x = 0; x < w; ++x) {
                v.clear();
                for (int yy = std::max(0, y - 2); yy <= std::min(h - 1, y + 2); ++yy)
                    for (int xx = std::max(0, x - 2); xx <= std::min(w - 1, x + 2); ++xx)
                        if ((xx != x || yy != y) && std::isfinite(image.at(xx, yy)))
                            v.push_back(image.at(xx, yy));
                if (!v.empty())
                    o[qsizetype(y) * w + x] = image.at(x, y) - medianOf(v);
            }
    });
    return out;
}

void markOutliers(const Image2D& image, double threshold, QVector<uchar>& defects)
{
    const Image2D r = localResidual(image);
    std::vector<double> size;
    for (qsizetype i = 0; i < r.pixelCount(); ++i)
        if (std::isfinite(r.constData()[i]))
            size.push_back(std::abs(r.constData()[i]));
    if (size.empty())
        return;
    double largest = 0.0;
    for (qsizetype i = 0; i < image.pixelCount(); ++i)
        if (std::isfinite(image.constData()[i]))
            largest = std::max(largest, std::abs(image.constData()[i]));
    // Not zero for images with hardly any noise, such as a synthetic dark.
    const double spread = std::max(1.4826 * medianOf(size), 1e-6 * largest);
    uchar* d = defects.data();
    for (qsizetype i = 0; i < r.pixelCount(); ++i)
        if (std::abs(r.constData()[i]) > threshold * spread)
            d[i] = 1;
}

} // namespace

Image2D masterFrame(const ImageStack& stack, MasterMethod method)
{
    if (stack.isNull())
        return {};
    Image2D out(stack.cols(), stack.rows());
    double* o = out.data();
    const bool clip = method == MasterMethod::ClippedMean && stack.frameCount() >= 4;
    if (method == MasterMethod::Median) {
        forEachPixel(stack, [o](qsizetype i, std::vector<double>& v) { o[i] = medianOf(v); });
        return out;
    }
    // The spread of a pixel is uncertain with few frames and can even be 0
    // with whole numbers, so it counts at least as the typical one.
    double typical = 0.0;
    if (clip) {
        Image2D spread(stack.cols(), stack.rows());
        double* s = spread.data();
        forEachPixel(stack, [s](qsizetype i, std::vector<double>& v) {
            double m = 0.0, var = 0.0;
            for (double x : v)
                m += x / double(v.size());
            for (double x : v)
                var += (x - m) * (x - m) / double(v.size() - 1);
            s[i] = std::sqrt(var);
        });
        std::vector<double> all(spread.constData(), spread.constData() + spread.pixelCount());
        all.erase(std::remove_if(all.begin(), all.end(), [](double x) { return !std::isfinite(x); }), all.end());
        typical = all.empty() ? 0.0 : medianOf(all);
    }
    forEachPixel(stack, [o, clip, typical](qsizetype i, std::vector<double>& v) {
        double centre = 0.0, limit = std::numeric_limits<double>::infinity();
        if (clip) {
            std::vector<double> work = v;
            centre = medianOf(work);
            for (std::size_t k = 0; k < v.size(); ++k)
                work[k] = std::abs(v[k] - centre);
            limit = 4.0 * std::max(1.4826 * medianOf(work), typical);
        }
        double sum = 0.0;
        int n = 0;
        for (double x : v)
            if (!clip || std::abs(x - centre) <= limit) {
                sum += x;
                ++n;
            }
        o[i] = n > 0 ? sum / n : kNaN;
    });
    return out;
}

FlatResult flatGain(const Image2D& flat, const Image2D& flatDark)
{
    FlatResult out;
    if (flat.isNull())
        return out;
    if (!flatDark.isNull() && !flatDark.sameSize(flat)) {
        out.error = QCoreApplication::translate("iat::calibration", "The flat frames and their dark frames differ in size.");
        return out;
    }
    const qsizetype n = flat.pixelCount();
    std::vector<double> response(static_cast<std::size_t>(n));
    std::vector<double> finite;
    for (qsizetype i = 0; i < n; ++i) {
        const double v = flat.constData()[i] - (flatDark.isNull() ? 0.0 : flatDark.constData()[i]);
        response[std::size_t(i)] = v;
        if (std::isfinite(v))
            finite.push_back(v);
    }
    const double middle = medianOf(finite);
    if (!(middle > 0.0)) {
        out.error = QCoreApplication::translate("iat::calibration", "The flat frames are not brighter than their dark frames.");
        return out;
    }
    // Mean over the pixels that work: dead and hot ones would shift it.
    double sum = 0.0, count = 0.0;
    for (double v : finite)
        if (v > 0.05 * middle && v < 20.0 * middle) {
            sum += v;
            ++count;
        }
    const double mean = sum / count;
    out.gain = Image2D(flat.width(), flat.height());
    for (qsizetype i = 0; i < n; ++i) {
        const double v = response[std::size_t(i)];
        out.gain.data()[i] = v > 0.05 * mean ? mean / v : kNaN;  // false for NaN too
    }
    return out;
}

QVector<uchar> findDefects(const Image2D& dark, const Image2D& gain, double threshold)
{
    const Image2D& any = dark.isNull() ? gain : dark;
    if (any.isNull() || (!dark.isNull() && !gain.isNull() && !dark.sameSize(gain)))
        return {};
    QVector<uchar> defects(any.pixelCount(), 0);
    if (!dark.isNull())
        markOutliers(dark, threshold, defects);
    if (!gain.isNull()) {
        markOutliers(gain, threshold, defects);
        for (qsizetype i = 0; i < gain.pixelCount(); ++i)
            if (!std::isfinite(gain.constData()[i]))
                defects[i] = 1;
    }
    return defects;
}

void addDefects(QVector<uchar>& defects, const Image2D& map)
{
    if (map.isNull())
        return;
    if (defects.isEmpty())
        defects = QVector<uchar>(map.pixelCount(), 0);
    if (defects.size() != map.pixelCount())
        return;
    for (qsizetype i = 0; i < map.pixelCount(); ++i)
        if (map.constData()[i] != 0.0)  // true for NaN too
            defects[i] = 1;
}

double detectSaturation(const ImageStack& stack)
{
    if (stack.isNull())
        return 0.0;
    double largest = 0.0;
    qint64 count = 0;
    dispatchElementType(stack.elementType(), [&](auto tag) {
        using T = decltype(tag);
        const QByteArray& raw = stack.rawData();
        for (qsizetype i = 0; i < raw.size() / qsizetype(sizeof(T)); ++i) {
            const double v = static_cast<double>(loadAs<T>(raw.constData() + sizeof(T) * i));
            if (std::isfinite(v) && v > largest) {
                largest = v;
                count = 0;
            }
            if (v == largest)
                ++count;
        }
    });
    if (count < 3)
        return 0.0;
    // Full scale is 2^n − 1, or up to 2 % below it on many converters. Data
    // aligned to the upper bits of 16 ends just below 65535.
    for (int bits : {8, 10, 12, 14, 16}) {
        const double full = std::pow(2.0, bits) - 1.0;
        if (largest <= full)
            return largest >= 0.98 * full ? largest : 0.0;
    }
    return 0.0;
}

Image2D maxOverFrames(const ImageStack& stack)
{
    if (stack.isNull())
        return {};
    Image2D out(stack.cols(), stack.rows());
    double* o = out.data();
    forEachPixel(stack, [o](qsizetype i, std::vector<double>& v) { o[i] = *std::max_element(v.begin(), v.end()); });
    return out;
}

Image2D calibrate(const Image2D& light, const Image2D& dark, const Maps& maps, const Image2D& brightest)
{
    const Image2D& top = brightest.isNull() ? light : brightest;
    if (light.isNull() || !light.sameSize(dark) || !light.sameSize(top)
        || (!maps.gain.isNull() && !maps.gain.sameSize(light))
        || (!maps.defects.isEmpty() && maps.defects.size() != light.pixelCount()))
        return {};
    const int w = light.width(), h = light.height();
    Image2D out(w, h);
    double* o = out.data();
    const double* l = light.constData();
    const double* d = dark.constData();
    const double* t = top.constData();
    const double* g = maps.gain.isNull() ? nullptr : maps.gain.constData();
    const uchar* bad = maps.defects.isEmpty() ? nullptr : maps.defects.constData();
    for (qsizetype i = 0; i < light.pixelCount(); ++i) {
        const bool saturated = maps.saturation > 0.0 && (t[i] >= maps.saturation || d[i] >= maps.saturation);
        o[i] = saturated ? kNaN : (l[i] - d[i]) * (g ? g[i] : 1.0);
    }
    if (!bad)
        return out;
    // Defects take the mean of the good pixels around them, the nearer ones
    // counting more. Repaired values are not used to repair others.
    std::vector<std::pair<qsizetype, double>> repaired;
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const qsizetype i = qsizetype(y) * w + x;
            if (!bad[i])
                continue;
            double value = kNaN;
            for (int r = 1; r <= 3 && std::isnan(value); ++r) {
                double sum = 0.0, weight = 0.0;
                for (int yy = std::max(0, y - r); yy <= std::min(h - 1, y + r); ++yy)
                    for (int xx = std::max(0, x - r); xx <= std::min(w - 1, x + r); ++xx) {
                        const qsizetype j = qsizetype(yy) * w + xx;
                        if (bad[j] || !std::isfinite(o[j]))
                            continue;
                        const double k = 1.0 / double((xx - x) * (xx - x) + (yy - y) * (yy - y));
                        sum += k * o[j];
                        weight += k;
                    }
                if (weight > 0.0)
                    value = sum / weight;
            }
            repaired.emplace_back(i, value);
        }
    for (const auto& [i, v] : repaired)
        o[i] = v;
    return out;
}

double calibratedNoise(const ImageStack& light, const Maps& maps)
{
    const qsizetype n = qsizetype(light.rows()) * light.cols();
    if (light.isNull() || (!maps.gain.isNull() && maps.gain.pixelCount() != n)
        || (!maps.defects.isEmpty() && maps.defects.size() != n))
        return kNaN;
    std::vector<double> var(static_cast<std::size_t>(n), kNaN);
    forEachPixel(light, [&](qsizetype i, std::vector<double>& v) {
        if (!maps.defects.isEmpty() && maps.defects.at(i))
            return;
        double m = 0.0, s = 0.0;
        for (double x : v) {
            if (maps.saturation > 0.0 && x >= maps.saturation)
                return;
            m += x / double(v.size());
        }
        for (double x : v)
            s += (x - m) * (x - m) / double(v.size());
        const double g = maps.gain.isNull() ? 1.0 : maps.gain.constData()[i];
        var[std::size_t(i)] = s * g * g;
    });
    double sum = 0.0, count = 0.0;
    for (double x : var)
        if (std::isfinite(x)) {
            sum += x;
            ++count;
        }
    return count > 0.0 ? std::sqrt(sum / count) : kNaN;
}

Prepared prepare(const Input& in)
{
    Prepared p;
    const Settings& s = in.settings;
    if (in.light.isNull() || in.dark.isNull())
        return p;
    const auto fits = [&in](int width, int height) { return width == in.light.cols() && height == in.light.rows(); };
    const auto problem = [&p](const char* text) { p.problems << QCoreApplication::translate("iat::calibration", text); };

    p.maps.width = in.light.cols();
    p.maps.height = in.light.rows();
    p.dark = masterFrame(in.dark, s.master);
    const bool darkFits = fits(p.dark.width(), p.dark.height());

    if (!in.flat.isNull() && (s.flatField || s.repairDefects)) {
        if (!fits(in.flat.cols(), in.flat.rows())) {
            problem(QT_TRANSLATE_NOOP("iat::calibration", "The flat frames are not used: their size differs from the light frames."));
        } else {
            FlatResult f = flatGain(masterFrame(in.flat, s.master),
                                    in.flatDark.isNull() ? (darkFits ? p.dark : Image2D()) : masterFrame(in.flatDark, s.master));
            if (!f.error.isEmpty())
                p.problems << f.error;
            p.maps.gain = f.gain;
        }
    }
    if (s.repairDefects) {
        if (darkFits)
            p.maps.defects = findDefects(p.dark, p.maps.gain, s.defectThreshold);
        if (!in.defectMap.isNull()) {
            if (fits(in.defectMap.width(), in.defectMap.height()))
                addDefects(p.maps.defects, in.defectMap);
            else
                problem(QT_TRANSLATE_NOOP("iat::calibration", "The defect map is not used: its size differs from the light frames."));
        }
        p.maps.defectCount = std::count(p.maps.defects.cbegin(), p.maps.defects.cend(), uchar(1));
        if (p.maps.defectCount * 20 > p.maps.defects.size() && p.maps.defectCount > 0)
            problem(QT_TRANSLATE_NOOP("iat::calibration", "More than 5 % of the pixels count as defective. Check the defect "
                                                          "map, or raise the threshold."));
    }
    if (!s.flatField)
        p.maps.gain = Image2D();
    if (s.markSaturated) {
        p.maps.saturation = s.saturationLevel;
        if (p.maps.saturation <= 0.0)
            p.maps.saturation = detectSaturation(in.light);
        if (p.maps.saturation <= 0.0)
            p.maps.saturation = detectSaturation(in.dark);
        if (p.maps.saturation > 0.0)
            p.brightest = maxOverFrames(in.light);
    }
    return p;
}

Image2D CalibratedStack::frame(int index) const
{
    if (index < 0 || index >= stack.frameCount())
        return {};
    const Image2D f = stack.frame(index);
    return dark.isNull() ? f : calibrate(f, dark, maps);
}

} // namespace iat::calibration
