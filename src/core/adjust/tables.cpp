// Gradient Map, Color Lookup and Vibrance: the adjustments drawn through a table.
#include <algorithm>
#include <array>
#include <charconv>
#include <cstring>
#include <string_view>
#include <vector>

#include <zlib.h>

#include "../psd/descriptor.h"
#include "adjust.h"

// The blob is plain data; on PE/COFF .hidden and .previous do not exist, so
// the section is switched with the assembler's portable form.
#if defined(_WIN32)
__asm__(".section .rdata,\"dr\"\n"
        ".global oma_core_vibrance_blob\n"
        ".global oma_core_vibrance_blob_end\n"
        "oma_core_vibrance_blob:\n"
        ".incbin \"src/core/adjust/vibrance.bin\"\n"
        "oma_core_vibrance_blob_end:\n"
        ".section .text\n");
#else
__asm__(".section .rodata\n"
        ".global oma_core_vibrance_blob\n.hidden oma_core_vibrance_blob\n"
        ".global oma_core_vibrance_blob_end\n.hidden oma_core_vibrance_blob_end\n"
        "oma_core_vibrance_blob:\n"
        ".incbin \"src/core/adjust/vibrance.bin\"\n"
        "oma_core_vibrance_blob_end:\n"
        ".previous\n");
#endif
extern "C" const uint8_t oma_core_vibrance_blob[], oma_core_vibrance_blob_end[];

namespace oma::core::adjust {

namespace {

bool emptyDescriptor(const oma::psd::Descriptor &descriptor) { return descriptor.classId == "null" && descriptor.items.empty(); }

// A 3D table in three float channels, red changing fastest, sampled tetrahedrally: the cube split
// along its main diagonal into six.
inline void sampleCube(const float *t, int n, const float in[3], float out[3]) {
    int low[3], high[3];
    float d[3];
    for (int c = 0; c < 3; ++c) {
        const float f = unit(in[c]) * float(n - 1);
        low[c] = std::min(int(f), n - 2);
        high[c] = low[c] + 1;
        d[c] = f - float(low[c]);
    }
    const auto at = [&](int r, int g, int b) { return t + (std::size_t(b) * n * n + std::size_t(g) * n + r) * 3; };
    const float *origin = at(low[0], low[1], low[2]), *beyond = at(high[0], high[1], high[2]);
    const float r = d[0], g = d[1], b = d[2];
    const float *p1, *p2;
    float w0, w1, w2, w3;
    if (r > g) {
        if (g > b) { p1 = at(high[0], low[1], low[2]); p2 = at(high[0], high[1], low[2]); w0 = 1 - r; w1 = r - g; w2 = g - b; w3 = b; }
        else if (r > b) { p1 = at(high[0], low[1], low[2]); p2 = at(high[0], low[1], high[2]); w0 = 1 - r; w1 = r - b; w2 = b - g; w3 = g; }
        else { p1 = at(low[0], low[1], high[2]); p2 = at(high[0], low[1], high[2]); w0 = 1 - b; w1 = b - r; w2 = r - g; w3 = g; }
    } else {
        if (b > g) { p1 = at(low[0], low[1], high[2]); p2 = at(low[0], high[1], high[2]); w0 = 1 - b; w1 = b - g; w2 = g - r; w3 = r; }
        else if (b > r) { p1 = at(low[0], high[1], low[2]); p2 = at(low[0], high[1], high[2]); w0 = 1 - g; w1 = g - b; w2 = b - r; w3 = r; }
        else { p1 = at(low[0], high[1], low[2]); p2 = at(high[0], high[1], low[2]); w0 = 1 - g; w1 = g - r; w2 = r - b; w3 = b; }
    }
    for (int c = 0; c < 3; ++c) out[c] = w0 * origin[c] + w1 * p1[c] + w2 * p2[c] + w3 * beyond[c];
}

}  // namespace

// ---- Gradient Map --------------------------------------------------------------------------

namespace {

constexpr int gradientTable = 1024;
enum class GradientMethod { Classic, Perceptual, Linear, Smooth };

struct GradientStop {
    double position, midpoint, colour[3];
};

double srgbToLinear(double v) { return v <= 0.04045 ? v / 12.92 : std::pow((v + 0.055) / 1.055, 2.4); }
double linearToSrgb(double v) { return v <= 0.0031308 ? v * 12.92 : 1.055 * std::pow(v, 1 / 2.4) - 0.055; }

void toOklab(const double *srgb, double *lab) {
    const double r = srgbToLinear(srgb[0]), g = srgbToLinear(srgb[1]), b = srgbToLinear(srgb[2]);
    const double l = std::cbrt(0.4122214708 * r + 0.5363325363 * g + 0.0514459929 * b);
    const double m = std::cbrt(0.2119034982 * r + 0.6806995451 * g + 0.1073969566 * b);
    const double s = std::cbrt(0.0883024619 * r + 0.2817188376 * g + 0.6299787005 * b);
    lab[0] = 0.2104542553 * l + 0.7936177850 * m - 0.0040720468 * s;
    lab[1] = 1.9779984951 * l - 2.4285922050 * m + 0.4505937099 * s;
    lab[2] = 0.0259040371 * l + 0.7827717662 * m - 0.8086757660 * s;
}

void fromOklab(const double *lab, double *srgb) {
    const double l = std::pow(lab[0] + 0.3963377774 * lab[1] + 0.2158037573 * lab[2], 3);
    const double m = std::pow(lab[0] - 0.1055613458 * lab[1] - 0.0638541728 * lab[2], 3);
    const double s = std::pow(lab[0] - 0.0894841775 * lab[1] - 1.2914855480 * lab[2], 3);
    srgb[0] = linearToSrgb(4.0767416621 * l - 3.3077115913 * m + 0.2309699292 * s);
    srgb[1] = linearToSrgb(-1.2684380046 * l + 2.6097574011 * m - 0.3413193965 * s);
    srgb[2] = linearToSrgb(-0.0041960863 * l - 0.7034186147 * m + 1.7076147010 * s);
}

// A PSD colour, a space id and four 16-bit components, as document values.
void gradientColour(const uint8_t *p, double *rgb) {
    const int space = be16(p);
    const double a = be16(p + 2) / 65535.0, b = be16(p + 4) / 65535.0, c = be16(p + 6) / 65535.0, d = be16(p + 8) / 65535.0;
    if (space == 1) {   // HSB
        const double h = a * 6, s = b, v = c;
        const int i = int(std::floor(h)) % 6;
        const double f = h - std::floor(h), q0 = v * (1 - s), q1 = v * (1 - s * f), q2 = v * (1 - s * (1 - f));
        const double table[6][3] = {{v, q2, q0}, {q1, v, q0}, {q0, v, q2}, {q0, q1, v}, {q2, q0, v}, {v, q0, q1}};
        std::memcpy(rgb, table[i < 0 ? 0 : i], sizeof(double) * 3);
    } else if (space == 2) {   // CMYK, 0 = full ink
        rgb[0] = a * d;
        rgb[1] = b * d;
        rgb[2] = c * d;
    } else if (space == 8) {   // grey, 0..10000
        rgb[0] = rgb[1] = rgb[2] = clampTo(be16(p + 2) / 10000.0, 0.0, 1.0);
    } else {   // RGB, and anything unknown read as RGB
        rgb[0] = a;
        rgb[1] = b;
        rgb[2] = c;
    }
}

// One spline, run in the method's space: a cubic Hermite through the stops with Catmull-Rom
// tangents in stop order, however they are spaced, each segment clamped to its two stop values.
// A stop's midpoint moves the halfway point of the segment that ends at it. Two stops at one
// position: the later one holds from there on. Smoothness below 1 blends Classic toward lines.
std::vector<float> buildGradient(std::vector<GradientStop> stops, GradientMethod method, double smoothness, bool reverse) {
    if (stops.size() == 1) {
        stops.push_back(stops[0]);
        stops[0].position = 0;
        stops[1].position = 1;
    }
    const int n = int(stops.size());
    const bool oklab = method == GradientMethod::Perceptual || method == GradientMethod::Smooth;
    for (GradientStop &stop : stops) {
        double w[3];
        if (oklab) toOklab(stop.colour, w);
        else if (method == GradientMethod::Linear) for (int c = 0; c < 3; ++c) w[c] = srgbToLinear(stop.colour[c]);
        else std::memcpy(w, stop.colour, sizeof w);
        std::memcpy(stop.colour, w, sizeof w);
    }
    const double end = method == GradientMethod::Smooth ? 1.0 : 0.5;
    std::vector<std::array<double, 3>> tangent(stops.size());
    for (int i = 0; i < n; ++i)
        for (int c = 0; c < 3; ++c)
            tangent[std::size_t(i)][std::size_t(c)] =
                i == 0 ? (stops[1].colour[c] - stops[0].colour[c]) * end
                : i == n - 1 ? (stops[std::size_t(n) - 1].colour[c] - stops[std::size_t(n) - 2].colour[c]) * end
                : (stops[std::size_t(i) + 1].colour[c] - stops[std::size_t(i) - 1].colour[c]) / 2;
    const double s = method == GradientMethod::Classic ? clampTo(smoothness, 0.0, 1.0) : 1.0;
    std::vector<float> table(std::size_t(gradientTable) * 3);
    for (int k = 0; k < gradientTable; ++k) {
        double x = double(k) / (gradientTable - 1), w[3];
        if (reverse) x = 1 - x;
        int i = 0;
        while (i < n - 2 && x >= stops[std::size_t(i) + 1].position) ++i;
        const GradientStop &a = stops[std::size_t(i)], &b = stops[std::size_t(i) + 1];
        if (x <= a.position) std::memcpy(w, a.colour, sizeof w);
        else if (x >= b.position || b.position <= a.position) std::memcpy(w, b.colour, sizeof w);
        else {
            double u = (x - a.position) / (b.position - a.position);
            u = u < b.midpoint ? 0.5 * u / b.midpoint : 0.5 + 0.5 * (u - b.midpoint) / (1 - b.midpoint);
            const double h00 = 2 * u * u * u - 3 * u * u + 1, h10 = u * u * u - 2 * u * u + u;
            const double h01 = -2 * u * u * u + 3 * u * u, h11 = u * u * u - u * u;
            for (int c = 0; c < 3; ++c) {
                const double low = std::min(a.colour[c], b.colour[c]), high = std::max(a.colour[c], b.colour[c]);
                const double spline = clampTo(h00 * a.colour[c] + h10 * tangent[std::size_t(i)][std::size_t(c)] + h01 * b.colour[c] + h11 * tangent[std::size_t(i) + 1][std::size_t(c)], low, high);
                const double line = a.colour[c] * (1 - u) + b.colour[c] * u;
                w[c] = line + (spline - line) * s;
            }
        }
        double out[3];
        if (oklab) fromOklab(w, out);
        else if (method == GradientMethod::Linear) for (int c = 0; c < 3; ++c) out[c] = linearToSrgb(std::max(w[c], 0.0));
        else std::memcpy(out, w, sizeof out);
        for (int c = 0; c < 3; ++c) table[std::size_t(k) * 3 + std::size_t(c)] = float(clampTo(out[c], 0.0, 1.0));
    }
    return table;
}

}  // namespace

// Version 1 or 3 (which adds the interpolation method), reverse, a name, then the colour stops:
// position (of 4096), midpoint percent and a colour. Each pixel's luminosity, 0.30 R + 0.59 G +
// 0.11 B on the stored numbers, picks from the gradient.
AdjustmentPtr makeGradientMap(const uint8_t *g, std::size_t n) {
    std::size_t o = 4;
    if (!g || n < 8) return nullptr;
    const int version = be16(g);
    const bool reverse = g[2] != 0;
    GradientMethod method = GradientMethod::Classic;
    if (version >= 3) {
        if (n < o + 4) return nullptr;
        if (!std::memcmp(g + o, "Perc", 4)) method = GradientMethod::Perceptual;
        else if (!std::memcmp(g + o, "Lnr ", 4)) method = GradientMethod::Linear;
        else if (!std::memcmp(g + o, "Smoo", 4)) method = GradientMethod::Smooth;
        o += 4;
    }
    if (n < o + 4) return nullptr;
    const uint32_t name = be32(g + o);
    if (name > (n - o - 4) / 2) return nullptr;
    o += 4 + std::size_t(name) * 2;
    if (n < o + 2) return nullptr;
    const int count = be16(g + o);
    o += 2;
    if (!count || count > 256 || n < o + std::size_t(count) * 20) return nullptr;
    std::vector<GradientStop> stops(static_cast<std::size_t>(count));
    for (int i = 0; i < count; ++i, o += 20) {
        GradientStop &stop = stops[std::size_t(i)];
        stop.position = clampTo(be32(g + o) / 4096.0, 0.0, 1.0);
        stop.midpoint = clampTo(clampTo(be32(g + o + 4) / 100.0, 0.0, 1.0), 0.05, 0.95);
        gradientColour(g + o + 8, stop.colour);
        for (double &c : stop.colour) c = clampTo(c, 0.0, 1.0);
    }
    std::stable_sort(stops.begin(), stops.end(), [](const GradientStop &a, const GradientStop &b) { return a.position < b.position; });
    double smoothness = 1;
    if (n >= o + 2) {
        const int alphas = be16(g + o);
        o += 2 + std::size_t(alphas) * 10;
        if (n >= o + 4) smoothness = clampTo(be16(g + o + 2) / 4096.0, 0.0, 1.0);
    }
    return make([table = buildGradient(std::move(stops), method, smoothness, reverse)](float *p) {
        const float y = unit(0.30f * p[0] + 0.59f * p[1] + 0.11f * p[2]);
        const float f = y * (gradientTable - 1);
        const std::size_t k = std::size_t(std::min(int(f), gradientTable - 2));
        const float t = f - float(k);
        for (std::size_t c = 0; c < 3; ++c) p[c] = table[k * 3 + c] + (table[(k + 1) * 3 + c] - table[k * 3 + c]) * t;
    });
}

// ---- Color Lookup --------------------------------------------------------------------------

namespace {

struct Cube {
    int size = 0;
    std::vector<float> table;
    float low[3] = {0, 0, 0}, high[3] = {1, 1, 1};
};

std::string_view trimmed(std::string_view s) {
    const auto space = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v'; };
    while (!s.empty() && space(s.front())) s.remove_prefix(1);
    while (!s.empty() && space(s.back())) s.remove_suffix(1);
    return s;
}

template <class Each> void eachLine(std::string_view text, Each each) {
    while (!text.empty()) {
        const std::size_t end = text.find('\n');
        const std::string_view line = trimmed(text.substr(0, end));
        if (!line.empty() && line[0] != '#' && !each(line)) return;
        if (end == std::string_view::npos) return;
        text.remove_prefix(end + 1);
    }
}

// Reads numbers independent of the locale. Incomplete and non-finite values fail.
bool parseNumber(std::string_view &s, double &value) {
    s = trimmed(s);
    if (!s.empty() && s[0] == '+') s.remove_prefix(1);
    const auto [end, error] = std::from_chars(s.data(), s.data() + s.size(), value);
    if (error != std::errc{} || !std::isfinite(value)) return false;
    s.remove_prefix(std::size_t(end - s.data()));
    return true;
}

bool parseTriple(std::string_view s, float out[3]) {
    for (int c = 0; c < 3; ++c) {
        double value;
        if (!parseNumber(s, value) || std::abs(value) > 3.4e38) return false;
        out[c] = float(value);
    }
    s = trimmed(s);
    return s.empty() || s[0] == '#';
}

bool starts(std::string_view s, std::string_view prefix) { return s.substr(0, prefix.size()) == prefix; }

// .cube: LUT_3D_SIZE N, optional DOMAIN_MIN and DOMAIN_MAX, then N^3 rows, red changing fastest.
bool parseCube(std::string_view text, Cube &cube) {
    int size = 0;
    std::size_t rows = 0, need = 0;
    bool bad = false;
    eachLine(text, [&](std::string_view line) {
        if (starts(line, "LUT_3D_SIZE")) {
            std::string_view rest = trimmed(line.substr(11));
            int parsed = 0;
            const auto [end, error] = std::from_chars(rest.data(), rest.data() + rest.size(), parsed);
            rest.remove_prefix(std::size_t(end - rest.data()));
            rest = trimmed(rest);
            if (error != std::errc{} || parsed < 2 || parsed > 256 || (!rest.empty() && rest[0] != '#')) { bad = true; return false; }
            size = parsed;
            need = std::size_t(size) * size * size;
            cube.table.assign(need * 3, 0.f);
            rows = 0;
            return true;
        }
        if (starts(line, "DOMAIN_MIN") || starts(line, "DOMAIN_MAX")) {
            if (!parseTriple(line.substr(10), line[8] == 'I' ? cube.low : cube.high)) { bad = true; return false; }
            return true;
        }
        const char first = line[0];
        if ((first >= 'A' && first <= 'Z') || (first >= 'a' && first <= 'z')) return true;   // TITLE, LUT_1D_SIZE...
        if (!size || rows >= need) return true;
        if (!parseTriple(line, cube.table.data() + rows * 3)) { bad = true; return false; }
        ++rows;
        return true;
    });
    if (bad || !size || rows != need) return false;
    for (int c = 0; c < 3; ++c)
        if (!(cube.high[c] > cube.low[c]) || !std::isfinite(cube.high[c] - cube.low[c])) return false;
    cube.size = size;
    return true;
}

// .3DL: a line of N input levels, then N^3 integer rows with BLUE changing fastest, in as many
// bits as the largest value needs (The reference writer writes 12: 0..4095).
bool parse3dl(std::string_view text, Cube &cube) {
    int size = 0;
    std::size_t rows = 0;
    int top = 0;
    std::vector<int64_t> values;
    bool bad = false;
    eachLine(text, [&](std::string_view line) {
        if (line[0] < '0' || line[0] > '9') { bad = true; return false; }
        int64_t v[256];
        int k = 0;
        for (std::string_view rest = line; !rest.empty() && k < 256;) {
            const auto [end, error] = std::from_chars(rest.data(), rest.data() + rest.size(), v[k]);
            if (error != std::errc{}) break;
            ++k;
            rest.remove_prefix(std::size_t(end - rest.data()));
            while (!rest.empty() && (rest[0] == ' ' || rest[0] == '\t')) rest.remove_prefix(1);
        }
        if (!size) {
            if (k < 2 || k > 256) { bad = true; return false; }
            size = k;
            values.resize(std::size_t(size) * size * size * 3);
            return true;
        }
        if (k != 3 || rows >= std::size_t(size) * size * size) { bad = true; return false; }
        for (int c = 0; c < 3; ++c) {
            values[rows * 3 + std::size_t(c)] = v[c];
            top = std::max(top, int(std::min<int64_t>(v[c], INT32_MAX)));
        }
        ++rows;
        return true;
    });
    if (bad || !size || rows != std::size_t(size) * size * size) return false;
    int bits = 8;
    while (bits < 16 && top > (1 << bits) - 1) ++bits;
    const double scale = (1 << bits) - 1;
    cube.size = size;
    cube.table.resize(values.size());
    std::size_t out = 0;
    for (int b = 0; b < size; ++b)
        for (int g = 0; g < size; ++g)
            for (int r = 0; r < size; ++r) {
                const int64_t *row = values.data() + ((std::size_t(r) * size + g) * size + b) * 3;
                for (int c = 0; c < 3; ++c) cube.table[out++] = float(clampTo(double(row[c]) / scale, 0.0, 1.0));
            }
    return true;
}

}  // namespace

// The document carries the .cube or .3DL text the lookup was made from (LUT3DFileData), beside an
// ICC device link compiled from it that is not needed. A lookup with only the device link stays
// unrendered: null. An empty, valid descriptor is the neutral default.
AdjustmentPtr makeColorLookup(const uint8_t *c, std::size_t n, const AdjustmentContext &context) {
    if (!c) return nullptr;
    if (n > 6 && c[0] == 0 && c[1] == 1 && be32(c + 2) == 16)
        if (const auto descriptor = oma::psd::parseDescriptor(c + 6, n - 6); descriptor && emptyDescriptor(*descriptor)) return neutral();
    static const uint8_t marker[] = "\0\0\0\x0dLUT3DFileDatatdta";
    constexpr std::size_t m = sizeof marker - 1;
    for (std::size_t i = 0; i + m + 4 <= n; ++i) {
        if (std::memcmp(c + i, marker, m)) continue;
        const uint32_t length = be32(c + i + m);
        if (length > n - i - m - 4) return nullptr;
        const std::string_view text(reinterpret_cast<const char *>(c + i + m + 4), length);
        auto cube = std::make_shared<Cube>();
        if (!parseCube(text, *cube)) {
            *cube = Cube{};
            if (!parse3dl(text, *cube)) return nullptr;
        }
        return make([cube = std::shared_ptr<const Cube>(cube), byte = context.depth == 8 && !context.gray](float *p) {
            float v[3], r[3];
            for (int k = 0; k < 3; ++k) v[k] = (p[k] - cube->low[k]) / std::max(cube->high[k] - cube->low[k], 1e-6f);
            sampleCube(cube->table.data(), cube->size, v, r);
            for (int k = 0; k < 3; ++k) p[k] = byte ? std::round(r[k] * 255.f) / 255.f : r[k];
        });
    }
    return nullptr;
}

// ---- Vibrance ------------------------------------------------------------------------------

namespace {

constexpr int vibranceGrid = 33;
constexpr std::size_t vibranceNodes = std::size_t(vibranceGrid) * vibranceGrid * vibranceGrid;

inline float vibranceNode(int i) { return std::floor(float(i) * 255.0f / (vibranceGrid - 1) + 0.5f); }

// Vibrance tables use a 33-level colour grid. Decode once in [table][b][g][r][channel]
// order.
struct VibranceTables {
    std::vector<uint8_t> bytes;
    std::vector<int> amounts;
    VibranceTables() {
        const uint8_t *b = oma_core_vibrance_blob;
        const std::size_t n = std::size_t(oma_core_vibrance_blob_end - oma_core_vibrance_blob);
        if (n < 10 || std::memcmp(b, "OMAVIB01", 8) || b[8] != vibranceGrid || !b[9] || b[9] > 16 || n < 10u + b[9]) return;
        const int k = b[9];
        std::vector<uint8_t> d(std::size_t(k) * vibranceNodes * 3);
        uLongf written = uLongf(d.size());
        if (uncompress(d.data(), &written, b + 10 + k, uLong(n - 10 - std::size_t(k))) != Z_OK || written != d.size()) return;
        constexpr int N = vibranceGrid;
        for (int t = 0; t < k; ++t) {
            uint8_t *x = d.data() + std::size_t(t) * vibranceNodes * 3;
            for (int bi = 1; bi < N; ++bi)
                for (int i = 0; i < N * N * 3; ++i) x[bi * N * N * 3 + i] = uint8_t(x[bi * N * N * 3 + i] + x[(bi - 1) * N * N * 3 + i]);
            for (int bi = 0; bi < N; ++bi)
                for (int gi = 1; gi < N; ++gi)
                    for (int i = 0; i < N * 3; ++i) x[(bi * N + gi) * N * 3 + i] = uint8_t(x[(bi * N + gi) * N * 3 + i] + x[(bi * N + gi - 1) * N * 3 + i]);
            for (int row = 0; row < N * N; ++row)
                for (int ri = 1; ri < N; ++ri)
                    for (int c = 0; c < 3; ++c) x[(row * N + ri) * 3 + c] = uint8_t(x[(row * N + ri) * 3 + c] + x[(row * N + ri - 1) * 3 + c]);
        }
        for (int t = 0; t < k; ++t) amounts.push_back(int8_t(b[10 + t]));
        bytes = std::move(d);
    }
};

// Interpolate adjacent tables in linear light. Zero uses the identity grid.
std::vector<float> vibranceTable(double vibrance) {
    static const VibranceTables tables;
    if (tables.bytes.empty()) return {};
    float linear[256];
    for (int i = 0; i < 256; ++i) linear[i] = srgbDecode(float(i) / 255.0f);
    vibrance = clampTo(vibrance, -100.0, 100.0);
    std::vector<int> order;   // table indices by amount, with -1 for 0 among them
    const int count = int(tables.amounts.size());
    for (int t = 0; t < count; ++t) if (tables.amounts[std::size_t(t)] < 0) order.push_back(t);
    order.push_back(-1);
    for (int t = 0; t < count; ++t) if (tables.amounts[std::size_t(t)] > 0) order.push_back(t);
    const auto amount = [&](std::size_t j) { return order[j] < 0 ? 0 : tables.amounts[std::size_t(order[j])]; };
    std::size_t j = 0;
    while (j + 2 < order.size() && amount(j + 1) < vibrance) ++j;
    const int low = order[j], high = order[j + 1];
    const double amountLow = amount(j), amountHigh = amount(j + 1);
    const float t = amountHigh > amountLow ? float(clampTo((vibrance - amountLow) / (amountHigh - amountLow), 0.0, 1.0)) : 0.0f;
    std::vector<float> table(vibranceNodes * 3);
    constexpr int N = vibranceGrid;
    for (int bi = 0; bi < N; ++bi)
        for (int gi = 0; gi < N; ++gi)
            for (int ri = 0; ri < N; ++ri) {
                const std::size_t i = std::size_t((bi * N + gi) * N + ri);
                const int self[3] = {int(vibranceNode(ri)), int(vibranceNode(gi)), int(vibranceNode(bi))};
                for (std::size_t c = 0; c < 3; ++c) {
                    const float a = linear[low < 0 ? self[c] : tables.bytes[(std::size_t(low) * vibranceNodes + i) * 3 + c]];
                    const float z = linear[high < 0 ? self[c] : tables.bytes[(std::size_t(high) * vibranceNodes + i) * 3 + c]];
                    table[i * 3 + c] = srgbEncode(a + (z - a) * t);
                }
            }
    return table;
}

// The table's nodes sit at the 8-bit values nearest the even grid.
inline void sampleVibrance(const float *table, const float in[3], float out[3]) {
    float f[3];
    for (int c = 0; c < 3; ++c) {
        const float x = unit(in[c]) * 255.0f;
        int i = std::min(int(x * (vibranceGrid - 1) / 255.0f), vibranceGrid - 2);
        if (x < vibranceNode(i) && i > 0) --i;
        else if (x > vibranceNode(i + 1) && i < vibranceGrid - 2) ++i;
        f[c] = clampTo((float(i) + (x - vibranceNode(i)) / (vibranceNode(i + 1) - vibranceNode(i))) / (vibranceGrid - 1), 0.0f, 1.0f);
    }
    sampleCube(table, vibranceGrid, f, out);
}

}  // namespace

// A descriptor with "vibrance" and "Strt" (saturation), each a long; one left out is 0. An empty,
// valid one is the neutral default. Vibrance has no formula that was found, so it is the reference editor’s
// own answers. Saturation runs after it and has one: on linear values, a lerp from 0.288 R +
// 0.712 G (blue plays no part) by 1 + saturation / 100, clipped to the document's range.
AdjustmentPtr makeVibrance(const uint8_t *data, std::size_t size) {
    if (!data || size < 4) return nullptr;
    const auto descriptor = oma::psd::parseDescriptor(data + 4, size - 4);
    if (!descriptor) return nullptr;
    const bool hasVibrance = descriptor->find("vibrance"), hasSaturation = descriptor->find("Strt");
    if (!hasVibrance && !hasSaturation && !emptyDescriptor(*descriptor)) return nullptr;
    const double vibrance = clampTo(descriptor->number("vibrance"), -100.0, 100.0);
    const double saturation = clampTo(descriptor->number("Strt"), -100.0, 100.0);
    if (vibrance == 0 && saturation == 0) return neutral();
    std::vector<float> table = vibranceTable(vibrance);
    if (table.empty()) return nullptr;
    const float gain = float(1.0 + saturation / 100.0);
    return make([table = std::move(table), gain](float *p) {
        float r[3];
        sampleVibrance(table.data(), p, r);
        if (gain != 1.0f) {
            for (float &v : r) v = srgbDecode(v);
            const float grey = 0.288f * r[0] + 0.712f * r[1];
            for (int c = 0; c < 3; ++c) p[c] = srgbEncode(unit(grey + (r[c] - grey) * gain));
        } else {
            for (int c = 0; c < 3; ++c) p[c] = unit(r[c]);
        }
    });
}

}  // namespace oma::core::adjust
