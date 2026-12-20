#include "psdwrite.h"
#include "../../psd/file-info.h"
#include "../scratcherror.h"
#include "artboardcanvas.h"
#include "psdoriginal.h"
#include "psbblocks.h"
#include "psdimport.h"
#include "nativecolour.h"
#include "hdrtone.h"
#include "layercolour.h"
#include "descriptor.h"
#include "filtereffects.h"
#include "../comps.h"
#include "../sha256.h"
#include "../text/textrecord.h"
#include "../text/typewrite.h"
#include "linked.h"
#include "vectormask.h"

#include <algorithm>

#include <glib.h>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <limits>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <lcms2.h>
#include <zlib.h>

namespace oma::core {

namespace {

// The most a four-byte length can say.
constexpr std::size_t kLength32 = std::numeric_limits<uint32_t>::max();

enum Mode { kBitmap = 0, kGrayscale = 1, kIndexed = 2, kRGB = 3, kCMYK = 4, kMultichannel = 7, kDuotone = 8, kLab = 9 };

class Out {
public:
    std::vector<uint8_t> bytes;
    void u8(uint32_t v) { bytes.push_back(uint8_t(v)); }
    void u16(uint32_t v) { u8(v >> 8); u8(v); }
    void u32(uint32_t v) { u16(v >> 16); u16(v & 0xffff); }
    void u64(uint64_t v) { u32(uint32_t(v >> 32)); u32(uint32_t(v)); }
    void f64(double v) { uint64_t bits; std::memcpy(&bits, &v, 8); u64(bits); }
    void i16(int v) { u16(uint32_t(uint16_t(int16_t(v)))); }
    void i32(int32_t v) { u32(uint32_t(v)); }
    void key(const char *k) { for (int i = 0; i < 4; ++i) u8(uint8_t(k[i])); }
    void append(const std::vector<uint8_t> &data) { bytes.insert(bytes.end(), data.begin(), data.end()); }
    void append(const uint8_t *data, std::size_t size) { bytes.insert(bytes.end(), data, data + size); }
    void pad(std::size_t from, std::size_t multiple) { while ((bytes.size() - from) % multiple) u8(0); }
    std::size_t size() const { return bytes.size(); }
    // A length field to fill in later.
    std::size_t reserve(bool wide) { const std::size_t at = bytes.size(); wide ? u64(0) : u32(0); return at; }
    void patch(std::size_t at, uint64_t value, bool wide) {
        const int n = wide ? 8 : 4;
        for (int i = 0; i < n; ++i) bytes[at + i] = uint8_t(value >> (8 * (n - 1 - i)));
    }
};

void blockHeader(Out &out, const char *key, bool big, std::size_t size) {
    const bool wide = big && psd::psbBlockLength(key) != psd::PsbLength::Four;
    out.key(wide ? "8B64" : "8BIM");
    out.key(key);
    if (wide) out.u64(size); else out.u32(uint32_t(size));
}

void packBits(const uint8_t *row, std::size_t n, std::vector<uint8_t> &out) {
    std::size_t i = 0;
    while (i < n) {
        std::size_t run = 1;
        while (i + run < n && run < 128 && row[i + run] == row[i]) ++run;
        if (run >= 3) {
            out.push_back(uint8_t(257 - run));
            out.push_back(row[i]);
            i += run;
            continue;
        }
        const std::size_t start = i;
        while (i < n && i - start < 128) {
            if (i + 2 < n && row[i] == row[i + 1] && row[i] == row[i + 2]) break;
            ++i;
        }
        out.push_back(uint8_t(i - start - 1));
        out.insert(out.end(), row + start, row + i);
    }
}

// Samples of one plane at the depth, big-endian, row-major.
void samples(const float *plane, std::size_t count, int depth, std::vector<uint8_t> &out) {
    for (std::size_t i = 0; i < count; ++i) {
        const float v = plane[i];
        if (depth == 8) {
            out[i] = uint8_t(std::lround(std::clamp(v, 0.f, 1.f) * 255.f));
        } else if (depth == 16) {
            const uint32_t s = uint32_t(std::lround(std::clamp(v, 0.f, 1.f) * 65535.f));
            out[i * 2] = uint8_t(s >> 8);
            out[i * 2 + 1] = uint8_t(s);
        } else {
            uint32_t bits;
            std::memcpy(&bits, &v, 4);
            for (int b = 0; b < 4; ++b) out[i * 4 + b] = uint8_t(bits >> (24 - 8 * b));
        }
    }
}

struct ChannelOut {
    int id;
    std::vector<uint8_t> data;
    // The settled document keeps unmodified source channels alive through publication.
    const std::vector<uint8_t> *retained = nullptr;
    const std::vector<uint8_t> &bytes() const { return retained ? *retained : data; }
};

// Each deep layer channel has an independent ZIP stream. Its address must
// be stable if the vector of encoded planes grows during a save.
class PredictedZip {
    z_stream stream{};
    uint8_t chunk[32768];
    std::vector<uint8_t> planar;
public:
    PredictedZip() { if (deflateInit(&stream, 6) != Z_OK) throw std::bad_alloc(); }
    ~PredictedZip() { deflateEnd(&stream); }
    PredictedZip(const PredictedZip &) = delete;
    PredictedZip &operator=(const PredictedZip &) = delete;

    void append(uint8_t *row, int w, int depth, bool last, std::vector<uint8_t> &bytes) {
        const std::size_t rowSize = std::size_t(w) * (depth / 8);
        if (depth == 16) {
            for (int x = w - 1; x > 0; --x) {
                const uint16_t v = uint16_t(row[2 * x] << 8 | row[2 * x + 1]), p = uint16_t(row[2 * x - 2] << 8 | row[2 * x - 1]);
                const uint16_t d = uint16_t(v - p);
                row[2 * x] = uint8_t(d >> 8);
                row[2 * x + 1] = uint8_t(d);
            }
        } else {
            planar.resize(rowSize);
            for (int x = 0; x < w; ++x)
                for (int b = 0; b < 4; ++b) planar[std::size_t(b) * w + x] = row[std::size_t(x) * 4 + b];
            for (std::size_t x = rowSize - 1; x > 0; --x) planar[x] = uint8_t(planar[x] - planar[x - 1]);
            std::memcpy(row, planar.data(), rowSize);
        }
        stream.next_in = row;
        stream.avail_in = uInt(rowSize);
        do {
            stream.next_out = chunk;
            stream.avail_out = sizeof chunk;
            const int rc = deflate(&stream, last ? Z_FINISH : Z_NO_FLUSH);
            if (rc != Z_OK && rc != Z_STREAM_END) throw std::bad_alloc();
            bytes.insert(bytes.end(), chunk, chunk + (sizeof chunk - stream.avail_out));
            if (rc == Z_STREAM_END) break;
        } while (last || stream.avail_in);
    }
};

// Encode rows while the corresponding tiles are resident. A merged image
// puts all PackBits row counts before the samples, split at publication.
class PackedPlane {
    int w, h, depth;
    std::size_t counter;
    std::unique_ptr<PredictedZip> zip;
    std::vector<uint8_t> raw;
public:
    std::vector<uint8_t> bytes;
    PackedPlane(int width, int height, int bits, bool big, bool layer = false)
        : w(width), h(height), depth(bits), counter(0), bytes(2, 0) {
        if (w <= 0 || h <= 0) return;
        raw.resize(std::size_t(w) * (depth / 8));
        if (layer && depth > 8) {
            bytes[1] = 3;
            zip = std::make_unique<PredictedZip>();
        } else if (depth == 8 && (big || w <= 32767)) {
            // A PSD layer can extend beyond the canvas. For a very wide
            // layer use raw rows rather than risk wrapping a 16-bit count.
            bytes[1] = 1;
            counter = big ? 4 : 2;
            bytes.resize(2 + counter * h);
        } else bytes.reserve(2 + raw.size() * h);
    }
    void append(int y, const float *values) {
        samples(values, w, depth, raw);
        if (zip) {
            zip->append(raw.data(), w, depth, y + 1 == h, bytes);
            if (y + 1 == h) zip.reset();
        } else if (counter) {
            const auto offset = bytes.size();
            packBits(raw.data(), raw.size(), bytes);
            const auto n = bytes.size() - offset;
            for (std::size_t b = 0; b < counter; ++b)
                bytes[2 + counter * y + b] = uint8_t(n >> (8 * (counter - b - 1)));
        } else bytes.insert(bytes.end(), raw.begin(), raw.end());
    }
};

std::vector<uint8_t> encodeChannel(const float *plane, int w, int h, int depth, bool big) {
    if (w <= 0 || h <= 0) return {0, 0};
    PackedPlane encoded(w, h, depth, big, true);
    for (int y = 0; y < h; ++y) encoded.append(y, plane + std::size_t(y) * w);
    return std::move(encoded.bytes);
}

// A null surface is a saved selection channel with zero coverage.
std::vector<PackedPlane> packPixels(const Surface *surface, int w, int h, int colours, bool alpha,
                                    int depth, bool big, bool *matte = nullptr, bool coverage = false) {
    const int count = colours + int(alpha);
    std::vector<PackedPlane> encoded;
    const bool layer = !matte && !coverage;
    for (int c = 0; c < count; ++c) encoded.emplace_back(w, h, depth, big, layer);
    if (w <= 0 || h <= 0) return encoded;
    const int rows = std::min({h, kTileSize, std::max(1, (32 << 20) / 16 / w)});
    std::vector<float> band(std::size_t(w) * rows * 4), plane(w);
    for (int top = 0; top < h; top += rows) {
        const int height = std::min(h - top, rows);
        if (surface) surface->read({0, top, w, height}, band.data());
        for (int y = 0; y < height; ++y) {
            const float *row = band.data() + std::size_t(y) * w * 4;
            for (int c = 0; c < count; ++c) {
                for (int x = 0; x < w; ++x) {
                    const float *pixel = row + std::size_t(x) * 4;
                    const float a = pixel[3];
                    if (c == colours) {
                        plane[x] = a;
                        if (matte && a < 1.f) *matte = true;
                    } else if (matte) {
                        // The integer layer cache clips straight samples before
                        // compositing. Negative channels cannot tint the matte.
                        const float colour = depth == 32 ? pixel[c] : std::clamp(pixel[c], 0.f, 1.f);
                        plane[x] = colour * a + (1.f - a);
                    } else if (coverage) plane[x] = std::clamp(pixel[c], 0.f, 1.f);
                    else plane[x] = pixel[c];
                }
                encoded[c].append(top + y, plane.data());
            }
        }
    }
    return encoded;
}

// An unchanged channel already contains the right colour or raw mask samples.
// Container changes only affect RLE row counters. Depth changes quantize those
// stored samples directly, without reapplying colour conversion or mask parameters.
bool retainedChannel(const PsdLayerSource::Channel &channel, int mode, int oldDepth, bool oldBig,
                     int depth, bool big, ChannelOut &encoded) {
    auto &out = encoded.data;
    if (oldDepth == depth && (oldBig == big || (channel.data.size() >= 2 &&
        (channel.data[0] != 0 || channel.data[1] != 1)))) {
        encoded.retained = &channel.data;
        return true;
    }
    const int64_t w = channel.width, h = channel.height;
    if (w <= 0 || h <= 0) { out = {0, 0}; return true; }
    if (w > std::numeric_limits<int>::max() || h > std::numeric_limits<int>::max() ||
        uint64_t(w) * uint64_t(h) > (uint64_t(1) << 28)) return false;
    std::vector<float> values(std::size_t(w) * std::size_t(h));
    const psd::Channel stored{channel.id, {channel.data.data(), channel.data.size()}};
    if (!psd::decodeChannelSamples(stored, w, h, oldDepth, oldBig, values.data())) return false;
    // Lab a/b use a 255-unit range at eight bits and a 256-unit range at sixteen.
    // Alpha and masks remain ordinary normalized coverage.
    if (mode == kLab && (channel.id == 1 || channel.id == 2) && oldDepth != depth)
        for (float &v : values)
            v = std::clamp(v * (oldDepth == 16 ? 256.f : 255.f) / (depth == 16 ? 256.f : 255.f), 0.f, 1.f);
    out = encodeChannel(values.data(), int(w), int(h), depth, big);
    return true;
}

struct Record {
    const Layer *layer = nullptr;   // null for a group's closing divider
    bool groupHead = false;
};

void collect(const std::vector<LayerPtr> &list, std::vector<Record> &out) {
    for (auto it = list.rbegin(); it != list.rend(); ++it) {
        const Layer &layer = **it;
        if (layer.derived) continue;
        if (layer.isGroup) {
            out.push_back({nullptr, false});
            collect(layer.children, out);
            out.push_back({&layer, true});
        } else {
            out.push_back({&layer, false});
        }
    }
}

std::vector<uint32_t> recordIdentifiers(const std::vector<Record> &records) {
    // Allocate real IDs in live-ID order. A duplicate can inherit its
    // original's lyid block, and a group divider can precede a new layer.
    // Neither should steal the layer's identity when the stack is reordered.
    std::vector<uint32_t> recordIds(records.size());
    std::vector<std::size_t> order;
    for (std::size_t r = 0; r < records.size(); ++r)
        if (records[r].layer) order.push_back(r);
    std::sort(order.begin(), order.end(), [&](auto a, auto b) {
        return records[a].layer->id < records[b].layer->id;
    });
    std::unordered_set<uint32_t> used;
    uint32_t next = 1;
    for (auto r : order) {
        const auto &source = records[r].layer->psd;
        if (!source) continue;
        for (const auto &b : source->blocks) {
            if (b.key != "lyid" || b.data.size() < 4) continue;
            const uint32_t id = uint32_t(b.data[0]) << 24 | uint32_t(b.data[1]) << 16 | uint32_t(b.data[2]) << 8 | b.data[3];
            if (id && used.insert(id).second) recordIds[r] = id;
            next = std::max(next, id + 1);
            break;
        }
    }
    for (auto r : order) {
        const int id = records[r].layer->id;
        if (!recordIds[r] && id > 0 && used.insert(uint32_t(id)).second) recordIds[r] = uint32_t(id);
    }
    const auto allocate = [&] {
        while (!next || used.count(next)) ++next;
        used.insert(next);
        return next++;
    };
    for (auto r : order)
        if (!recordIds[r]) recordIds[r] = allocate();
    for (auto &id : recordIds)
        if (!id) id = allocate(); // group dividers
    return recordIds;
}

// The interpreted records: rewritten from the live layer, never copied.
bool regenerated(const std::string &key) {
    static const char *keys[] = {"luni", "lsct", "lsdk", "iOpa", "clbl", "infx", "knko", "lspf", "lclr", "fxrp", "lmgm", "vmgm"};
    for (const char *k : keys)
        if (key == k) return true;
    return false;
}

// An artboard's block from its record: the descriptor it was read with, its bounds and background
// set again (unchanged ones come back byte for byte), or the reference editor’s layout for one made here.
std::vector<uint8_t> artboardBlock(const Artboard &board, const std::vector<uint8_t> *source) {
    using psd::Descriptor;
    using psd::DescriptorValue;
    std::shared_ptr<Descriptor> d;
    if (source && source->size() > 4) d = psd::parseDescriptor(source->data() + 4, source->size() - 4);
    const auto number = [](double v) {
        DescriptorValue value;
        value.kind = DescriptorValue::Double;
        value.number = v;
        return value;
    };
    const auto object = [](const char *classId, std::vector<std::pair<std::string, DescriptorValue>> items) {
        DescriptorValue value;
        value.kind = DescriptorValue::Object;
        value.object = std::make_shared<Descriptor>();
        value.object->classId = classId;
        value.object->items = std::move(items);
        return value;
    };
    const auto set = [](Descriptor &into, const char *key, const DescriptorValue &value) {
        for (auto &item : into.items)
            if (item.first == key) {
                // Keep the stored type and key form; only the value changes.
                if (item.second.kind == DescriptorValue::Integer || item.second.kind == DescriptorValue::LargeInteger) item.second.integer = int64_t(std::lround(value.number));
                else item.second.number = value.number;
                return;
            }
        into.items.emplace_back(key, value);
    };
    const Rect &r = board.rect;
    if (!d) {
        d = std::make_shared<Descriptor>();
        d->classId = "artboard";
        DescriptorValue guides;
        guides.kind = DescriptorValue::List;
        DescriptorValue preset;
        preset.kind = DescriptorValue::Text;
        preset.units = {0};
        DescriptorValue type;
        type.kind = DescriptorValue::Integer;
        d->items = {{"artboardRect", object("classFloatRect", {{"Top ", number(0)}, {"Left", number(0)}, {"Btom", number(0)}, {"Rght", number(0)}})},
                    {"guideIndeces", guides},
                    {"artboardPresetName", preset},
                    {"Clr ", object("RGBC", {{"Rd  ", number(255)}, {"Grn ", number(255)}, {"Bl  ", number(255)}})},
                    {"artboardBackgroundType", type}};
    }
    for (auto &item : d->items) {
        if (item.first == "artboardRect" && item.second.object) {
            Descriptor &rect = *item.second.object;
            set(rect, "Top ", number(r.y));
            set(rect, "Left", number(r.x));
            set(rect, "Btom", number(r.y + r.h));
            set(rect, "Rght", number(r.x + r.w));
        }
        // PSD keeps the colour with any background type; it is only drawn for 4.
        if (item.first == "Clr " && item.second.object && (board.background == 4 || !source)) {
            Descriptor &c = *item.second.object;
            const auto code = [&](double v) { return number(std::round(std::clamp(v, 0.0, 1.0) * 255.0 * 1e6) / 1e6); };
            const DescriptorValue red = code(board.red), green = code(board.green), blue = code(board.blue);
            // Unchanged components keep their stored value: a code read as 32.0 stays 32.0.
            const double stored[3] = {c.number("Rd  ", -1), c.number("Grn ", -1), c.number("Bl  ", -1)};
            const double wanted[3] = {red.number, green.number, blue.number};
            const char *keys[3] = {"Rd  ", "Grn ", "Bl  "};
            for (int i = 0; i < 3; ++i)
                if (std::abs(stored[i] - wanted[i]) > 1e-6) set(c, keys[i], number(wanted[i]));
        }
    }
    {
        DescriptorValue type;
        type.kind = DescriptorValue::Integer;
        type.integer = board.background;
        type.number = board.background;
        set(*d, "artboardBackgroundType", type);
    }
    std::vector<uint8_t> out = {0, 0, 0, 16};
    const std::vector<uint8_t> body = psd::writeDescriptor(*d);
    out.insert(out.end(), body.begin(), body.end());
    return out;
}

// A tagged block. Its length counts the zeros padding it to four bytes, as The reference writer writes it.
void block(Out &out, const char *key, const std::vector<uint8_t> &data, bool big) {
    const std::size_t padded = (data.size() + 3) & ~std::size_t(3);
    blockHeader(out, key, big, padded);
    out.append(data);
    for (std::size_t i = data.size(); i < padded; ++i) out.u8(0);
}

std::vector<uint8_t> unicodeName(const std::string &utf8, bool terminate) {
    std::vector<uint16_t> units;
    for (std::size_t i = 0; i < utf8.size();) {
        const uint8_t c = uint8_t(utf8[i]);
        uint32_t code = c;
        int extra = 0;
        if (c >= 0xF0) { code = c & 7; extra = 3; }
        else if (c >= 0xE0) { code = c & 15; extra = 2; }
        else if (c >= 0xC0) { code = c & 31; extra = 1; }
        ++i;
        for (int k = 0; k < extra && i < utf8.size(); ++k, ++i) code = code << 6 | (uint8_t(utf8[i]) & 63);
        if (code >= 0x10000) {
            code -= 0x10000;
            units.push_back(uint16_t(0xD800 + (code >> 10)));
            units.push_back(uint16_t(0xDC00 + (code & 0x3ff)));
        } else {
            units.push_back(uint16_t(code));
        }
    }
    if (terminate) units.push_back(0);
    Out out;
    out.u32(uint32_t(units.size()));
    for (uint16_t u : units) out.u16(u);
    return out.bytes;
}

std::string pascalName(const std::string &utf8) {
    std::string out;
    for (char c : utf8) out += (uint8_t(c) < 0x80 && uint8_t(c) >= 0x20) ? c : (uint8_t(c) >= 0xC0 ? '?' : (uint8_t(c) < 0x80 ? '?' : '\0'));
    out.erase(std::remove(out.begin(), out.end(), '\0'), out.end());
    if (out.size() > 255) out.resize(255);
    return out;
}

// A CMYK or Lab document's colours back to its own mode: the encoded RGB it opened as (sRGB)
// through its CMYK profile or into Lab, perceptual, the reverse of the import's conversion
// (psdimport.cpp). Planes come out as stored: CMYK as 1 - ink; Lab as L / 100, (a + 128) / 255,
// (b + 128) / 255.
class ModeWriter {
public:
    ModeWriter(int mode, int depth, const std::vector<uint8_t> &icc) : m_lab(mode == 9), m_labScale(depth == 16 ? 256.f : 255.f) {
        cmsHPROFILE to = nullptr;
        if (m_lab) {
            to = cmsCreateLab4Profile(nullptr);
        } else if (!icc.empty()) {
            to = cmsOpenProfileFromMem(icc.data(), cmsUInt32Number(icc.size()));
            if (to && cmsGetColorSpace(to) != cmsSigCmykData) {
                cmsCloseProfile(to);
                to = nullptr;
            }
        }
        if (!to) { m_untagged = !m_lab && icc.empty(); return; }
        cmsHPROFILE from = cmsCreate_sRGBProfile();
        m_transform = cmsCreateTransform(from, TYPE_RGB_FLT, to, m_lab ? TYPE_Lab_FLT : TYPE_CMYK_FLT, INTENT_PERCEPTUAL, 0);
        cmsCloseProfile(from);
        cmsCloseProfile(to);
    }
    ~ModeWriter() { if (m_transform) cmsDeleteTransform(m_transform); }
    bool ready() const { return m_transform || m_untagged; }
    // Move a stored Lab a/b sample between the reference editor’s 8- and 16-bit conventions.
    float fromStored(float sample, int c, int sourceDepth) const {
        return m_lab && c ? std::clamp(sample * (sourceDepth == 16 ? 256.f : 255.f) / m_labScale, 0.f, 1.f) : sample;
    }
    int colours() const { return m_lab ? 3 : 4; }
    void convert(const float *rgb, float *planes) const {
        const float in[3] = {std::clamp(rgb[0], 0.f, 1.f), std::clamp(rgb[1], 0.f, 1.f), std::clamp(rgb[2], 0.f, 1.f)};
        if (m_untagged) {
            // Inverse of the reader's unprofiled RGB = (1 - CMY) * (1 - K).
            // Original separations on unchanged pixels supersede this approximation.
            planes[3] = std::max({in[0], in[1], in[2]});
            for (int c = 0; c < 3; ++c) planes[c] = planes[3] > 0 ? in[c] / planes[3] : 1.f;
            return;
        }
        float out[4];
        cmsDoTransform(m_transform, in, out, 1);
        if (m_lab) {
            planes[0] = std::clamp(out[0] / 100.f, 0.f, 1.f);
            planes[1] = std::clamp((out[1] + 128.f) / m_labScale, 0.f, 1.f);
            planes[2] = std::clamp((out[2] + 128.f) / m_labScale, 0.f, 1.f);
        } else {
            for (int c = 0; c < 4; ++c) planes[c] = 1.f - std::clamp(out[c] / 100.f, 0.f, 1.f);
        }
    }
private:
    bool m_lab = false, m_untagged = false;
    float m_labScale;
    cmsHTRANSFORM m_transform = nullptr;
};

// The planes of a surface region: colours (1 or 3, or a CMYK or Lab document's through native)
// and alpha, at its own size.
// Every sample exactly zero (a NaN or a negative zero's sign does not count as clear), as a new
// layer nothing was painted on: PSD stores such a layer as an empty rect with empty channels.
bool clear(const Surface &surface) {
    std::vector<float> samples;
    for (int row = 0; row < surface.rows(); ++row)
        for (int column = 0; column < surface.columns(); ++column) {
            const Tile *tile = surface.tile(column, row);
            if (!tile) continue;
            const Rect r = surface.tileRect(column, row);
            samples.resize(std::size_t(r.w) * std::size_t(r.h) * 4);
            surface.read(r, samples.data());
            for (float v : samples)
                if (!(v == 0.f) || std::signbit(v)) return false;
        }
    return true;
}

void planes(const Surface &surface, int colours, std::vector<std::vector<float>> &out, const ModeWriter *native = nullptr) {
    const int w = surface.width(), h = surface.height();
    std::vector<float> rgba(std::size_t(w) * 4);
    out.resize(std::size_t(colours) + 1);
    for (auto &plane : out) plane.resize(std::size_t(w) * h);
    for (int y = 0; y < h; ++y) {
        surface.read({0, y, w, 1}, rgba.data());
        for (int x = 0; x < w; ++x) {
            const auto i = std::size_t(y) * w + x;
            const float *pixel = rgba.data() + std::size_t(x) * 4;
            float p[4];
            if (native) native->convert(pixel, p);
            for (int c = 0; c < colours; ++c) out[c][i] = native ? p[c] : pixel[c];
            out[colours][i] = pixel[3];
        }
    }
}

// Moving a linked mask leaves its stored samples, feather and density intact.
// The editable coverage may already include those parameters, so rebuilding a
// channel from that coverage would lose the original mask.
bool reusableMask(const MaskPtr &mask, const MaskPtr &original) {
    if (mask == original) return true;
    return mask && original && mask->pixels.sharesAllTiles(original->pixels) &&
           mask->outside == original->outside && mask->density == original->density &&
           mask->disabled == original->disabled && mask->linked == original->linked &&
           mask->fromVector == original->fromVector && mask->derived == original->derived;
}

void translateMaskRect(std::vector<uint8_t> &section, std::size_t offset, const MaskPtr &mask, const MaskPtr &original) {
    if (!mask || !original || mask == original || section.size() < offset + 16) return;
    for (int k = 0; k < 4; ++k) {
        const int64_t delta = k % 2 ? int64_t(mask->x) - original->x : int64_t(mask->y) - original->y;
        uint8_t *p = section.data() + offset + 4 * k;
        const uint32_t old = uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
        const uint32_t v = old + uint32_t(delta);
        for (int b = 0; b < 4; ++b) p[b] = uint8_t(v >> (24 - 8 * b));
    }
}

const LayerMask *savedMask(const Layer &layer) {
    for (const MaskPtr &mask : {layer.mask, layer.secondMask})
        if (mask && !mask->fromVector && !mask->derived) return mask.get();
    return nullptr;
}

// On reopen PSD adjustments and effects are evaluated at the file's
// precision. Rebuild just those renderers on a copy, leaving both the live
// document and the editable records that go into the file untouched.
void preparePreviewLayer(const DocumentState &view, LayerPtr &input, AdjustmentContext context) {
    if (!input->isGroup && !input->isAdjustment && !input->style) return;
    auto layer = std::make_shared<Layer>(*input);
    for (auto &child : layer->children) preparePreviewLayer(view, child, context);
    if (layer->isAdjustment && layer->psd) {
        for (const auto &b : layer->psd->blocks)
            if (b.key == "CgEd") {
                context.contentGenerator = b.data.data();
                context.contentGeneratorSize = b.data.size();
                break;
            }
        for (const auto &b : layer->psd->blocks)
            if (isAdjustmentKey(b.key.c_str())) {
                layer->adjustment = makeAdjustment(b.key.c_str(), b.data.data(), b.data.size(), context);
                break;
            }
    }
    if (layer->style && layer->effects)
        layer->style = renderLayerEffects(view, *layer, *layer->effects);
    input = std::move(layer);
}

}  // namespace

std::map<int, uint32_t> psdLayerIds(const DocumentState &state) {
    std::vector<Record> records;
    collect(state.layers, records);
    const auto ids = recordIdentifiers(records);
    std::map<int, uint32_t> result;
    for (std::size_t i = 0; i < records.size(); ++i)
        if (records[i].layer) result.emplace(records[i].layer->id, ids[i]);
    return result;
}

// A shmd block (metadata items) with its cmls item replaced by record, or dropped when record is
// empty; the other items as they were.
static std::vector<uint8_t> metadataWithComps(const std::vector<uint8_t> &shmd, const std::vector<uint8_t> &record) {
    const auto be32 = [](const uint8_t *q) { return uint32_t(q[0]) << 24 | uint32_t(q[1]) << 16 | uint32_t(q[2]) << 8 | q[3]; };
    std::vector<std::vector<uint8_t>> items;
    if (shmd.size() >= 4) {
        const uint8_t *p = shmd.data() + 4, *end = shmd.data() + shmd.size();
        const uint32_t count = be32(shmd.data());
        for (uint32_t i = 0; i < count && end - p >= 16; ++i) {
            const uint32_t length = be32(p + 12);
            if (length > uint32_t(end - p - 16)) break;
            if (std::memcmp(p + 4, "cmls", 4)) items.emplace_back(p, p + 16 + length);
            p += 16 + length;
        }
    }
    if (!record.empty()) {
        Out item;
        item.key("8BIM");
        item.key("cmls");
        item.u8(0);
        item.u8(0);
        item.u16(0);
        std::vector<uint8_t> data = record;
        while (data.size() % 4) data.push_back(0);
        item.u32(uint32_t(data.size()));
        item.append(data);
        items.push_back(item.bytes);
    }
    Out out;
    out.u32(uint32_t(items.size()));
    for (const auto &item : items) out.append(item);
    return out.bytes;
}

int psdDepth(const DocumentState &state) {
    if (state.psd) return state.psd->depth == 1 ? 8 : state.psd->depth;
    return state.compositeLevels == 255 ? 8 : state.compositeLevels == 32768 ? 16 : 32;
}

const char kTextCompositionError[] =
    "This text cannot be kept editable in the layered file, and saving it as pixels would change its colours. Merge a copy of the text with its background before saving.";

bool psdGrayHasColour(const DocumentState &state) {
    bool colour = false;
    forEachLayer(state, [&](const Layer &layer) {
        if (colour || (layer.psd && layer.pixels.sharesAllTiles(layer.psd->pixels))) return;
        const auto &surface = layer.pixels;
        for (int ty = 0; ty < surface.rows(); ++ty) {
            for (int tx = 0; tx < surface.columns(); ++tx) {
                const auto *tile = surface.tile(tx, ty);
                if (!tile) continue;
                const auto different = [](const float *p) { return p[0] != p[1] || p[0] != p[2]; };
                if (tile->isSolid()) colour = different(tile->solid().data());
                else {
                    const TilePin pin(tile);
                    const Rect r = surface.tileRect(tx, ty);
                    for (int y = 0; y < r.h && !colour; ++y)
                        for (int x = 0; x < r.w && !colour; ++x)
                            colour = different(pin.samples() + (std::size_t(y) * kTileSize + x) * 4);
                }
                if (colour) return;
            }
        }
    });
    return colour;
}

bool writePsd(const DocumentState &live, const std::string &path, const PsdWriteOptions &options, std::string *error) try {
    // Edits since the last comp action are the Last Document State the file records.
    DocumentState settled = live;
    if (compsPending(settled)) settleLastState(settled);
    const auto canvas = boards::prepare(settled, !options.publicExport, options.big);
    const DocumentState &state = settled;
    const bool big = options.big;
    const auto fail = [&](const char *why) { if (error) *error = why; return false; };
    const PsdDocumentSource *source = state.psd.get();
    int mode = source ? source->mode : kRGB;
    // The working writer expands one-bit pixels to gray. Make that decision
    // before checking for an RGB target or colour added during editing.
    if (mode == kBitmap) mode = kGrayscale;
    const bool rgbProfile = options.icc && options.icc->size() >= 20 && !std::memcmp(options.icc->data() + 16, "RGB ", 4);
    const bool promoted = mode == kMultichannel || ((mode == kCMYK || mode == kLab) && rgbProfile) ||
                          (mode == kGrayscale && (rgbProfile || psdGrayHasColour(state))) ||
                          (mode == kDuotone && !state.encoding->isDuotone() && rgbProfile);
    if (promoted) mode = kRGB;
    // CMYK and Lab go back to their own mode (CMYK through the document's own CMYK profile).
    const int depth = options.depth == 8 || options.depth == 16 || options.depth == 32 ? options.depth : psdDepth(state);
    std::unique_ptr<ModeWriter> native;
    if (mode == kCMYK || mode == kLab) {
        std::vector<uint8_t> icc;
        for (const auto &r : source->resources)
            if (r.id == 1039) icc = r.data;
        if (icc.empty())
            if (const auto *assumed = nativecolour::assumption(state)) icc = *assumed;
        native = std::make_unique<ModeWriter>(mode, depth, icc);
        if (!native->ready()) return fail("The CMYK profile in this document could not be used.");
        if (options.depth == 32 || (options.depth == 0 && psdDepth(state) == 32)) return fail("CMYK and Lab documents save at 8 or 16 bits.");
    }
    if (mode == kIndexed) mode = kRGB;
    const int colours = native ? native->colours() : mode == kRGB ? 3 : 1;
    const int w = state.width, h = state.height;
    if (w < 1 || h < 1) return fail("The document has no size.");
    if (!big && (w > 30000 || h > 30000)) return fail("Larger than 30000 pixels: save it as PSB.");

    // The composite, which also says whether the document has transparency.
    std::vector<std::vector<float>> merged;
    std::vector<PackedPlane> preview;
    std::vector<uint8_t> thumbnail;
    bool transparent = false;
    {
        Surface composite(w, h);
        if (!native && options.publicExport && depth != psdDepth(state)) {
            const auto *icc = options.icc;
            if (!icc && source && !promoted)
                for (const auto &r : source->resources)
                    if (r.id == 1039) { icc = &r.data; break; }
            DocumentState view = state;
            view.compositeLevels = depth == 8 ? 255 : depth == 16 ? 32768 : 0;
            AdjustmentContext context;
            context.depth = depth;
            context.gray = mode == kGrayscale || mode == kDuotone;
            if (icc) {
                context.icc = icc->data();
                context.iccSize = icc->size();
            }
            for (auto &layer : view.layers) preparePreviewLayer(view, layer, context);
            compositeInto(view, {0, 0, w, h}, composite);
        } else {
            compositeInto(state, {0, 0, w, h}, composite);
        }
        if (options.renderThumbnail && state.encoding)
            thumbnail = options.renderThumbnail(composite, *state.encoding);
        if (native) {
            // The native layer pass below can still override individual separations.
            planes(composite, colours, merged, native.get());
            for (float a : merged[colours]) transparent = transparent || a < 1.f;
        } else {
            preview = packPixels(&composite, w, h, colours, true, depth, big, &transparent);
            if (!transparent) preview.pop_back();
        }
    }
    // Saved channels follow the colours and the transparency, at most 56 channels in all.
    const std::size_t saved = std::min<std::size_t>(state.channels.size(), std::size_t(56 - colours - (transparent ? 1 : 0)));

    Out out;
    out.key("8BPS");
    out.u16(big ? 2 : 1);
    for (int i = 0; i < 6; ++i) out.u8(0);
    out.u16(uint32_t(colours + (transparent ? 1 : 0) + int(saved)));
    out.u32(uint32_t(h));
    out.u32(uint32_t(w));
    out.u16(uint32_t(depth));
    out.u16(uint32_t(mode));

    // A 32-bit PSD without HDR toning data is refused by the reference editor, even as an
    // embedded Smart Object. Keep imported settings and supply Linear for a new file.
    if (source && ((mode == kDuotone && source->mode == kDuotone) ||
                   (depth == 32 && source->depth == 32 && mode == source->mode && !source->colourModeData.empty()))) {
        out.u32(uint32_t(source->colourModeData.size()));
        out.append(source->colourModeData);
    } else if (depth == 32) {
        out.u32(sizeof oma_psd_neutral_hdr_toning);
        out.append(oma_psd_neutral_hdr_toning, sizeof oma_psd_neutral_hdr_toning);
    } else {
        out.u32(0);
    }

    // Layers, bottom first, each group closed by a divider below its children.
    std::vector<Record> records;
    collect(state.layers, records);
    const auto recordIds = recordIdentifiers(records);

    // Image resources: the file's own, less those describing its layers (PSD rebuilds them)
    // and its thumbnails; the resolution is the document's.
    {
        const std::size_t at = out.reserve(false), start = out.size();
        const auto resource = [&](uint16_t id, const std::string &name, const std::vector<uint8_t> &data) {
            out.key("8BIM");
            out.u16(id);
            const std::string n = name.substr(0, 255);
            out.u8(uint32_t(n.size()));
            out.append(reinterpret_cast<const uint8_t *>(n.data()), n.size());
            if ((n.size() + 1) % 2) out.u8(0);
            out.u32(uint32_t(data.size()));
            out.append(data);
            if (data.size() % 2) out.u8(0);
        };
        Out resolution;
        for (double r : {state.xResolution, state.yResolution}) {
            resolution.u32(uint32_t(std::lround(std::clamp(r, 1.0, 30000.0) * 65536.0)));
            resolution.u16(1);
            resolution.u16(1);
        }
        bool wroteResolution = false;
        static constexpr char sourceIccMarker[24] = "OmaImage-source-icc-v1";
        // Dropped and rebuilt: the channel descriptions (alpha names, display, identifiers) follow
        // the channels this save writes.
        static const uint16_t dropped[] = {1024, 1026, 1033, 1036, 1069, 1072, 1073, 1006, 1007, 1045, 1053, 1077};
        if (source)
            for (const auto &r : source->resources) {
                if (std::find(std::begin(dropped), std::end(dropped), r.id) != std::end(dropped)) continue;
                if ((r.id == 1046 || r.id == 1047) && source->mode == kIndexed && mode != kIndexed) continue;  // palette size/transparency
                if (r.id == 1066 && source->mode == kDuotone && mode != kDuotone) continue;
                if (r.id == 1005) {
                    resource(1005, r.name, resolution.bytes);
                    wroteResolution = true;
                    continue;
                }
                if (r.id == 1039 && (options.icc || promoted)) continue;
                if (r.id == 1060) continue;   // the document's live XMP, below
                if (options.filteredXmp) {
                    if (oma_psd_file_info_resource(r.id)) continue;
                    // The working colour contract includes a local configuration path.
                    if (r.id == 4997 && r.data.size() >= 24 &&
                        !std::memcmp(r.data.data(), "OmaImage-colour-v1", 18)) continue;
                }
                if (r.id == 1037 || r.id == 1049) continue;   // the global light, below
                if (r.id == 1065 && state.comps) continue;     // the layer comps, below
                if (r.id == 1032) continue;                    // the guides, below
                if (r.id == 1025 || (r.id >= 2000 && r.id <= 2997)) continue;   // the paths, below
                if (r.id == 4997 && !state.colourMetadata.empty()) continue;      // the colour contract, below
                if (r.id == 4998 && state.sourceIcc && r.data.size() > sizeof sourceIccMarker &&
                    !std::memcmp(r.data.data(), sourceIccMarker, sizeof sourceIccMarker)) continue;
                resource(r.id, r.name, r.data);
            }
        const auto &xmp = options.filteredXmp ? *options.filteredXmp : state.xmp;
        if (!xmp.empty()) resource(1060, "", std::vector<uint8_t>(xmp.begin(), xmp.end()));
        if (state.comps) resource(1065, "", writeCompList(*state.comps));
        if (state.guideResource || !state.guides.empty()) {
            Out guides;
            guides.u32(1);
            guides.u32(state.guideGridV);
            guides.u32(state.guideGridH);
            guides.u32(uint32_t(state.guides.size()));
            for (const Guide &g : state.guides) {
                guides.u32(uint32_t(g.units));
                guides.u8(g.vertical ? 0 : 1);
            }
            resource(1032, "", guides.bytes);
        }
        if (!options.filteredXmp && !state.colourMetadata.empty()) {
            std::vector<uint8_t> contract(24, 0);
            std::memcpy(contract.data(), "OmaImage-colour-v1", 18);
            contract.insert(contract.end(), state.colourMetadata.begin(), state.colourMetadata.end());
            contract.push_back(0);
            resource(4997, "", contract);
        }
        if (state.sourceIcc && !options.publicExport) {
            std::vector<uint8_t> data(sourceIccMarker, sourceIccMarker + sizeof sourceIccMarker);
            data.insert(data.end(), state.sourceIcc->begin(), state.sourceIcc->end());
            resource(4998, "", data);
        }
        // The Paths panel in its order: saved paths numbered from 2000, the Work Path as 1025.
        {
            uint16_t next = 2000;
            for (const auto &p : state.paths) {
                if (p->work) resource(1025, "", p->records);
                else if (next <= 2997) resource(next++, p->name, p->records);
            }
        }
        for (auto [id, degrees] : {std::pair{uint16_t(1037), state.globalAngle}, std::pair{uint16_t(1049), state.globalAltitude}}) {
            Out light;
            light.i32(int32_t(std::lround(degrees)));
            resource(id, "", light.bytes);
        }
        if (!wroteResolution) resource(1005, "", resolution.bytes);
        // 1024 includes group dividers in its index. 1069 instead refers
        // to final, unique layer IDs. A zero count explicitly selects none.
        std::unordered_map<int, std::size_t> positions;
        for (std::size_t r = 0; r < records.size(); ++r)
            if (records[r].layer) positions.emplace(records[r].layer->id, r);
        std::vector<std::size_t> selected;
        for (int id : state.selected) {
            auto it = positions.find(id);
            if (it == positions.end()) continue;
            selected.push_back(it->second);
            positions.erase(it);
        }
        if (selected.size() > 65535) return fail("Too many selected layers for a PSD or PSB file.");
        if (!selected.empty() && selected.front() < 65536) {
            Out target;
            target.u16(uint32_t(selected.front()));
            resource(1024, "", target.bytes);
        }
        Out selection;
        selection.u16(uint32_t(selected.size()));
        for (auto r : selected) selection.u32(recordIds[r]);
        resource(1069, "", selection.bytes);
        // Every extra channel has an entry in each, the transparency first, as The reference writer writes them.
        if (transparent || saved) {
            Out pascalString, unicode, display, identifiers;
            display.u32(1);
            uint32_t nextIdentifier = 2;
            for (std::size_t i = 0; i < saved; ++i) nextIdentifier = std::max(nextIdentifier, state.channels[i]->psdIdentifier);
            std::vector<uint32_t> used;
            const auto describe = [&](const std::string &name, uint16_t space, const uint16_t *colour, int opacity, int kind,
                                      uint32_t identifier) {
                std::string latin;
                for (char c : name) latin += (uint8_t(c) < 0x80) ? c : '?';
                latin = latin.substr(0, 255);
                pascalString.u8(uint32_t(latin.size()));
                pascalString.append(reinterpret_cast<const uint8_t *>(latin.data()), latin.size());
                unicode.append(unicodeName(name, true));
                display.u16(space);
                for (int k = 0; k < 4; ++k) display.u16(colour[k]);
                display.u16(uint32_t(std::clamp(opacity, 0, 100)));
                display.u8(uint32_t(kind));
                identifiers.u32(identifier);
            };
            static const uint16_t red[4] = {0xffff, 0, 0, 0};
            if (transparent) describe("Transparency", 0, red, 100, 1, 0);
            for (std::size_t i = 0; i < saved; ++i) {
                const SavedChannel &c = *state.channels[i];
                // Kept from the file it came from unless another channel already has it.
                uint32_t identifier = c.psdIdentifier;
                if (!identifier || std::find(used.begin(), used.end(), identifier) != used.end()) identifier = ++nextIdentifier;
                used.push_back(identifier);
                // A live Quick Mask is kept as the channel PSD shows it as.
                describe(state.quickMask && i == 0 ? std::string("Quick Mask") : c.name, c.colourSpace, c.colour, c.opacity, c.kind, identifier);
            }
            resource(1006, "", pascalString.bytes);
            resource(1045, "", unicode.bytes);
            resource(1053, "", identifiers.bytes);
            resource(1077, "", display.bytes);
        }
        if (!thumbnail.empty()) resource(1036, "", thumbnail);
        if (options.icc && !options.icc->empty() && (!promoted || rgbProfile)) resource(1039, "", *options.icc);
        else if (((!options.icc && !source) || promoted) && state.encoding) {
            // A document made here: a profile saying how it blends (linear or sRGB light).
            const std::vector<uint8_t> describing = state.encoding->describingProfile();
            if (!describing.empty()) resource(1039, "", describing);
        }
        // This length has four bytes in a PSB too.
        if (out.size() - start > kLength32) return fail("The document's metadata is larger than a PSD or PSB file can hold.");
        out.patch(at, out.size() - start, false);
    }

    // The legacy lrFX record copies each effect's angle as it was written; once the document's
    // light has moved from what the file held, the copy is stale and only the modern record goes back.
    bool lightMoved = false;
    if (state.psd)
        for (const auto &r : state.psd->resources)
            if ((r.id == 1037 || r.id == 1049) && r.data.size() >= 4) {
                const int32_t held = int32_t(uint32_t(r.data[0]) << 24 | uint32_t(r.data[1]) << 16 | uint32_t(r.data[2]) << 8 | r.data[3]);
                lightMoved = lightMoved || held != int32_t(std::lround(r.id == 1037 ? state.globalAngle : state.globalAltitude));
            }
    // Text written as PSD type extends the document's Txt2 table, or starts one.
    textlayer::TypeTable typeTable;
    bool typeTableReady = true;
    if (state.psd)
        for (const auto &g : state.psd->globals)
            if (g.key == "Txt2") typeTableReady = typeTable.begin(g.data.data(), g.data.size());
    // Editing only a plain run can create the first table. It must still
    // describe the scripts on layers whose original records we keep.
    if (state.psd && typeTableReady && !typeTable.fromDocument()) {
        if (const auto *record = textlayer::recordSettings(state); record && !record->usualProportions())
            typeTableReady = typeTable.admit(record->proportions);
    }
    const char *editable = std::getenv("OMA_PSD_EDITABLE_TEXT");
    const bool writeTypeRecords = typeTableReady && !(editable && !std::strcmp(editable, "0"));
    Out info;
    // The count is sixteen bits, signed, in both formats.
    if (records.size() > 32767) return fail("More layers and groups than a PSD or PSB file can hold.");
    info.i16(transparent ? -int(records.size()) : int(records.size()));
    std::vector<std::vector<ChannelOut>> channelData(records.size());
    for (std::size_t r = 0; r < records.size(); ++r) {
        const Record &record = records[r];
        const Layer *layer = record.layer;
        const PsdLayerSource *saved = layer ? layer->psd.get() : nullptr;
        std::vector<ChannelOut> &channels = channelData[r];
        int32_t top = 0, left = 0, bottom = 0, right = 0;
        std::vector<uint8_t> maskSection;
        // the reference editor’s Background: the bottom record, opaque, with no transparency channel.
        const bool background = r == 0 && layer && !layer->isGroup && layer->isBackground;
        bool savedOpaque = saved != nullptr;
        if (saved)
            for (const auto &c : saved->channels) savedOpaque = savedOpaque && c.id != -1;
        // The same pixels, perhaps moved: their stored channels still hold them, at the new place.
        // A translated paragraph keeps the bounds of its saved ink, even when
        // its editable frame is taller. For moved point type The reference writer writes
        // the measured raster including transparent ascent and bearing margins.
        const bool same = layer && saved && saved->mode == mode && !promoted && !layer->isGroup &&
                          (!saved->refreshedFill || depth == saved->depth) &&
                          std::any_of(saved->channels.begin(), saved->channels.end(), [](const auto &c) { return c.id == 0; }) && layer->pixels.sharesAllTiles(saved->pixels) &&
                          savedOpaque == background &&
                          (!layer->text || (layer->text->boxFixed && layer->text->sourceRecord) ||
                           (layer->x == saved->pixelsX && layer->y == saved->pixelsY));
        const bool sameMasks = layer && saved && saved->depth > 0 && reusableMask(layer->mask, saved->mask) &&
                               reusableMask(layer->secondMask, saved->secondMask);
        if (sameMasks) {
            maskSection = saved->maskSection;
            for (const auto &c : saved->channels) {
                if (c.id == -2) translateMaskRect(maskSection, 0, layer->mask, saved->mask);
                if (c.id == -3) translateMaskRect(maskSection, 20, layer->secondMask, saved->secondMask);
            }
        }
        // For a single plain native layer the merged colour is the layer colour.
        // Copy its actual separations before matting: the trip through RGB loses
        // both black generation in CMYK and out-of-gamut Lab samples.
        const bool direct = native && layer && state.layers.size() == 1 && state.layers[0].get() == layer &&
            layer->visible && !layer->isGroup && !layer->isAdjustment && layer->opacity == 1 &&
            layer->fill == 1 && layer->blend == Blend::Normal && !layer->clipped && !layer->mask &&
            !layer->secondMask && !layer->effects && !layer->style && !layer->knockout &&
            !layer->restrictedChannels && layer->blendRanges.empty() && !(layer->smart && layer->smart->filtered);
        const auto intoMerged = [&](int x, int y, int width, int height, auto value) {
            for (int iy = std::max(0, -y); iy < std::min(height, h - y); ++iy)
                for (int ix = std::max(0, -x); ix < std::min(width, w - x); ++ix)
                    for (int c = 0; c < colours; ++c)
                        merged[c][std::size_t(y + iy) * w + x + ix] = value(ix, iy, c);
        };
        if (same && sameMasks) {
            const int dx = layer->x - saved->pixelsX, dy = layer->y - saved->pixelsY;
            top = saved->top + dy; left = saved->left + dx; bottom = saved->bottom + dy; right = saved->right + dx;
            for (const auto &c : saved->channels) {
                ChannelOut encoded{c.id, {}};
                if (!retainedChannel(c, saved->mode, saved->depth, saved->big, depth, big, encoded))
                    return fail("The retained layer channel could not be converted.");
                if (direct && c.id >= -1 && c.id < colours && c.width > 0 && c.height > 0) {
                    // The merged preview and the one unchanged native layer must
                    // use the same saved samples, including coverage. A reopened
                    // Smart Object can show a finer alpha than its stored cache.
                    if (c.width > std::numeric_limits<int>::max() || c.height > std::numeric_limits<int>::max() ||
                        uint64_t(c.width) * uint64_t(c.height) > (uint64_t(1) << 28))
                        return fail("The retained native channel is too large for its preview.");
                    std::vector<float> values(std::size_t(c.width) * std::size_t(c.height));
                    const psd::Channel stored{c.id, {encoded.bytes().data(), encoded.bytes().size()}};
                    if (!psd::decodeChannelSamples(stored, c.width, c.height, depth, big, values.data()))
                        return fail("The retained native channel could not be read for its preview.");
                    auto &plane = merged[std::size_t(c.id == -1 ? colours : c.id)];
                    for (int64_t y = std::max<int64_t>(0, -int64_t(top)); y < std::min<int64_t>(c.height, int64_t(h) - top); ++y)
                        for (int64_t x = std::max<int64_t>(0, -int64_t(left)); x < std::min<int64_t>(c.width, int64_t(w) - left); ++x)
                            plane[std::size_t(y + top) * w + x + left] = values[std::size_t(y) * c.width + x];
                }
                channels.push_back(std::move(encoded));
            }
        } else if (!layer || layer->isGroup || layer->pixels.width() == 0 || (!background && !layer->smart && clear(layer->pixels))) {
            for (int id : {-1, 0, 1, 2, 3}) {
                if (id >= colours) continue;
                channels.push_back({id, {0, 0}});
            }
            // No pixels of its own (a group, an adjustment, nothing painted): an empty rect, matching its empty channels.
        } else {
            // A filtered Smart Object stores its filters' result before the mask (PSD draws
            // the mask from the Filter Effects record), while the layer still shows that render.
            const SmartFilterStack *stack = layer->smart ? layer->smart->filters.get() : nullptr;
            const bool unmasked = stack && stack->filtered.width() > 0 && layer->pixels.sharesAllTiles(stack->shown);
            const Surface &pixels = unmasked ? stack->filtered : layer->pixels;
            const int px = unmasked ? stack->filteredX : layer->x, py = unmasked ? stack->filteredY : layer->y;
            top = py;
            left = px;
            bottom = py + pixels.height();
            right = px + pixels.width();
            const int lw = pixels.width(), lh = pixels.height();
            const bool bakeMask = !unmasked && !layer->alphaIsShape && saved &&
                std::any_of(saved->blocks.begin(), saved->blocks.end(), [](const auto &b) {
                    return b.key == "SoCo" || b.key == "GdFl" || b.key == "PtFl";
                });
            if (!bakeMask && !native && lw > 0 && lh > 0) {
                auto encoded = packPixels(&pixels, lw, lh, colours, !background, depth, big);
                if (!background) channels.push_back({-1, std::move(encoded[colours].bytes)});
                for (int c = 0; c < colours; ++c) channels.push_back({c, std::move(encoded[c].bytes)});
            } else {
                std::vector<std::vector<float>> p;
                planes(pixels, colours, p, native.get());
                // Straight CMYK/Lab channels are independent of coverage. An opacity edit
                // must retain the original inks or out-of-gamut Lab, just like unchanged RGB.
                if (!unmasked && native && saved && saved->native.width() == saved->pixels.width() &&
                    saved->native.height() == saved->pixels.height() && saved->native.width() > 0) {
                    const int sw = saved->pixels.width(), sh = saved->pixels.height();
                    std::vector<float> now(std::size_t(lw) * 4), was(std::size_t(sw) * 4), planesWas(std::size_t(sw) * 4);
                    for (int row = 0; row < lh; ++row) {
                        const int sy = layer->y + row - saved->pixelsY;
                        if (sy < 0 || sy >= sh) continue;
                        layer->pixels.read({0, row, lw, 1}, now.data());
                        saved->pixels.read({0, sy, sw, 1}, was.data());
                        saved->native.read({0, sy, sw, 1}, planesWas.data());
                        for (int col = 0; col < lw; ++col) {
                            const int sx = layer->x + col - saved->pixelsX;
                            if (sx < 0 || sx >= sw) continue;
                            const float *rgb = &now[std::size_t(col) * 4], *old = &was[std::size_t(sx) * 4];
                            // Compositing a float Smart Object can round a straight colour by a few ULPs.
                            if (!std::equal(rgb, rgb + 3, old, [](float a, float b) { return std::abs(a - b) <= 1e-6f; })) continue;
                            for (int c = 0; c < colours; ++c) p[c][std::size_t(row) * lw + col] =
                                native->fromStored(planesWas[std::size_t(sx) * 4 + c], c, source->depth);
                        }
                    }
                }
                if (direct) intoMerged(px, py, lw, lh, [&](int x, int y, int c) { return p[c][std::size_t(y) * lw + x]; });
                // A fill drawn over the canvas with its path as a mask is stored as PSD stores a
                // shape: its paint inside the path, which a reopen reads as the shape's own edge.
                if (bakeMask)
                    for (const auto &b : saved->blocks) {
                        if (b.key != "SoCo" && b.key != "GdFl" && b.key != "PtFl") continue;
                        for (const MaskPtr *slot : {&layer->mask, &layer->secondMask}) {
                            if (!*slot || !(*slot)->fromVector || (*slot)->disabled) continue;
                            const LayerMask &m = **slot;
                            std::vector<float> row(std::size_t(std::max(m.pixels.width(), 0)) * 4);
                            float *alpha = p[std::size_t(colours)].data();
                            for (int y = 0; y < lh; ++y) {
                                const int my = py + y - m.y;
                                const bool inside = my >= 0 && my < m.pixels.height();
                                if (inside) m.pixels.read({0, my, m.pixels.width(), 1}, row.data());
                                for (int x = 0; x < lw; ++x) {
                                    const int mx = px + x - m.x;
                                    const float v = inside && mx >= 0 && mx < m.pixels.width() ? row[std::size_t(mx) * 4] : m.outside;
                                    alpha[std::size_t(y) * lw + x] *= 1.f - m.density * (1.f - v);
                                }
                            }
                        }
                        break;
                    }
                if (!background) channels.push_back({-1, encodeChannel(p[std::size_t(colours)].data(), lw, lh, depth, big)});
                for (int c = 0; c < colours; ++c) channels.push_back({c, encodeChannel(p[std::size_t(c)].data(), lw, lh, depth, big)});
            }
        }
        // Masks: as they came while unchanged, else the pixel mask from its live samples (a vector
        // mask goes back as its path record, which is kept).
        if (layer && !(same && sameMasks)) {
            if (saved && sameMasks) {
                for (const auto &c : saved->channels)
                    if (c.id == -2 || c.id == -3) {
                        ChannelOut encoded{c.id, {}};
                        if (!retainedChannel(c, saved->mode, saved->depth, saved->big, depth, big, encoded))
                            return fail("The retained mask channel could not be converted.");
                        channels.push_back(std::move(encoded));
                    }
            } else if (const LayerMask *mask = savedMask(*layer)) {
                const int mw = mask->pixels.width(), mh = mask->pixels.height();
                Out m;
                m.i32(mask->y); m.i32(mask->x); m.i32(mask->y + mh); m.i32(mask->x + mw);
                m.u8(uint32_t(std::lround(std::clamp(mask->outside, 0.f, 1.f) * 255.f)));
                const auto density = uint8_t(std::lround(std::clamp(mask->density, 0.f, 1.f) * 255));
                m.u8((mask->disabled ? 2 : 0) | (mask->linked ? 0 : 1) | (density == 255 ? 0 : 16));
                if (density == 255) m.u16(0);
                else { m.u8(1); m.u8(density); }
                maskSection = m.bytes;
                auto encoded = packPixels(&mask->pixels, mw, mh, 1, false, depth, big);
                channels.push_back({-2, std::move(encoded.front().bytes)});
            }
        }

        info.i32(top); info.i32(left); info.i32(bottom); info.i32(right);
        info.u16(uint32_t(channels.size()));
        for (const auto &c : channels) {
            info.i16(c.id);
            big ? info.u64(c.bytes().size()) : info.u32(uint32_t(c.bytes().size()));
        }
        info.key("8BIM");
        const char *key = !layer ? "norm" : layer->isGroup && layer->passThrough ? "pass" : keyFromBlend(layer->blend);
        // Both group record forms exist. Newer PSD puts "pass" only in the section divider.
        info.key(layer && layer->isGroup && layer->passThrough && !(saved && saved->passRecord) ? "norm" : key);
        info.u8(layer ? uint32_t(std::lround(std::clamp(layer->opacity, 0.0, 1.0) * 255)) : 255);
        info.u8(layer && layer->clipped ? 1 : 0);
        uint8_t flags = saved ? uint8_t(saved->flags & ~2u) : uint8_t(layer && !layer->isGroup ? 8 : 24);
        // Bit 0: transparency protected, as the Background and a layer with its transparency locked are.
        if (layer && !layer->isGroup) flags = uint8_t((flags & ~1u) | (background || (layer->locks & kLockAlpha) ? 1u : 0u));
        if (!layer || layer->isGroup) flags |= 24;
        if (layer && !layer->visible) flags |= 2;
        info.u8(flags);
        info.u8(0);

        Out extra;
        extra.u32(uint32_t(maskSection.size()));
        extra.append(maskSection);
        std::vector<uint8_t> ranges = layer ? layer->blendRanges : std::vector<uint8_t>{};
        if (ranges.empty() && saved) ranges = saved->blendingRanges;
        if (ranges.empty())
            for (int c = 0; c <= colours; ++c)
                for (int k = 0; k < 2; ++k) for (uint8_t b : {0, 0, 255, 255}) ranges.push_back(b);
        extra.u32(uint32_t(ranges.size()));
        extra.append(ranges);
        const std::string name = layer ? layer->name : "</Layer group>";
        const std::string pascalName8 = pascalName(name);
        const std::size_t nameStart = extra.size();
        extra.u8(uint32_t(pascalName8.size()));
        extra.append(reinterpret_cast<const uint8_t *>(pascalName8.data()), pascalName8.size());
        extra.pad(nameStart, 4);

        block(extra, "luni", unicodeName(name, false), big);
        if (!layer) {
            Out s;
            s.u32(3);
            block(extra, "lsct", s.bytes, big);
            Out id;
            id.u32(recordIds[r]);
            block(extra, "lyid", id.bytes, big);
            Out ref;
            ref.f64(0);
            ref.f64(0);
            block(extra, "fxrp", ref.bytes, big);
        } else {
            if (layer->isGroup) {
                Out s;
                const PsdLayerSource::Block *section = nullptr;
                if (saved)
                    for (const auto &b : saved->blocks)
                        if ((b.key == "lsct" || b.key == "lsdk") && b.data.size() >= 4) section = &b;
                // The optional subtype follows the group's mode. Retain it as
                // well as the distinction between an open and a closed folder.
                if (section) s.append(section->data.data(), 4);
                else s.u32(1);
                s.key("8BIM");
                s.key(key);
                if (section && section->data.size() > 12) s.append(section->data.data() + 12, section->data.size() - 12);
                block(extra, section ? section->key.c_str() : "lsct", s.bytes, big);
            }
            if (layer->fill < 1.0) block(extra, "iOpa", {uint8_t(std::lround(std::clamp(layer->fill, 0.0, 1.0) * 255)), 0, 0, 0}, big);
            block(extra, "clbl", {uint8_t(layer->blendClipped ? 1 : 0), 0, 0, 0}, big);
            block(extra, "infx", {uint8_t(layer->interiorAsGroup ? 1 : 0), 0, 0, 0}, big);
            block(extra, "knko", {uint8_t(std::clamp(layer->knockout, 0, 2)), 0, 0, 0}, big);
            uint32_t locks = background ? 8 : 0;   // The reference writer writes 13 for its Background
            if (layer->locks & kLockAlpha) locks |= 1;
            if (layer->locks & kLockPixels) locks |= 2;
            if (layer->locks & kLockPosition) locks |= 4;
            if (layer->locks & kLockAll) locks |= 0x80000000u;
            Out l;
            l.u32(locks);
            block(extra, "lspf", l.bytes, big);
            std::vector<uint8_t> colour(8, 0);
            colour[1] = uint8_t(layerColourToPsd(layer->colorTag));
            if (saved)
                for (const auto &b : saved->blocks)
                    if (b.key == "lclr" && b.data.size() >= 2 &&
                        layerColourFromPsd(unsigned(b.data[0]) << 8 | b.data[1]) == layer->colorTag) {
                        colour = b.data; // also keeps newer PSD labels and reserved bytes
                        break;
                    }
            block(extra, "lclr", colour, big);
            if (layer->colorTag == 5 && !options.publicExport) block(extra, "omCL", {'B','r','0','1'}, big);
            // Effects edited since the file was read replace its lfx2 and the older blocks describing
            // the same style (lrFX, lmfx); untouched ones go back as they came.
            const std::vector<uint8_t> *savedEffects = nullptr;
            const uint32_t layerId = recordIds[r];
            if (saved) {
                for (const auto &b : saved->blocks) {
                    if (b.key == "lmfx") { savedEffects = &b.data; break; }
                    if (b.key == "lfx2" || (!savedEffects && b.key == "lfxs")) savedEffects = &b.data;
                }
            }
            const bool effectsEdited = layer->effects ? !savedEffects || *savedEffects != *layer->effects : savedEffects != nullptr;
            // Layer comps: this layer's settings in each, rewritten against where it now is.
            std::vector<uint8_t> compRecord;
            if (state.comps && layer->comps) {
                int maskLeft = 0, maskTop = 0;
                for (const MaskPtr &m : {layer->mask, layer->secondMask})
                    if (m && !m->fromVector && !m->derived) {
                        maskLeft = m->x;
                        maskTop = m->y;
                    }
                compRecord = writeLayerComps(*layer->comps, layerId, layer->isGroup ? 0 : layer->x, layer->isGroup ? 0 : layer->y,
                                             maskLeft, maskTop, layer->isGroup);
            }
            const bool writeComps = bool(state.comps);
            bool wroteMeta = false, wroteSource = false, wroteArtboard = false;
            // Edited text: the reference editor’s type record no longer describes it.
            const bool staleType = layer->text && !layer->text->sourceRecord;
            const std::vector<uint8_t> *sourceType = nullptr;
            std::string typeDigest;
            std::map<std::string, std::vector<uint8_t>> frame;
            if (saved && (layer->pathX || layer->pathY) &&
                !translatedLayerGeometry(*saved, int(std::lround(layer->pathX)), int(std::lround(layer->pathY)), w, h, frame))
                return fail("The moved shape's geometry could not be written.");
            if (saved)
                for (const auto &b : saved->blocks) {
                    if (regenerated(b.key) || b.key == "lyid" || b.key == "omTx" || b.key == "omSF") continue;
                    if (b.key == "omOp" || (b.key == "omCL" && b.data == std::vector<uint8_t>{'B','r','0','1'}) ||
                        (options.publicExport && (b.key == "omRw" || b.key == "omNS" || b.key == "omNO"))) continue;
                    if (auto moved = frame.find(b.key); moved != frame.end()) {
                        block(extra, b.key.c_str(), moved->second, big);
                        continue;
                    }
                    if (promoted && source->mode == kGrayscale && (b.key == "GdFl" || b.key == "SoCo") && b.data.size() > 4) {
                        auto fill = psd::parseDescriptor(b.data.data() + 4, b.data.size() - 4);
                        if (fill && psd::promoteGraySwatches(*fill)) {
                            auto data = psd::writeDescriptor(*fill);
                            data.insert(data.begin(), b.data.begin(), b.data.begin() + 4);
                            block(extra, b.key.c_str(), data, big);
                            continue;
                        }
                    }
                    // A moved shape's path goes with it.
                    if ((b.key == "vmsk" || b.key == "vsms") && (layer->pathX != 0 || layer->pathY != 0)) {
                        block(extra, b.key.c_str(), psd::translatedVectorMask(b.data.data(), b.data.size(), layer->pathX, layer->pathY, state.width, state.height), big);
                        continue;
                    }
                    if (layer->artboard && (b.key == "artb" || b.key == "artd" || b.key == "abdd")) {
                        block(extra, b.key.c_str(), artboardBlock(*layer->artboard, &b.data), big);
                        wroteArtboard = true;
                        continue;
                    }
                    if (b.key == "TySh") {
                        if (staleType) {
                            if (!promoted) sourceType = &b.data;
                            continue;
                        }
                        // Kept type records move with their glyphs, even when a font or
                        // layout this engine cannot edit leaves the reference editor’s pixels in use.
                        if ((layer->x != saved->pixelsX || layer->y != saved->pixelsY) &&
                            b.data.size() >= 50 && b.data[0] == 0 && b.data[1] == 1) {
                            std::vector<uint8_t> moved = b.data;
                            for (int k = 0; k < 2; ++k) {
                                uint64_t bits = 0;
                                for (int i = 0; i < 8; ++i) bits = bits << 8 | moved[std::size_t(34 + 8 * k + i)];
                                double v;
                                std::memcpy(&v, &bits, 8);
                                v += k ? layer->y - saved->pixelsY : layer->x - saved->pixelsX;
                                std::memcpy(&bits, &v, 8);
                                for (int i = 7; i >= 0; --i, bits >>= 8) moved[std::size_t(34 + 8 * k + i)] = uint8_t(bits);
                            }
                            typeDigest = sha256Hex(moved.data(), moved.size());
                            block(extra, "TySh", moved, big);
                            continue;
                        }
                        typeDigest = sha256Hex(b.data.data(), b.data.size());
                    }
                    // A Smart Object's placement as it is now (unchanged, the same bytes).
                    if ((b.key == "PlLd" || b.key == "plLd") && layer->smart) {
                        const auto placed = psd::writeLegacyPlacement(b.data, *layer->smart);
                        block(extra, b.key.c_str(), placed.empty() ? b.data : placed, big);
                        continue;
                    }
                    if ((b.key == "SoLd" || b.key == "SoLE") && layer->smart) {
                        std::vector<uint8_t> placed = psd::writePlacement(b.data.data(), b.data.size(), *layer->smart);
                        block(extra, b.key.c_str(), placed.empty() ? b.data : placed, big);
                        continue;
                    }
                    // Where the name came from: the reference editor’s Background says so; a layer that was one no longer.
                    if (b.key == "lnsr") {
                        const bool wasBackground = b.data == std::vector<uint8_t>{'b', 'g', 'n', 'd'};
                        if (background) {
                            block(extra, "lnsr", {'b', 'g', 'n', 'd'}, big);
                            wroteSource = true;
                        } else if (!wasBackground) {
                            block(extra, "lnsr", b.data, big);
                        }
                        continue;
                    }
                    if (effectsEdited && (b.key == "lfx2" || b.key == "lfxs" || b.key == "lrFX" || b.key == "lmfx")) continue;
                    if (lightMoved && b.key == "lrFX") continue;
                    if (b.key == "shmd" && writeComps) {
                        block(extra, "shmd", metadataWithComps(b.data, compRecord), big);
                        wroteMeta = true;
                        continue;
                    }
                    block(extra, b.key.c_str(), b.data, big);
                }
            if (effectsEdited && layer->effects) {
                const auto &bytes = *layer->effects;
                const auto style = bytes.size() > 8 ? psd::parseDescriptor(bytes.data() + 8, bytes.size() - 8) : nullptr;
                const bool multi = style && std::any_of(style->items.begin(), style->items.end(), [](const auto &item) {
                    return item.first.ends_with("Multi") && item.second.kind == psd::DescriptorValue::List;
                });
                block(extra, multi ? "lmfx" : layer->isGroup ? "lfxs" : "lfx2", bytes, big);
            }
            // Text without a type record that still describes it: written as PSD type, or,
            // when that cannot be, as pixels, unless pixels alone would blend differently.
            if (layer->text && !layer->isGroup && typeDigest.empty()) {
                std::vector<uint8_t> type;
                // Outlined type in a 32-bit file says its outline's colour as The reference reader uses it
                // there (psdimport.cpp).
                const bool deepOutline = state.compositeLevels != 255 && state.compositeLevels != 32768 && textlayer::outlinedType(*layer->text);
                textlayer::TextContent recoloured;
                if (deepOutline) {
                    recoloured = *layer->text;
                    recoloured.markup = textlayer::outlineColoursToDeepRecord(recoloured.markup);
                }
                if (writeTypeRecords &&
                    textlayer::writeType(deepOutline ? recoloured : *layer->text, state.xResolution, state.yResolution, layer->x, layer->y, layer->pixels.width(),
                                         layer->pixels.height(), typeTable, [](float *) { return true; }, &type, sourceType)) {
                    // Padded as the block is, so the reopened record has the same fingerprint.
                    while (type.size() % 4) type.push_back(0);
                    block(extra, "TySh", type, big);
                    typeDigest = sha256Hex(type.data(), type.size());
                } else if (layer->textGamma && state.compositeLevels > 0) {
                    if (std::getenv("OMA_PSD_TEXT_TRACE"))
                        std::fprintf(stderr, "psdtext: '%s' not written as type (source record %d, saved type %d, writer %d)\n",
                                     layer->name.c_str(), int(layer->text->sourceRecord),
                                     int(saved && std::any_of(saved->blocks.begin(), saved->blocks.end(), [](const auto &b) { return b.key == "TySh"; })),
                                     int(writeTypeRecords));
                    return fail(kTextCompositionError);
                }
            }
            // The editable text itself, for this engine to reopen: tied to the pixels written above
            // and to the type record beside it.
            if (layer->text && !layer->isGroup) {
                std::vector<textlayer::StoredChannel> stored;
                for (const auto &c : channelData[r]) stored.push_back({c.id, c.bytes().data(), c.bytes().size()});
                // The raster the text draws into, which can reach past the pixels written
                // (the reference editor’s cropped glyphs, padded on open).
                const std::string raster = std::to_string(layer->x) + "," + std::to_string(layer->y) + "," +
                                           std::to_string(layer->pixels.width()) + "," + std::to_string(layer->pixels.height());
                const std::string record = textlayer::encodeText(*layer->text) + "channels=" + textlayer::channelsDigest(stored) +
                                           "\ntysh=" + typeDigest + "\nraster=" + raster + "\n";
                block(extra, "omTx", std::vector<uint8_t>(record.begin(), record.end()), big);
            }
            // The Filter menu's filters this engine drew on the Smart Object, for it to draw them again.
            if (layer->smart && layer->smart->filters && !layer->isGroup)
                if (const std::vector<uint8_t> drawn = smartfilters::drawnHereBlock(*layer->smart->filters); !drawn.empty())
                    block(extra, "omSF", drawn, big);
            if (options.layerBlocks)
                if (auto own = options.layerBlocks->find(layer->id); own != options.layerBlocks->end())
                    for (const auto &[key, data] : own->second) block(extra, key.c_str(), data, big);
            if (layer->artboard && !wroteArtboard)
                block(extra, layer->artboard->key.c_str(), artboardBlock(*layer->artboard, layer->artboard->descriptor.get()), big);
            if (background && !wroteSource) block(extra, "lnsr", {'b', 'g', 'n', 'd'}, big);
            if (!wroteMeta && !compRecord.empty()) block(extra, "shmd", metadataWithComps({}, compRecord), big);
            if (!options.publicExport && layer->opacity != std::lround(layer->opacity * 255) / 255.0) {
                Out op;
                op.key("Op01");
                op.f64(layer->opacity);
                block(extra, "omOp", op.bytes, big);
            }
            Out id;
            id.u32(layerId);
            block(extra, "lyid", id.bytes, big);
            Out ref;
            ref.f64(layer->fxRefX);
            ref.f64(layer->fxRefY);
            block(extra, "fxrp", ref.bytes, big);
            // Whether each mask hides the layer's effects.
            for (const MaskPtr &m : {layer->mask, layer->secondMask})
                if (m && !m->derived) block(extra, m->fromVector ? "vmgm" : "lmgm", {uint8_t(m->hidesEffects ? 1 : 0), 0, 0, 0}, big);
        }
        // A layer's own records share one four-byte length, in a PSB too.
        if (extra.size() > kLength32) return fail("A layer's records are larger than a PSD or PSB file can hold.");
        info.u32(uint32_t(extra.size()));
        info.append(extra.bytes);
    }
    // Splice channel buffers into the file at publication, without copying
    // them into info and then copying the whole layer section into out.
    std::size_t layerBytes = info.size();
    for (const auto &channels : channelData)
        for (const auto &c : channels) layerBytes += c.bytes().size();
    const auto infoSize = layerBytes + layerBytes % 2;
    const auto inserted = depth == 8 ? infoSize : infoSize + (4 - infoSize % 4) % 4;
    std::size_t insertAt = 0;

    // Layer and mask information. 16 and 32-bit documents keep their layers in Lr16 / Lr32.
    {
        const std::size_t at = out.reserve(big), start = out.size();
        const auto ordinarySize = depth == 8 ? infoSize : 0;
        big ? out.u64(ordinarySize) : out.u32(uint32_t(ordinarySize));
        insertAt = out.size();
        out.u32(0);   // global layer mask
        if (depth != 8) {
            blockHeader(out, depth == 16 ? "Lr16" : "Lr32", big, infoSize);
            insertAt = out.size();
        }
        bool blockTooLong = false;
        const auto global = [&](const std::string &key, const std::vector<uint8_t> &data) {
            // A PSB block whose length stays four bytes (in a PSD the whole section is measured below).
            if (big && data.size() > kLength32 && psd::psbBlockLength(key) == psd::PsbLength::Four) blockTooLong = true;
            const std::size_t from = out.size();
            blockHeader(out, key.c_str(), big, data.size());
            out.append(data);
            out.pad(from, 4);
        };
        bool wroteTable = false;
        const std::string table = typeTable.extended() ? typeTable.finish() : std::string();
        // Linked files' records say where they are from this file's folder; unchanged, the same bytes.
        std::shared_ptr<const SmartSources> smartSources = state.smartSources;
        // Only sources some layer still shows (an embedded link, a rasterized object leave theirs).
        // A placement record that was not understood is written back as it came, and which source
        // it names is not known: then every source stays. So does a source record that was itself
        // kept whole (it has no id to ask after).
        if (smartSources) {
            std::vector<std::string> used;
            bool unread = false;
            forEachLayer(state, [&](const Layer &layer) {
                if (layer.smart) used.push_back(layer.smart->sourceId);
                else if (layer.psd)
                    unread = unread || std::any_of(layer.psd->blocks.begin(), layer.psd->blocks.end(), [](const auto &b) {
                        return b.key == "SoLd" || b.key == "SoLE" || b.key == "PlLd" || b.key == "plLd";
                    });
            });
            if (!unread) {
                auto kept = std::make_shared<SmartSources>();
                for (const auto &s : *smartSources)
                    if (s && (s->kind.empty() || std::find(used.begin(), used.end(), s->id) != used.end())) kept->push_back(s);
                smartSources = kept;
            }
        }
        if (smartSources) {
            gchar *folder = g_path_get_dirname((options.destination.empty() ? path : options.destination).c_str());
            gchar *absolute = g_canonicalize_filename(folder, nullptr);
            auto adjusted = std::make_shared<SmartSources>(*smartSources);
            for (auto &s : *adjusted) {
                if (!s || s->kind != "liFE" || s->path.empty()) continue;
                const std::string relative = psd::relativePath(absolute, s->path);
                if (s->original == s->path && s->relative == relative) continue;
                if (auto moved = psd::withLinkPaths(*s, s->path, relative)) s = moved;
            }
            g_free(absolute);
            g_free(folder);
            smartSources = adjusted;
        }
        // Filter Effects records for the Smart Objects whose unfiltered render or filter mask changed.
        std::vector<psd::FilterEffectsRecord> effects;
        forEachLayer(state, [&](const Layer &l) {
            const SmartFilterStack *stack = l.smart ? l.smart->filters.get() : nullptr;
            if (!stack || l.smart->placementId.empty()) return;
            // The reference editor can render an entire 16-bit image white when the
            // unfiltered samples and filter masks still have their 8-bit layout.
            // Keep untouched records verbatim only at their stored precision.
            if (!stack->cacheEdited && (!stack->cacheDepth || stack->cacheDepth == depth)) return;
            psd::FilterEffectsRecord r;
            r.placement = l.smart->placementId;
            r.effects.depth = depth;
            if (stack->unfiltered && !stack->unfilteredRect.empty()) {
                const Rect &c = stack->unfilteredRect;
                r.effects.cacheRect = {c.y, c.x, c.y + c.h, c.x + c.w};
                const std::size_t n = std::size_t(c.w) * c.h;
                for (int k = 0; k < 4; ++k) {
                    r.effects.cache[k].resize(n);
                    for (std::size_t i = 0; i < n; ++i) r.effects.cache[k][i] = (*stack->unfiltered)[i * 4 + std::size_t(k)];
                }
            }
            if (stack->mask && !stack->maskRect.empty()) {
                const Rect &m = stack->maskRect;
                r.effects.hasMask = true;
                r.effects.maskRect = {m.y, m.x, m.y + m.h, m.x + m.w};
                r.effects.mask = *stack->mask;
            }
            effects.push_back(std::move(r));
        });
        bool wroteEffects = effects.empty();
        // Smart Objects' sources from the document's table, each block where it was.
        const auto smartBlock = [](const std::string &key) { return key == "lnk2" || key == "lnkD" || key == "lnk3" || key == "lnkE"; };
        std::vector<std::string> wroteSmart;
        // Pattern tiles added here join the file's pattern block (Patt for 8 bits, Pat2 and Pat3
        // for 16 and 32), or start one.
        const char *patternKey = depth == 16 ? "Pat2" : depth == 32 ? "Pat3" : "Patt";
        const bool addPatterns = state.patterns && !state.patterns->empty();
        bool wrotePatterns = !addPatterns;
        if (!canvas.descriptor.empty()) global("artd", canvas.descriptor);
        if (!canvas.workspace.empty()) global("omAB", canvas.workspace);
        if (source)
            for (const auto &g : source->globals) {
                if (g.key == "omAB" || (g.key == "artd" && !canvas.descriptor.empty())) continue;
                if (g.key == "omCP" && options.publicExport && nativecolour::isCmykProfile(g.data)) continue;
                if (g.key == "omNC" && g.data == nativecolour::signature) continue;
                if (!wrotePatterns && g.key == patternKey) {
                    std::vector<uint8_t> joined = g.data;
                    while (joined.size() % 4) joined.push_back(0);
                    joined.insert(joined.end(), state.patterns->begin(), state.patterns->end());
                    global(g.key, joined);
                    wrotePatterns = true;
                    continue;
                }
                if (g.key == "Txt2" && !table.empty()) {
                    global("Txt2", std::vector<uint8_t>(table.begin(), table.end()));
                    wroteTable = true;
                    continue;
                }
                if ((g.key == "FEid" || g.key == "FXid") && !wroteEffects) {
                    global(g.key, psd::writeFilterEffects(psd::Span{g.data.data(), g.data.size()}, effects));
                    wroteEffects = true;
                    continue;
                }
                if (smartBlock(g.key) && smartSources) {
                    const std::vector<uint8_t> sources = psd::writeSmartSources(g.key.c_str(), *smartSources);
                    if (!sources.empty()) global(g.key, sources);
                    wroteSmart.push_back(g.key);
                    continue;
                }
                global(g.key, g.data);
            }
        if (smartSources)
            for (const char *key : {"lnk2", "lnkD", "lnk3", "lnkE"})
                if (std::find(wroteSmart.begin(), wroteSmart.end(), key) == wroteSmart.end()) {
                    const std::vector<uint8_t> sources = psd::writeSmartSources(key, *smartSources);
                    if (!sources.empty()) global(key, sources);
                }
        if (!wroteTable && !table.empty()) global("Txt2", std::vector<uint8_t>(table.begin(), table.end()));
        if (!wroteEffects) global("FEid", psd::writeFilterEffects(psd::Span{}, effects));
        if (!wrotePatterns) global(patternKey, *state.patterns);
        if (native && !options.publicExport) global("omNC", nativecolour::signature);
        if (blockTooLong) return fail("A block of the document is larger than a PSD or PSB file can hold.");
        // Every length written so far lies inside these bytes, so in a PSD, whose lengths are four
        // bytes, none has wrapped if the whole is within four bytes' reach. Nothing has reached the
        // disk yet: a file with wrapped lengths would replace a good one and not open again.
        if (!big && out.size() + inserted > kLength32) return fail("Its layers are larger than 4 GB: save it as PSB.");
        out.patch(at, out.size() - start + inserted, big);
    }

    if (native) {
        // Native separations were restored above. Matte with the mode's white.
        for (int c = 0; c < colours; ++c) {
            const float white = mode == kLab && c ? (depth == 16 ? 32768.f / 65535.f : 128.f / 255.f) : 1.f;
            for (std::size_t i = 0; i < merged[c].size(); ++i) {
                const float a = merged[colours][i];
                merged[c][i] = merged[c][i] * a + white * (1.f - a);
            }
        }
        for (int c = 0; c < colours + int(transparent); ++c) {
            preview.emplace_back(w, h, depth, big);
            for (int y = 0; y < h; ++y) preview.back().append(y, merged[c].data() + std::size_t(y) * w);
        }
        merged.clear();
    }
    for (std::size_t i = 0; i < saved; ++i) {
        auto plane = packPixels(state.channels[i]->pixels.get(), w, h, 1, false, depth, big, nullptr, true);
        preview.push_back(std::move(plane.front()));
    }

    out.u16(depth == 8 ? 1 : 0);
    const uint8_t padding[3] = {};
    std::vector<psd::Span> parts{{out.bytes.data(), insertAt}, {info.bytes.data(), info.size()}};
    for (const auto &channels : channelData)
        for (const auto &c : channels) parts.push_back({c.bytes().data(), c.bytes().size()});
    parts.push_back({padding, inserted - layerBytes});
    parts.push_back({out.bytes.data() + insertAt, out.size() - insertAt});
    const auto counters = depth == 8 ? std::size_t(h) * (big ? 4 : 2) : 0;
    if (counters)
        for (const auto &p : preview) parts.push_back({p.bytes.data() + 2, counters});
    for (const auto &p : preview)
        parts.push_back({p.bytes.data() + 2 + counters, p.bytes.size() - 2 - counters});
    return publishPsd(path, parts, error);
} catch (const std::bad_alloc &) {
    if (error) *error = "Saving this layered file needs more memory. Your original file has been kept.";
    return false;
} catch (const ScratchReadError &failure) {
    if (error) *error = failure.what();
    return false;
}

}  // namespace oma::core
