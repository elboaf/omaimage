// Levels, Curves, Brightness/Contrast, Color Balance, Invert, Posterize and Threshold: the
// adjustments where each output channel depends on its own input, or on the stored codes.
#include <algorithm>
#include <array>
#include <cstring>
#include <vector>

#include "../psd/descriptor.h"
#include "adjust.h"

// See tables.cpp: PE/COFF needs the portable section switch.
#if defined(_WIN32)
__asm__(".section .rdata,\"dr\"\n"
        ".global oma_core_brightness_contrast_blob\n"
        ".global oma_core_brightness_contrast_blob_end\n"
        "oma_core_brightness_contrast_blob:\n"
        ".incbin \"src/core/adjust/brightness-contrast.bin\"\n"
        "oma_core_brightness_contrast_blob_end:\n"
        ".section .text\n");
#else
__asm__(".section .rodata\n"
        ".global oma_core_brightness_contrast_blob\n.hidden oma_core_brightness_contrast_blob\n"
        ".global oma_core_brightness_contrast_blob_end\n.hidden oma_core_brightness_contrast_blob_end\n"
        "oma_core_brightness_contrast_blob:\n"
        ".incbin \"src/core/adjust/brightness-contrast.bin\"\n"
        "oma_core_brightness_contrast_blob_end:\n"
        ".previous\n");
#endif
extern "C" const uint8_t oma_core_brightness_contrast_blob[], oma_core_brightness_contrast_blob_end[];

namespace oma::core::adjust {

// ---- Levels ------------------------------------------------------------------------------

namespace {

struct LevelsChannel {
    double lowInput = 0, highInput = 1, inverseGamma = 1, lowOutput = 0, highOutput = 1;
    bool identity() const { return lowInput == 0 && highInput == 1 && inverseGamma == 1 && lowOutput == 0 && highOutput == 1; }
    double map(double value) const {
        value = highInput != lowInput ? (value - lowInput) / (highInput - lowInput) : value - lowInput;
        value = clampTo(value, 0.0, 1.0);
        if (inverseGamma != 1.0 && value > 0) value = std::pow(value, inverseGamma);
        value = highOutput >= lowOutput ? value * (highOutput - lowOutput) + lowOutput : lowOutput - value * (lowOutput - highOutput);
        return clampTo(value, 0.0, 1.0);
    }
};

}  // namespace

// Version 2, then rows of input low and high, output low and high (0..255) and gamma x 100:
// the composite, red, green, blue, then alpha and spot channels. The composite runs last.
AdjustmentPtr makeLevels(const uint8_t *data, std::size_t size, const AdjustmentContext &context) {
    constexpr std::size_t rowSize = 10;
    if (size < 2 + 4 * rowSize || be16(data) != 2) return nullptr;
    std::array<LevelsChannel, 4> rows;
    for (std::size_t c = 0; c < rows.size(); ++c) {
        const uint8_t *row = data + 2 + c * rowSize;
        const int gamma = be16(row + 8);
        if (gamma <= 0) return nullptr;
        rows[c].lowInput = be16(row) / 255.0;
        rows[c].highInput = be16(row + 2) / 255.0;
        rows[c].lowOutput = be16(row + 4) / 255.0;
        rows[c].highOutput = be16(row + 6) / 255.0;
        rows[c].inverseGamma = 1.0 / (gamma / 100.0);
    }
    if (context.gray) {
        // A grey document's one channel sits in row 1 and the composite stays at identity.
        // In the document's three equal channels the grey channel is the composite.
        if (rows[0].identity()) rows[0] = rows[1];
        rows[1] = rows[2] = rows[3] = LevelsChannel{};
    }
    return make([rows](float *p) {
        for (int c = 0; c < 3; ++c) p[c] = float(rows[0].map(rows[std::size_t(c) + 1].map(p[c])));
    });
}

// ---- Curves ------------------------------------------------------------------------------

namespace {

constexpr int curveSamples = 1024;
using CurveTable = std::vector<double>;

// A natural cubic spline through the points, flat past the end points.
CurveTable sampleCurve(const double *x, const double *y, int n) {
    double m[19] = {0}, c[19] = {0}, d[19] = {0};
    for (int i = 1; i < n - 1; ++i) {
        const double a = (x[i] - x[i - 1]) / 6, b = (x[i + 1] - x[i - 1]) / 3, e = (x[i + 1] - x[i]) / 6;
        const double r = (y[i + 1] - y[i]) / (x[i + 1] - x[i]) - (y[i] - y[i - 1]) / (x[i] - x[i - 1]);
        const double w = b - a * (i > 1 ? c[i - 1] : 0);
        c[i] = e / w;
        d[i] = (r - a * (i > 1 ? d[i - 1] : 0)) / w;
    }
    for (int i = n - 2; i > 0; --i) m[i] = d[i] - c[i] * m[i + 1];
    CurveTable table(curveSamples);
    for (int s = 0; s < curveSamples; ++s) {
        const double t = double(s) / (curveSamples - 1);
        double v;
        if (t <= x[0]) v = y[0];
        else if (t >= x[n - 1]) v = y[n - 1];
        else {
            int k = 0;
            while (k < n - 2 && t > x[k + 1]) ++k;
            const double h = x[k + 1] - x[k], A = (x[k + 1] - t) / h, B = (t - x[k]) / h;
            v = A * y[k] + B * y[k + 1] + ((A * A * A - A) * m[k] + (B * B * B - B) * m[k + 1]) * h * h / 6;
        }
        table[std::size_t(s)] = clampTo(v, 0.0, 1.0);
    }
    return table;
}

inline double mapCurve(const CurveTable &table, double value) {
    if (table.empty()) return value;
    if (value > 0.0 && value < 1.0) {
        value *= curveSamples - 1;
        const std::size_t index = std::size_t(value);
        const double f = value - double(index);
        return (1.0 - f) * table[index] + f * table[index + 1];
    }
    return value >= 1.0 ? table.back() : table.front();
}

}  // namespace

// A first byte (1: the curves are pencil-drawn maps, 0: points), version 1 or 4, a bitmap of the
// curves present (bit 0 the composite, 1-3 red, green, blue, higher ones alpha and spot channels),
// then per curve either a point count and (output, input) pairs in 0..255, or a map: the 256
// output levels (the reference editor’s "arbitrary map", read between levels in a straight line). The
// composite runs last.
AdjustmentPtr makeCurves(const uint8_t *data, std::size_t size, const AdjustmentContext &context) {
    if (size < 7) return nullptr;
    const int version = be16(data + 1);
    if (version != 1 && version != 4) return nullptr;
    const bool mapped = data[0] == 1;
    const uint32_t present = be32(data + 3);
    std::array<CurveTable, 4> curves;   // composite, red, green, blue
    std::size_t at = 7;
    for (int bit = 0; bit < 32; ++bit) {
        if (!(present & (1u << bit))) continue;
        if (mapped) {
            if (size < at + 256) return nullptr;
            const uint8_t *levels = data + at;
            at += 256;
            if (bit >= 4 || (context.gray && bit >= 2)) continue;
            if (context.gray && bit == 0 && (present & 2)) continue;
            CurveTable table(curveSamples);
            for (int s = 0; s < curveSamples; ++s) {
                const double position = double(s) / (curveSamples - 1) * 255;
                const int i = std::min(254, int(position));
                const double f = position - i;
                table[std::size_t(s)] = (levels[i] * (1 - f) + levels[i + 1] * f) / 255.0;
            }
            curves[context.gray ? 0 : std::size_t(bit)] = std::move(table);
            continue;
        }
        if (size < at + 2) return nullptr;
        const int count = be16(data + at);
        at += 2;
        if (count < 2 || count > 19 || size < at + std::size_t(count) * 4) return nullptr;
        double x[19], y[19];
        for (int i = 0; i < count; ++i, at += 4) {
            y[i] = be16(data + at) / 255.0;
            x[i] = be16(data + at + 2) / 255.0;
        }
        for (int i = 1; i < count; ++i)
            if (x[i] <= x[i - 1]) return nullptr;
        if (bit >= 4 || (context.gray && bit >= 2)) continue;
        // A grey document's one channel is bit 1; it wins over the composite, which stays at identity.
        if (context.gray && bit == 0 && (present & 2)) continue;
        curves[context.gray ? 0 : std::size_t(bit)] = sampleCurve(x, y, count);
    }
    return make([curves = std::move(curves), byte = context.depth == 8](float *p) {
        // the reference editor’s RGB8 lookups produce byte samples at each stage, before
        // the next curve or the adjustment's opacity/mask consumes the result.
        for (int c = 0; c < 3; ++c) {
            double value = mapCurve(curves[std::size_t(c) + 1], p[c]);
            if (byte) value = std::round(value * 255.0) / 255.0;
            value = mapCurve(curves[0], value);
            if (byte) value = std::round(value * 255.0) / 255.0;
            p[c] = float(value);
        }
    });
}

// ---- Brightness/Contrast -----------------------------------------------------------------

namespace {

// "OMABC01", then for each family its count (u8), first amount and step (i16), then the
// brightness curves and the contrast curves, 256 bytes each: what PSD drew for every
// input level. Neither family has a formula that was found.
struct CurveFamily {
    const uint8_t *curves = nullptr;
    int count = 0, first = 0, step = 0;
    void curve(double amount, float out[256]) const {
        const double last = first + double(step) * (count - 1);
        amount = clampTo(amount, double(first), last);
        const double position = (amount - first) / step;
        const int low = std::min(int(position), count - 2), high = low + 1;
        const float t = float(position - low);
        const uint8_t *a = curves + 256 * low, *z = curves + 256 * high;
        for (int i = 0; i < 256; ++i) out[i] = a[i] + (z[i] - a[i]) * t;
    }
};

bool brightnessFamilies(CurveFamily &brightness, CurveFamily &contrast) {
    const uint8_t *b = oma_core_brightness_contrast_blob;
    const std::size_t n = std::size_t(oma_core_brightness_contrast_blob_end - oma_core_brightness_contrast_blob);
    if (n < 18 || std::memcmp(b, "OMABC01", 7)) return false;
    brightness = {nullptr, b[7], be16s(b + 8), be16s(b + 10)};
    contrast = {nullptr, b[12], be16s(b + 13), be16s(b + 15)};
    if (brightness.count < 2 || contrast.count < 2 || brightness.step <= 0 || contrast.step <= 0 ||
        n < 17u + 256u * std::size_t(brightness.count + contrast.count))
        return false;
    brightness.curves = b + 17;
    contrast.curves = brightness.curves + 256 * brightness.count;
    return true;
}

inline float through(const float curve[256], float x) {
    x = clampTo(x, 0.0f, 255.0f);
    const int i = std::min(int(x), 254);
    return curve[i] + (curve[i + 1] - curve[i]) * (x - float(i));
}

// With a positive contrast the brightness is added first and so scaled, 100 being a step at the
// pivot. With a negative one the picture is scaled about the pivot and the brightness added after.
void legacyCurve(double brightness, double contrast, float lut[256], double pivot = 128) {
    brightness = clampTo(brightness, -100.0, 100.0);
    contrast = clampTo(contrast, -100.0, 100.0);
    for (int i = 0; i < 256; ++i) {
        double out;
        if (contrast >= 100) out = i + brightness >= pivot ? 255 : 0;
        else if (contrast >= 0) out = (clampTo(i + brightness, 0.0, 255.0) - pivot) / (1 - contrast / 100) + pivot;
        else out = (i - pivot) * (1 + contrast / 100) + pivot + brightness;
        lut[i] = float(clampTo(out, 0.0, 255.0) / 255);
    }
}

}  // namespace

// PSD has written the brit record as zeros since CS3: the amounts and the algorithm are in
// the layer's CgEd descriptor (Brgh, Cntr, useLegacy). Without one, brit's own amounts apply
// with the legacy algorithm.
AdjustmentPtr makeBrightnessContrast(const uint8_t *data, std::size_t size, const AdjustmentContext &context) {
    double brightness = 0, contrast = 0;
    bool legacy = true;
    if (context.contentGenerator && context.contentGeneratorSize > 4) {
        const auto descriptor = oma::psd::parseDescriptor(context.contentGenerator + 4, context.contentGeneratorSize - 4);
        if (!descriptor) return nullptr;
        brightness = descriptor->number("Brgh");
        contrast = descriptor->number("Cntr");
        legacy = descriptor->boolean("useLegacy");
    } else {
        if (size < 4) return nullptr;
        brightness = be16s(data);
        contrast = be16s(data + 2);
    }
    std::array<float, 256> lut;
    if (legacy) {
        legacyCurve(brightness, contrast, lut.data());
    } else {
        CurveFamily brightnessCurves, contrastCurves;
        if (!brightnessFamilies(brightnessCurves, contrastCurves)) return nullptr;
        float b[256], c[256];
        brightnessCurves.curve(brightness, b);
        contrastCurves.curve(contrast, c);
        for (int i = 0; i < 256; ++i) lut[std::size_t(i)] = through(c, b[i]) / 255.0f;
    }
    return make([lut](float *p) {
        for (int c = 0; c < 3; ++c) {
            const float x = unit(p[c]) * 255.0f;
            const std::size_t i = std::size_t(std::min(int(x), 254));
            p[c] = lut[i] + (lut[i + 1] - lut[i]) * (x - float(i));
        }
    });
}

// The legacy algorithm about another pivot: a Smart Filter scales about the layer's mean.
AdjustmentPtr makeLegacyBrightnessContrast(double brightness, double contrast, double pivot) {
    std::array<float, 256> lut;
    legacyCurve(brightness, contrast, lut.data(), pivot);
    return make([lut](float *p) {
        for (int c = 0; c < 3; ++c) {
            const float x = unit(p[c]) * 255.0f;
            const std::size_t i = std::size_t(std::min(int(x), 254));
            p[c] = lut[i] + (lut[i + 1] - lut[i]) * (x - float(i));
        }
    });
}

// ---- Color Balance -----------------------------------------------------------------------

// Nine signed amounts, -100..100: cyan-red, magenta-green and yellow-blue for the shadows,
// midtones and highlights, then Preserve Luminosity. Either way it is a Levels per channel.
AdjustmentPtr makeColorBalance(const uint8_t *data, std::size_t size) {
    if (size < 20) return nullptr;
    double amount[9];
    for (int i = 0; i < 9; ++i) amount[i] = clampTo(double(be16s(data + i * 2)), -100.0, 100.0);
    const bool preserve = be16(data + 18) != 0;
    const double *shadows = amount, *midtones = amount + 3, *highlights = amount + 6;
    std::array<double, 3> black, white, gamma;
    if (preserve) {
        // The sliders of a range balance against each other: the channel with the largest shadows
        // keeps its black, the one with the smallest highlights its white, and the midtones bend
        // about their midpoint. Equal amounts on a range change nothing.
        const double largest = std::max({shadows[0], shadows[1], shadows[2]});
        const double smallest = std::min({highlights[0], highlights[1], highlights[2]});
        const double middle = (std::max({midtones[0], midtones[1], midtones[2]}) + std::min({midtones[0], midtones[1], midtones[2]})) / 2;
        for (std::size_t c = 0; c < 3; ++c) {
            black[c] = (largest - shadows[c]) / 255;
            white[c] = 1 - (highlights[c] - smallest) / 255;
            gamma[c] = std::pow(2, -(midtones[c] - middle) / 100);
        }
    } else {
        for (std::size_t c = 0; c < 3; ++c) {
            black[c] = std::max(-shadows[c], 0.0) / 255;
            white[c] = 1 - std::max(highlights[c], 0.0) / 255;
            gamma[c] = std::pow(2, -(shadows[c] / 200 + midtones[c] / 100 + highlights[c] / 200));
        }
    }
    return make([black, white, gamma](float *p) {
        for (std::size_t c = 0; c < 3; ++c) {
            const double span = white[c] - black[c];
            const double t = span > 1e-6 ? clampTo((p[c] - black[c]) / span, 0.0, 1.0) : (p[c] >= black[c] ? 1.0 : 0.0);
            p[c] = float(std::pow(t, gamma[c]));
        }
    });
}

// ---- Invert, Posterize, Threshold --------------------------------------------------------

AdjustmentPtr makeInvert() {
    return make([](float *p) {
        for (int c = 0; c < 3; ++c) p[c] = 1.0f - p[c];
    });
}

// Integer arithmetic on the stored sample codes.
AdjustmentPtr makePosterize(const uint8_t *data, std::size_t size, const AdjustmentContext &context) {
    if (size < 2) return nullptr;
    const int levels = clampTo(int(be16(data)), 2, 255);
    const bool bytes = context.depth == 8;
    const int top = bytes ? 255 : 32768;
    return make([levels, bytes, top](float *p) {
        for (int c = 0; c < 3; ++c) {
            const int v = storedCode(p[c], bytes);
            const int bin = std::min(bytes ? v * levels / 256 : v * levels / 32768, levels - 1);
            p[c] = float(bin * top / (levels - 1)) / float(top);
        }
    });
}

AdjustmentPtr makeThreshold(const uint8_t *data, std::size_t size, const AdjustmentContext &context) {
    if (size < 2) return nullptr;
    const int level = clampTo(int(be16(data)), 1, 255);
    const bool bytes = context.depth == 8;
    const int cut = bytes ? level : (level * 32768 + 127) / 255;
    return make([bytes, cut](float *p) {
        const int y = (30 * storedCode(p[0], bytes) + 59 * storedCode(p[1], bytes) + 11 * storedCode(p[2], bytes) + 50) / 100;
        p[0] = p[1] = p[2] = y >= cut ? 1.0f : 0.0f;
    });
}

}  // namespace oma::core::adjust
