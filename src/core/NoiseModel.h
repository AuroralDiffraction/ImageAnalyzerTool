#pragma once

#include "core/Image2D.h"
#include "core/ImageStack.h"

#include <algorithm>

namespace iat {

// Noise that depends on the signal, as on every image sensor: the variance
// of a pixel with value v is
//
//   var(v) = offset + slope · v          (DN²)
//
// The slope is the photon (shot) noise: with a conversion gain of K DN per
// electron it is K. The offset holds the read noise, and the black level if
// the values contain one. This is the photon transfer curve of EMVA 1288.
struct NoiseModel {
    double offset = 0.0;
    double slope = 0.0;
    double floor = 0.0;  // the variance is never below this (a quarter of the smallest one seen)
    int frames = 0;      // measured from this many frames; 0: estimated from one image
    bool valid = false;

    double variance(double v) const { return std::max(offset + slope * v, floor); }

    // The noise of the values after v → v + d, v → k · v, and after
    // smoothing or averaging that leaves the fraction f of the variance.
    NoiseModel shifted(double d) const
    {
        NoiseModel m = *this;
        m.offset -= slope * d;
        return m;
    }
    NoiseModel scaled(double k) const
    {
        NoiseModel m = *this;
        m.offset *= k * k;
        m.slope *= k;
        m.floor *= k * k;
        return m;
    }
    NoiseModel reduced(double f) const
    {
        NoiseModel m = *this;
        m.offset *= f;
        m.slope *= f;
        m.floor *= f;
        return m;
    }
};

// Measures the temporal noise from a stack of at least 2 frames of the same
// scene: the variance of every pixel over the frames, averaged over pixels of
// similar mean value, with a line fitted. Pixels that reach the largest value
// in the stack are left out (they may be saturated, which hides the noise),
// and so are the noisiest 1 % of each group (unstable pixels, movement).
// Not valid for fewer frames.
NoiseModel measureNoise(const ImageStack& stack);

// Estimates the noise from one image: the median size of a noise-sensitive
// 3 × 3 difference (blind to flat areas and slopes) in groups of pixels of
// similar brightness, with a line fitted. Fine texture is partly taken for
// noise. Not valid for an image without 3 × 3 finite pixels.
NoiseModel estimateNoiseModel(const Image2D& image);

} // namespace iat
