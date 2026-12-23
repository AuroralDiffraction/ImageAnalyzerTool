#pragma once

#include "core/Image2D.h"
#include "core/ImageStack.h"

#include <QStringList>
#include <QVector>

// The full radiometric calibration of a monochrome sensor, as an extension of
// the plain "light − dark" of the three panels:
//
//   calibrated = (light − dark) · mean(flat − flat dark) / (flat − flat dark)
//
// followed by the repair of the pixels in a defect map and the marking of
// saturated pixels. The flat field removes what differs from pixel to pixel
// in sensitivity (PRNU) and across the image (vignetting, uneven light).
// Everything here is optional.
namespace iat::calibration {

// How the frames of a stack become one master frame.
enum class MasterMethod {
    Mean,         // MATLAB: mean(stack, 3)
    ClippedMean,  // mean without the values far from the pixel's median (cosmic rays, blinking pixels)
    Median,       // MATLAB: median(stack, 3)
};
Image2D masterFrame(const ImageStack& stack, MasterMethod method);

struct Settings {
    bool enabled = false;       // off: light − dark, nothing else
    MasterMethod master = MasterMethod::ClippedMean;
    bool flatField = true;      // if a flat is given
    bool repairDefects = true;
    double defectThreshold = 8.0;  // × the spread of the normal pixels
    bool markSaturated = true;
    double saturationLevel = 0.0;  // DN; 0: found from the data

    bool operator==(const Settings& o) const
    {
        return enabled == o.enabled && master == o.master && flatField == o.flatField && repairDefects == o.repairDefects
               && defectThreshold == o.defectThreshold && markSaturated == o.markSaturated
               && saturationLevel == o.saturationLevel;
    }
    bool operator!=(const Settings& o) const { return !(*this == o); }
};

// What is applied to each light image, prepared once.
struct Maps {
    Image2D gain;             // multiplied after the dark subtraction; null: none
    QVector<uchar> defects;   // 1: defective, in image order; empty: none
    int width = 0, height = 0;  // of the images that the maps are for
    qint64 defectCount = 0;
    double saturation = 0.0;  // light (or dark) values from here on are saturated; 0: not marked
    bool any() const { return !gain.isNull() || !defects.isEmpty() || saturation > 0.0; }
};

struct FlatResult {
    Image2D gain;
    QString error;  // empty on success
};
// mean(flat − flatDark) / (flat − flatDark). Pixels with less than 5 % of the
// mean response give NaN. `flatDark` may be null (then nothing is subtracted).
FlatResult flatGain(const Image2D& flat, const Image2D& flatDark);

// Pixels that stand out from the median of the 5 × 5 pixels around them by
// more than `threshold` times the (robust) spread of all pixels: hot pixels
// in the dark image, dead or odd ones in the flat field gain. Either image
// may be null. Pixels without a finite gain are always included.
QVector<uchar> findDefects(const Image2D& dark, const Image2D& gain, double threshold);
// Adds a map from a file: every pixel that is not 0 is defective.
void addDefects(QVector<uchar>& defects, const Image2D& map);

// The level at which the data clips, or 0 if it does not seem to: the largest
// value, if it is at the end of an 8, 10, 12, 14 or 16-bit range and occurs
// more than twice.
double detectSaturation(const ImageStack& stack);
// The largest value of every pixel over the frames.
Image2D maxOverFrames(const ImageStack& stack);

// (light − dark) · gain, defects replaced by the mean of the good pixels
// around them, saturated pixels NaN. `brightest` is the image that is
// compared with the saturation level: for a mean image maxOverFrames(), for a
// single frame the frame itself (null: `light`). Null if the sizes differ.
Image2D calibrate(const Image2D& light, const Image2D& dark, const Maps& maps, const Image2D& brightest = {});

// Temporal noise of the calibrated frames (as calculateImageNoise of the
// calibrated stack), over the pixels that are neither defective nor saturated.
double calibratedNoise(const ImageStack& light, const Maps& maps);

// Everything that goes into the calibration. Light and dark are required.
struct Input {
    Settings settings;
    ImageStack light;
    ImageStack dark;
    ImageStack flat;
    ImageStack flatDark;  // null: the dark frames
    Image2D defectMap;
};
struct Prepared {
    Maps maps;
    Image2D dark;       // the master dark image
    Image2D brightest;  // of the light frames, for their mean image
    QStringList problems;  // what could not be used, and why
};
// Combines the frames and makes the maps. Takes a while for large stacks.
Prepared prepare(const Input& input);

// A stack that is calibrated frame by frame as it is read; without a dark
// image the frames are returned as they are.
struct CalibratedStack {
    ImageStack stack;
    Image2D dark;
    Maps maps;
    Image2D frame(int index) const;
};

} // namespace iat::calibration
