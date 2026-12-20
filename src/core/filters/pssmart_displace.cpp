#include "pssmart.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <sys/stat.h>

#include "../../port/stattime.h"
#include "../psd/descriptor.h"

namespace oma::core::filters {

namespace {

using psd::Descriptor;
using psd::DescriptorValue;

enum { MODE_FLOAT, MODE_16, MODE_8 };
enum { DISPLACE_STRETCH, DISPLACE_TILE };
enum { DISPLACE_WRAP, DISPLACE_REPEAT };

// The largest frame one filter allocates.
constexpr std::size_t kMaxPixels = std::size_t(1) << 27;

template <class A, class B, class C> inline auto CLAMP(A x, B lo, C hi) {
    using T = std::common_type_t<A, B, C>;
    return x > hi ? T(hi) : (x < lo ? T(lo) : T(x));
}

inline double code(float v, int mode) {
    const double c = CLAMP(v, 0.0f, 1.0f);
    if (mode == MODE_8) return std::floor(c * 255 + 0.5);
    if (mode == MODE_16) return std::floor(c * 32768 + 0.5);
    return c;
}
inline double topOf(int mode) { return mode == MODE_8 ? 255.0 : mode == MODE_16 ? 32768.0 : 1.0; }

// ---- the map file ----------------------------------------------------------------------------

struct Map {
    int w = 0, h = 0;
    double top = 255;          // the map's codes: 255 or 32768
    std::vector<float> data;   // w x h x 2 codes: horizontal, vertical
};
using MapPtr = std::shared_ptr<const Map>;

struct Reader {
    const uint8_t *p;
    std::size_t n, at;
    bool ok;
    uint64_t be(unsigned bytes) {
        if (!ok || n - at < bytes) { ok = false; return 0; }
        uint64_t v = 0;
        for (unsigned i = 0; i < bytes; ++i) v = (v << 8) | p[at + i];
        at += bytes;
        return v;
    }
    void skip(uint64_t count) {
        if (!ok || count > n - at) { ok = false; return; }
        at += std::size_t(count);
    }
};

// PackBits: exactly size bytes into out; false on a malformed run.
bool unpack(const uint8_t *in, std::size_t n, uint8_t *out, std::size_t size) {
    std::size_t i = 0, o = 0;
    while (i < n && o < size) {
        const int c = int8_t(in[i++]);
        if (c >= 0) {
            const std::size_t k = std::size_t(c) + 1;
            if (k > n - i || k > size - o) return false;
            std::memcpy(out + o, in + i, k);
            i += k;
            o += k;
        } else if (c != -128) {
            const std::size_t k = std::size_t(1 - c);
            if (i >= n || k > size - o) return false;
            std::memset(out + o, in[i++], k);
            o += k;
        }
    }
    return o == size;
}

// The merged image of a PSD (or PSB): its first two channels (a one-channel document: the same one
// twice) as codes. Null when it is not a map the reference editor’s Displace reads this way.
MapPtr decodeMap(const uint8_t *data, std::size_t size) {
    Reader r{data, size, 0, true};
    if (size < 26 || std::memcmp(data, "8BPS", 4)) return nullptr;
    r.at = 4;
    const unsigned version = unsigned(r.be(2));
    r.skip(6);
    const unsigned channels = unsigned(r.be(2));
    const uint64_t h = r.be(4), w = r.be(4);
    const unsigned depth = unsigned(r.be(2)), mode = unsigned(r.be(2));
    if (!r.ok || (version != 1 && version != 2) || !channels || channels > 56 || !w || !h || w > 300000 || h > 300000 ||
        w * h > (uint64_t(1) << 28))
        return nullptr;
    if (depth != 8 && depth != 16) return nullptr;
    // Grayscale, RGB, Multichannel, Duotone: channel values are the levels
    if (mode != 1 && mode != 3 && mode != 7 && mode != 8) return nullptr;
    r.skip(r.be(4));                      // colour mode data
    r.skip(r.be(4));                      // image resources
    r.skip(r.be(version == 2 ? 8 : 4));   // layers and masks
    const unsigned compression = unsigned(r.be(2));
    if (!r.ok || (compression != 0 && compression != 1)) return nullptr;
    const unsigned use = mode == 1 || mode == 8 || channels == 1 ? 1 : 2;
    const std::size_t bpp = depth / 8, row = std::size_t(w) * bpp;
    auto map = std::make_shared<Map>();
    map->data.resize(std::size_t(w) * h * 2);
    std::vector<uint8_t> line(row);
    bool ok = true;
    std::size_t offset = r.at;
    const std::size_t countBytes = version == 2 ? 4 : 2;
    if (compression == 1) {
        // row byte counts of every channel, then the rows
        const uint64_t rows = uint64_t(channels) * h;
        ok = rows * countBytes <= size - r.at;
        offset = ok ? r.at + std::size_t(rows * countBytes) : 0;
    }
    for (unsigned c = 0; ok && c < use; ++c)
        for (uint64_t y = 0; ok && y < h; ++y) {
            if (compression == 0) {
                const uint64_t at = uint64_t(r.at) + (uint64_t(c) * h + y) * row;
                ok = at + row <= size;
                if (ok) std::memcpy(line.data(), data + at, row);
            } else {
                Reader t{data, size, r.at + std::size_t((uint64_t(c) * h + y) * countBytes), true};
                const uint64_t n = t.be(unsigned(countBytes));
                ok = t.ok && n <= size - offset && unpack(data + offset, std::size_t(n), line.data(), row);
                offset += std::size_t(n);
            }
            for (uint64_t x = 0; ok && x < w; ++x) {
                double v = depth == 8 ? line[x] : double((line[2 * x] << 8) | line[2 * x + 1]);
                if (depth == 16) v = std::floor(v * 32768.0 / 65535.0 + 0.5);
                map->data[(y * w + x) * 2 + c] = float(v);
                if (use == 1) map->data[(y * w + x) * 2 + 1] = float(v);
            }
        }
    if (!ok) return nullptr;
    map->w = int(w);
    map->h = int(h);
    map->top = depth == 8 ? 255.0 : 32768.0;
    return map;
}

bool regularFile(const std::string &path, struct stat *st) { return ::stat(path.c_str(), st) == 0 && S_ISREG(st->st_mode); }

// The map in the file at path, read once while the file stays as it was. Null when it is not one.
MapPtr loadMap(const std::string &path) {
    struct stat st;
    if (path.empty() || !regularFile(path, &st) || uint64_t(st.st_size) > (uint64_t(1) << 31)) return nullptr;
    struct Entry {
        int64_t size, mtime, mtimeNs;
        MapPtr map;
    };
    static std::mutex lock;
    static std::map<std::string, Entry> cache;
    const int64_t size = st.st_size, mtime = oma_mtime_seconds(&st), mtimeNs = oma_mtime_nanoseconds(&st);
    {
        std::lock_guard<std::mutex> guard(lock);
        auto it = cache.find(path);
        if (it != cache.end() && it->second.size == size && it->second.mtime == mtime && it->second.mtimeNs == mtimeNs) return it->second.map;
    }
    std::ifstream in(path, std::ios::binary);
    std::vector<uint8_t> bytes(static_cast<std::size_t>(size));
    MapPtr map;
    if (in && in.read(reinterpret_cast<char *>(bytes.data()), std::streamsize(size))) map = decodeMap(bytes.data(), bytes.size());
    std::lock_guard<std::mutex> guard(lock);
    if (cache.size() > 64) cache.clear();
    cache[path] = Entry{size, mtime, mtimeNs, map};
    return map;
}

// ---- the map reference -----------------------------------------------------------------------

// UTF-16 (big- or little-endian) as UTF-8.
std::string utf16(const uint8_t *p, std::size_t units, bool big) {
    std::string out;
    for (std::size_t i = 0; i < units; ++i) {
        uint32_t c = big ? (p[2 * i] << 8) | p[2 * i + 1] : (p[2 * i + 1] << 8) | p[2 * i];
        if (c >= 0xd800 && c < 0xdc00 && i + 1 < units) {
            const uint32_t d = big ? (p[2 * i + 2] << 8) | p[2 * i + 3] : (p[2 * i + 3] << 8) | p[2 * i + 2];
            if (d >= 0xdc00 && d < 0xe000) {
                c = 0x10000 + ((c - 0xd800) << 10) + (d - 0xdc00);
                ++i;
            }
        }
        if (c < 0x80) out += char(c);
        else if (c < 0x800) { out += char(0xc0 | (c >> 6)); out += char(0x80 | (c & 0x3f)); }
        else if (c < 0x10000) { out += char(0xe0 | (c >> 12)); out += char(0x80 | ((c >> 6) & 0x3f)); out += char(0x80 | (c & 0x3f)); }
        else { out += char(0xf0 | (c >> 18)); out += char(0x80 | ((c >> 12) & 0x3f)); out += char(0x80 | ((c >> 6) & 0x3f)); out += char(0x80 | (c & 0x3f)); }
    }
    return out;
}

// The absolute path and the file name a Displace map reference records.
void reference(const std::string &type, const std::vector<uint8_t> &raw, std::string *path, std::string *name) {
    path->clear();
    name->clear();
    const uint8_t *d = raw.data();
    const std::size_t n = raw.size();
    if (type == "alis") {
        // classic alias record, version 2: the file's name, then tagged extras (18 the POSIX path
        // from the volume's root, 19 the volume's mount point, 14 the Unicode name)
        if (n < 150 || ((d[6] << 8) | d[7]) != 2) return;
        if (d[50] && d[50] <= 63) name->assign(reinterpret_cast<const char *>(d) + 51, d[50]);
        std::string posix, mount, unicode;
        bool hasPosix = false, hasMount = false, hasUnicode = false;
        std::size_t at = 150;
        while (at + 4 <= n) {
            const int16_t tag = int16_t((d[at] << 8) | d[at + 1]);
            const std::size_t len = std::size_t((d[at + 2] << 8) | d[at + 3]);
            at += 4;
            if (tag == -1 || len > n - at) break;
            if (tag == 18 && !hasPosix) {
                posix.assign(reinterpret_cast<const char *>(d) + at, strnlen(reinterpret_cast<const char *>(d) + at, len));
                hasPosix = true;
            } else if (tag == 19 && !hasMount) {
                mount.assign(reinterpret_cast<const char *>(d) + at, strnlen(reinterpret_cast<const char *>(d) + at, len));
                hasMount = true;
            } else if (tag == 14 && !hasUnicode && len >= 2) {
                const std::size_t units = std::size_t((d[at] << 8) | d[at + 1]);
                if (2 + units * 2 <= len) {
                    unicode = utf16(d + at + 2, units, true);
                    hasUnicode = true;
                }
            }
            at += len + (len & 1);
        }
        if (!unicode.empty()) *name = unicode;
        if (!posix.empty()) {
            if (posix[0] == '/') {
                *path = posix;
            } else {
                std::string base = mount.empty() ? std::string("/") : mount;
                while (base.size() > 1 && base.back() == '/') base.pop_back();
                std::size_t skip = 0;
                while (skip < posix.size() && posix[skip] == '/') ++skip;
                *path = base + (base.back() == '/' ? "" : "/") + posix.substr(skip);
            }
        }
    } else if (type == "Pth ") {
        // "txtu", a byte length and a character count (little-endian), UTF-16LE
        if (n < 12 || std::memcmp(d, "txtu", 4)) return;
        const std::size_t units = std::size_t(d[8]) | (std::size_t(d[9]) << 8) | (std::size_t(d[10]) << 16) | (std::size_t(d[11]) << 24);
        if (units > (n - 12) / 2) return;
        std::string s = utf16(d + 12, units, false);
        while (!s.empty() && s.back() == 0) s.pop_back();
        s = s.substr(0, std::strlen(s.c_str()));
        if (!s.empty()) {
            std::replace(s.begin(), s.end(), '\\', '/');
            *path = s;
            const std::size_t slash = s.rfind('/');
            *name = slash == std::string::npos ? s : s.substr(slash + 1);
        }
    }
    if (name->find('/') != std::string::npos || *name == "." || *name == "..") name->clear();
}

// The map this Displace draws with: at the stored absolute path, else by name in folder.
MapPtr findMap(const Descriptor &filter, const std::string &folder) {
    const DescriptorValue *ref = filter.find("DspF");
    if (!ref || ref->kind != DescriptorValue::Raw || (ref->type != "alis" && ref->type != "Pth ")) return nullptr;
    std::string path, name;
    reference(ref->type, ref->raw, &path, &name);
    if (!path.empty() && path[0] == '/')
        if (MapPtr map = loadMap(path)) return map;
    if (!name.empty() && !folder.empty()) return loadMap(folder + (folder.back() == '/' ? "" : "/") + name);
    return nullptr;
}

// ---- settings --------------------------------------------------------------------------------

struct Settings {
    int hscale = 10, vscale = 10, fit = DISPLACE_STRETCH, undefined = DISPLACE_WRAP;
    MapPtr map;
    const uint8_t *planes = nullptr;
    int width = 0, height = 0;

    // DspD is a little-endian height, width and RGB mode, two byte planes
    // and a zero word. Borrow the bytes for this call. Merely listing filters
    // must not expand a multi-megapixel map into two float planes.
    bool embedded(const DescriptorValue *value) {
        if (!value || value->kind != DescriptorValue::Raw || value->type != "tdta") return false;
        const auto &v = value->raw;
        if (v.size() < 12 || v[8] != 3 || v[9] || v[v.size()-2] || v.back()) return false;
        auto le32 = [&](int i) {
            return uint32_t(v[i]) | uint32_t(v[i+1]) << 8 | uint32_t(v[i+2]) << 16 | uint32_t(v[i+3]) << 24;
        };
        const uint32_t w = le32(4), h = le32(0);
        if (!w || !h || w > 300000 || h > 300000 || uint64_t(w)*h > kMaxPixels ||
            uint64_t(w)*h*2 + 12 != v.size()) return false;
        width = int(w);
        height = int(h);
        planes = v.data()+10;
        return true;
    }
    float sample(std::size_t i, int channel) const {
        return planes ? planes[i + std::size_t(channel)*width*height] : map->data[2*i+channel];
    }
};

bool parse(const Descriptor &item, const std::string &folder, Settings &s, std::string *why) {
    auto fail = [&](const char *reason) {
        if (why) *why = reason;
        return false;
    };
    const Descriptor *filter = item.child("Fltr");
    if (!filter || filter->classId != "Dspl") return fail("This Smart Filter cannot be drawn yet.");
    const std::string fit = filter->enumValue("DspM"), undefined = filter->enumValue("UndA");
    s.fit = fit == "Tile" ? DISPLACE_TILE : fit == "StrF" ? DISPLACE_STRETCH : -1;
    s.undefined = undefined == "RptE" ? DISPLACE_REPEAT : undefined == "WrpA" ? DISPLACE_WRAP : -1;
    if (s.fit < 0 || s.undefined < 0) return fail("This Displace's settings cannot be drawn.");
    for (const char *key : {"HrzS", "VrtS"})
        if (const auto *value = filter->find(key); value && !std::isfinite(value->number)) return fail("Invalid displacement scale.");
    s.hscale = int(CLAMP(filter->number("HrzS", 10), -999, 999));
    s.vscale = int(CLAMP(filter->number("VrtS", 10), -999, 999));
    if (filter->boolean("EmbF", false) || filter->find("DspD"))
        return s.embedded(filter->find("DspD")) || fail("The embedded displacement map is damaged or uses an unsupported format.");
    s.map = findMap(*filter, smart2::mapFolder(folder));
    if (!s.map) return fail("The displacement map is missing. The saved pixels are preserved.");
    s.width = s.map->w;
    s.height = s.map->h;
    return true;
}

// 16.16 fixed-point scale: pixels per map level, times 65536
int64_t scaleK(int scale) { return int64_t(std::floor(scale * 65536.0 / 100.0 + 0.5)); }

// Stretch to Fit: where frame pixel i reads a map of n samples, f the weight of the next one.
void stretchTap(int i, int size, int n, int *i0, double *f) {
    const double pos = double(i) * n / size;
    *i0 = int(std::floor(pos));
    const double t = pos - *i0;
    *f = t > 0 ? std::max(0.0, t - 1e-6) : 0.0;   // a hair under the fraction
    *i0 = CLAMP(*i0, 0, n - 1);
}

}  // namespace

bool smart2::displaceSupports(const Descriptor &item, const std::string &folder, std::string *why) {
    Settings s;
    return parse(item, folder, s, why);
}

bool smart2::runDisplace(const Descriptor &item, std::vector<float> &rgba, Rect &rect, const Rect &canvas, int depth, std::string *why,
                         const std::string &folder) {
    Settings s;
    if (!parse(item, folder, s, why)) return false;
    if (rect.empty()) return true;
    const bool known = !canvas.empty();
    // The output: the input's extent and the canvas; the frame: the canvas, else the input's extent.
    const Rect roi = known ? rect.united(canvas) : rect;
    const Rect frame = known ? canvas : rect;
    const std::size_t rn = std::size_t(roi.w) * roi.h, ns = std::size_t(frame.w) * frame.h;
    if (rn > kMaxPixels || ns > kMaxPixels) {
        if (why) *why = "This Smart Filter's area is too large to draw here.";
        return false;
    }
    // Outside the frame the input passes through (transparent past its own pixels).
    std::vector<float> out(rn * 4, 0.f);
    const Rect common = rect.intersected(roi);
    for (int y = common.y; y < common.y + common.h; ++y)
        std::memcpy(&out[(std::size_t(y - roi.y) * roi.w + std::size_t(common.x - roi.x)) * 4],
                    &rgba[(std::size_t(y - rect.y) * rect.w + std::size_t(common.x - rect.x)) * 4], std::size_t(common.w) * 4 * sizeof(float));
    const int mode = depth == 8 ? MODE_8 : depth == 16 ? MODE_16 : MODE_FLOAT;
    const double top = topOf(mode);
    const bool wrap = s.undefined == DISPLACE_WRAP;
    const int fw = frame.w, fh = frame.h;
    // The frame's pixels as premultiplied codes.
    std::vector<float> px(ns * 4, 0.f);
    const Rect inside = rect.intersected(frame);
    for (int y = inside.y; y < inside.y + inside.h; ++y)
        std::memcpy(&px[(std::size_t(y - frame.y) * fw + std::size_t(inside.x - frame.x)) * 4],
                    &rgba[(std::size_t(y - rect.y) * rect.w + std::size_t(inside.x - rect.x)) * 4], std::size_t(inside.w) * 4 * sizeof(float));
    for (std::size_t i = 0; i < ns; ++i) {
        float *p = &px[i * 4];
        for (int c = 0; c < 4; ++c)
            if (!std::isfinite(p[c])) p[c] = 0;
        const double a = code(p[3], mode);
        for (int c = 0; c < 3; ++c) {
            const double v = code(p[c], mode) * a / top;
            p[c] = float(mode == MODE_FLOAT ? v : std::floor(v + 0.5));
        }
        p[3] = float(a);
    }
    // The map at each frame pixel, in its own codes.
    const int mw = s.width, mh = s.height;
    std::vector<float> mx(ns), my(ns);
    const bool direct = s.fit == DISPLACE_TILE || (mw == fw && mh == fh);
    for (int y = 0; y < fh; ++y) {
        int r0 = 0;
        double fy = 0;
        if (!direct) stretchTap(y, fh, mh, &r0, &fy);
        const int r1 = std::min(r0 + 1, mh - 1);
        for (int x = 0; x < fw; ++x) {
            const std::size_t o = std::size_t(y) * fw + x;
            if (direct) {
                const std::size_t at = std::size_t(y % mh) * mw + std::size_t(x % mw);
                mx[o] = s.sample(at, 0);
                my[o] = s.sample(at, 1);
                continue;
            }
            int c0;
            double fx;
            stretchTap(x, fw, mw, &c0, &fx);
            const int c1 = std::min(c0 + 1, mw - 1);
            for (int k = 0; k < 2; ++k) {
                const double a = s.sample(std::size_t(r0)*mw+c0,k), b = s.sample(std::size_t(r0)*mw+c1,k);
                const double c = s.sample(std::size_t(r1)*mw+c0,k), d = s.sample(std::size_t(r1)*mw+c1,k);
                const double t = a + fx * (b - a), bo = c + fx * (d - c);
                const float value = float(std::floor(t + fy * (bo - t) + 0.5));
                if (k) my[o] = value;
                else mx[o] = value;
            }
        }
    }
    // map codes to levels: 8-bit as they are, 16-bit codes / 128
    const double unit = s.map && s.map->top > 255 ? 1.0 / 128.0 : 1.0;
    const int64_t kx = scaleK(s.hscale), ky = scaleK(s.vscale);
    auto ROUND = [&](double v) { return mode == MODE_FLOAT ? v : std::floor(v + 0.5); };
    auto PX = [&](int64_t xx, int64_t yy) { return &px[(std::size_t(yy) * fw + std::size_t(xx)) * 4]; };
    for (int y = 0; y < fh; ++y)
        for (int x = 0; x < fw; ++x) {
            const std::size_t o = std::size_t(y) * fw + x;
            const double dx = (mx[o] * unit - 128.0) * double(kx) / 65536.0;
            const double dy = (my[o] * unit - 128.0) * double(ky) / 65536.0;
            const double sx = x + dx, sy = y + dy;
            int64_t ix = int64_t(std::floor(sx)), iy = int64_t(std::floor(sy));
            const double fx = std::floor((sx - ix) * 1024.0) / 1024.0, fy = std::floor((sy - iy) * 1024.0) / 1024.0;
            int64_t ix1, iy1;
            if (wrap) {
                ix %= fw;
                if (ix < 0) ix += fw;
                iy %= fh;
                if (iy < 0) iy += fh;
                ix1 = std::min<int64_t>(ix + 1, fw - 1);
                iy1 = std::min<int64_t>(iy + 1, fh - 1);
            } else {
                ix1 = CLAMP(ix + 1, int64_t(0), int64_t(fw - 1));
                iy1 = CLAMP(iy + 1, int64_t(0), int64_t(fh - 1));
                ix = CLAMP(ix, int64_t(0), int64_t(fw - 1));
                iy = CLAMP(iy, int64_t(0), int64_t(fh - 1));
            }
            const float *a = PX(ix, iy), *b = PX(ix1, iy), *c = PX(ix, iy1), *d = PX(ix1, iy1);
            double res[4];
            for (int k = 0; k < 4; ++k) {
                const double t = ROUND(a[k] + fx * (b[k] - a[k]));
                const double bo = ROUND(c[k] + fx * (d[k] - c[k]));
                res[k] = ROUND(t + fy * (bo - t));
            }
            float *q = &out[(std::size_t(frame.y + y - roi.y) * roi.w + std::size_t(frame.x + x - roi.x)) * 4];
            const double alpha = CLAMP(res[3], 0.0, top);
            for (int k = 0; k < 3; ++k) {
                const double colour = alpha > 0 ? ROUND(res[k] * top / alpha) : 0.0;
                q[k] = float(CLAMP(colour, 0.0, top) / top);
            }
            q[3] = float(alpha / top);
        }
    rgba = std::move(out);
    rect = roi;
    return true;
}

}  // namespace oma::core::filters
