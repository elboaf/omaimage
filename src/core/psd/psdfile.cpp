#include "psdfile.h"
#include "psbblocks.h"

#include <new>
#include <atomic>
#include <fcntl.h>
#if defined(_WIN32)
#include "../../port/winshim.h"
#else
#include <sys/mman.h>
#endif
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace oma::psd {

namespace {

// A bounds-checked reader. Past the end it stays failed and returns zeros.
class Reader {
public:
    explicit Reader(Span span) : m_data(span.data), m_size(span.size) {}
    bool ok() const { return m_ok; }
    void fail() { m_ok = false; }
    std::size_t position() const { return m_position; }
    std::size_t remaining() const { return m_ok ? m_size - m_position : 0; }
    uint8_t u8() { return need(1) ? m_data[m_position++] : 0; }
    uint16_t u16() {
        if (!need(2)) return 0;
        const uint16_t v = uint16_t(m_data[m_position] << 8 | m_data[m_position + 1]);
        m_position += 2;
        return v;
    }
    int16_t i16() { return int16_t(u16()); }
    uint32_t u32() {
        if (!need(4)) return 0;
        const uint32_t v = uint32_t(m_data[m_position]) << 24 | uint32_t(m_data[m_position + 1]) << 16 |
                           uint32_t(m_data[m_position + 2]) << 8 | uint32_t(m_data[m_position + 3]);
        m_position += 4;
        return v;
    }
    int32_t i32() { return int32_t(u32()); }
    uint64_t u64() {
        const uint64_t high = u32();
        return high << 32 | u32();
    }
    Span take(uint64_t count) {
        if (!need(count)) return {};
        Span span{m_data + m_position, std::size_t(count)};
        m_position += std::size_t(count);
        return span;
    }
    void skip(uint64_t count) { take(count); }
    void key(char *out) {
        Span span = take(4);
        if (span.data) std::memcpy(out, span.data, 4);
        out[4] = 0;
    }
    void align(std::size_t base, std::size_t to) {
        const std::size_t off = (m_position - base) % to;
        if (off) {
            if (remaining() < to - off) m_position = m_size;
            else m_position += to - off;
        }
    }
    const uint8_t *here() const { return m_data + m_position; }

private:
    bool need(uint64_t count) {
        if (!m_ok || count > m_size - m_position) {
            m_ok = false;
            return false;
        }
        return true;
    }
    const uint8_t *m_data;
    std::size_t m_size, m_position = 0;
    bool m_ok = true;
};

bool bad(std::string *error, const char *why) {
    if (error) *error = why;
    return false;
}

uint64_t blockLength(Reader &in, bool big, const char *signature, const char *key, bool &legacy) {
    const auto width = big ? psbBlockLength(key) : PsbLength::Four;
    if (width == PsbLength::Four) return in.u32();
    if (width == PsbLength::EightPreviouslyFour && !std::strcmp(signature, "8BIM")) {
        Reader probe = in;
        const uint64_t size = probe.u64();
        if (!probe.ok() || size > probe.remaining()) {
            const uint32_t narrow = in.u32();
            if (in.ok() && narrow <= in.remaining()) legacy = true;
            return narrow;
        }
    }
    return in.u64();
}

std::string utf16ToUtf8(const uint8_t *p, std::size_t units) {
    std::string out;
    out.reserve(units);
    for (std::size_t i = 0; i < units; ++i) {
        uint32_t c = uint32_t(p[i * 2]) << 8 | p[i * 2 + 1];
        if (c >= 0xD800 && c < 0xDC00 && i + 1 < units) {
            const uint32_t low = uint32_t(p[(i + 1) * 2]) << 8 | p[(i + 1) * 2 + 1];
            if (low >= 0xDC00 && low < 0xE000) {
                c = 0x10000 + ((c - 0xD800) << 10) + (low - 0xDC00);
                ++i;
            }
        }
        if (c == 0) continue;     // the reference editor’s terminating zero
        if (c < 0x80) out += char(c);
        else if (c < 0x800) { out += char(0xC0 | c >> 6); out += char(0x80 | (c & 63)); }
        else if (c < 0x10000) { out += char(0xE0 | c >> 12); out += char(0x80 | (c >> 6 & 63)); out += char(0x80 | (c & 63)); }
        else { out += char(0xF0 | c >> 18); out += char(0x80 | (c >> 12 & 63)); out += char(0x80 | (c >> 6 & 63)); out += char(0x80 | (c & 63)); }
    }
    return out;
}

std::string macRomanToUtf8(const uint8_t *p, std::size_t count) {
    // Layer names in old files. ASCII is the common case; the rest maps to Latin-1's range
    // only as a fallback, since the Unicode name block almost always exists.
    std::string out;
    for (std::size_t i = 0; i < count; ++i) {
        const uint8_t c = p[i];
        if (c < 0x80) out += char(c);
        else { out += char(0xC0 | c >> 6); out += char(0x80 | (c & 63)); }
    }
    return out;
}

std::size_t sampleBytes(int depth) { return depth == 1 ? 0 : std::size_t(depth) / 8; }

// Row bytes of a channel, guarding against overflow from hostile dimensions.
bool rowBytes(int depth, int64_t width, std::size_t *out) {
    if (width < 0 || width > (int64_t(1) << 31)) return false;
    *out = depth == 1 ? std::size_t((width + 7) / 8) : std::size_t(width) * sampleBytes(depth);
    return true;
}

void samplesToFloat(const uint8_t *row, int depth, int64_t width, float *dest) {
    switch (depth) {
    case 1:
        for (int64_t x = 0; x < width; ++x) dest[x] = (row[x >> 3] >> (7 - (x & 7))) & 1 ? 0.f : 1.f;
        break;
    case 8:
        for (int64_t x = 0; x < width; ++x) dest[x] = float(row[x]) / 255.f;
        break;
    case 16:
        for (int64_t x = 0; x < width; ++x) dest[x] = float(uint32_t(row[x * 2]) << 8 | row[x * 2 + 1]) / 65535.f;
        break;
    case 32:
        for (int64_t x = 0; x < width; ++x) {
            const uint32_t bits = uint32_t(row[x * 4]) << 24 | uint32_t(row[x * 4 + 1]) << 16 |
                                  uint32_t(row[x * 4 + 2]) << 8 | row[x * 4 + 3];
            std::memcpy(dest + x, &bits, 4);
        }
        break;
    default:
        break;
    }
}

// Undoes the reference editor’s per-row prediction on big-endian samples.
void unpredict(uint8_t *line, int depth, int64_t width, std::size_t row, std::vector<uint8_t> &planes) {
    if (depth == 8) {
        for (int64_t x = 1; x < width; ++x) line[x] = uint8_t(line[x] + line[x - 1]);
    } else if (depth == 16) {
        for (int64_t x = 1; x < width; ++x) {
            const uint16_t previous = uint16_t(line[(x - 1) * 2] << 8 | line[(x - 1) * 2 + 1]);
            const uint16_t value = uint16_t((line[x * 2] << 8 | line[x * 2 + 1]) + previous);
            line[x * 2] = uint8_t(value >> 8);
            line[x * 2 + 1] = uint8_t(value);
        }
    } else if (depth == 32) {
        // The four bytes of each sample are stored as planes, each delta coded.
        for (std::size_t i = 1; i < row; ++i) line[i] = uint8_t(line[i] + line[i - 1]);
        planes.assign(line, line + row);
        for (int64_t x = 0; x < width; ++x)
            for (int b = 0; b < 4; ++b) line[x * 4 + b] = planes[std::size_t(b) * width + x];
    }
}

}  // namespace

const InfoBlock *LayerRecord::find(const char *key) const {
    for (const InfoBlock &block : info)
        if (!std::strncmp(block.key, key, 4)) return &block;
    return nullptr;
}

bool unpackBits(const uint8_t *in, std::size_t inSize, uint8_t *out, std::size_t size) {
    std::size_t i = 0, o = 0;
    while (o < size) {
        if (i >= inSize) return false;
        const int8_t n = int8_t(in[i++]);
        if (n >= 0) {
            const std::size_t count = std::size_t(n) + 1;
            if (count > inSize - i || count > size - o) return false;
            std::memcpy(out + o, in + i, count);
            i += count;
            o += count;
        } else if (n != -128) {
            const std::size_t count = std::size_t(1 - int(n));
            if (i >= inSize || count > size - o) return false;
            std::memset(out + o, in[i++], count);
            o += count;
        }
    }
    return true;
}

std::unique_ptr<PsdFile> PsdFile::open(const std::string &path, std::string *error) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        bad(error, "cannot open the file");
        return nullptr;
    }
    struct stat info{};
    if (fstat(fd, &info) || info.st_size < 26) {
        ::close(fd);
        bad(error, "too short to be a PSD file");
        return nullptr;
    }
#if defined(_WIN32)
    // Read-only file mapping is the Windows counterpart of mmap(PROT_READ).
    const std::size_t mapSize = std::size_t(info.st_size);
    HANDLE section = CreateFileMappingA((HANDLE)_get_osfhandle(fd), nullptr, PAGE_READONLY, 0, 0, nullptr);
    void *map = section ? MapViewOfFile(section, FILE_MAP_READ, 0, 0, 0) : nullptr;
    const bool mapped = map != nullptr;
    if (section) CloseHandle(section);
    ::close(fd);
    if (!mapped) {
        bad(error, "cannot map the file");
        return nullptr;
    }
#else
    void *map = mmap(nullptr, std::size_t(info.st_size), PROT_READ, MAP_PRIVATE, fd, 0);
    ::close(fd);
    if (map == MAP_FAILED) {
        bad(error, "cannot map the file");
        return nullptr;
    }
#endif
    std::unique_ptr<PsdFile> file(new PsdFile);
    file->m_map = static_cast<const uint8_t *>(map);
    file->m_size = std::size_t(info.st_size);
    if (!file->parse(error)) return nullptr;
    return file;
}

PsdFile::~PsdFile() {
#if defined(_WIN32)
    if (m_map) UnmapViewOfFile(m_map);
#else
    if (m_map) munmap(const_cast<uint8_t *>(m_map), m_size);
#endif
}

int PsdFile::colourChannels() const {
    switch (m_mode) {
    case kBitmap: case kGrayscale: case kIndexed: case kDuotone: return 1;
    case kRGB: case kLab: return 3;
    case kCMYK: return 4;
    case kMultichannel: return std::min(m_channels, 3); // Mode > RGB uses the first three plates
    default: return m_channels;
    }
}

const ImageResource *PsdFile::resource(uint16_t id) const {
    for (const ImageResource &r : m_resources)
        if (r.id == id) return &r;
    return nullptr;
}

Span PsdFile::iccProfile() const {
    const ImageResource *r = resource(1039);
    return r ? r->data : Span{};
}

double PsdFile::resolution() const {
    const ImageResource *r = resource(1005);
    if (!r || r->data.size < 16) return 72.0;
    Reader in(r->data);
    const double fixed = double(in.u32()) / 65536.0;
    const uint16_t unit = in.u16();
    if (!(fixed > 0) || !std::isfinite(fixed)) return 72.0;
    return unit == 2 ? fixed * 2.54 : fixed;   // 1 pixels per inch, 2 pixels per centimetre
}

bool PsdFile::parseResources(Span span) {
    Reader in(span);
    while (in.remaining() >= 12) {
        char signature[5];
        in.key(signature);
        if (std::strcmp(signature, "8BIM") && std::strcmp(signature, "MeSa") && std::strcmp(signature, "PHUT") &&
            std::strcmp(signature, "AgHg") && std::strcmp(signature, "DCSR"))
            return false;
        ImageResource resource;
        resource.id = in.u16();
        const uint8_t nameLength = in.u8();
        Span name = in.take(nameLength);
        if (name.data) resource.name.assign(reinterpret_cast<const char *>(name.data), name.size);
        if ((nameLength + 1) % 2) in.skip(1);
        const uint32_t size = in.u32();
        resource.data = in.take(size);
        if (!in.ok()) return false;
        if (size % 2 && in.remaining()) in.skip(1);
        m_resources.push_back(std::move(resource));
    }
    return in.ok() && in.remaining() == 0;
}

bool PsdFile::parseLayerInfo(Span span, std::string *error) {
    if (span.empty()) return true;
    Reader in(span);
    int count = in.i16();
    if (count < 0) {
        count = -count;
        m_mergedAlpha = true;
    }
    if (!in.ok() || std::size_t(count) * 34 > in.remaining() + 2) return bad(error, "impossible layer count");
    std::vector<LayerRecord> layers(static_cast<std::size_t>(count));
    std::vector<std::vector<uint64_t>> lengths(static_cast<std::size_t>(count));
    for (int i = 0; i < count; ++i) {
        LayerRecord &layer = layers[std::size_t(i)];
        layer.rect.top = in.i32();
        layer.rect.left = in.i32();
        layer.rect.bottom = in.i32();
        layer.rect.right = in.i32();
        const int channels = in.u16();
        // The reference writer writes an inverted rect for an empty layer: it just has no pixels.
        if (layer.rect.width() < 0 || layer.rect.height() < 0) layer.rect = {};
        if (!in.ok() || channels > 99 || layer.rect.width() > 300000 || layer.rect.height() > 300000)
            return bad(error, "impossible layer record");
        layer.channels.resize(std::size_t(channels));
        lengths[std::size_t(i)].resize(std::size_t(channels));
        for (int c = 0; c < channels; ++c) {
            layer.channels[std::size_t(c)].id = in.i16();
            lengths[std::size_t(i)][std::size_t(c)] = m_big ? in.u64() : in.u32();
        }
        char signature[5];
        in.key(signature);
        if (!in.ok() || std::strcmp(signature, "8BIM")) return bad(error, "layer record without its signature");
        in.key(layer.blendKey);
        layer.opacity = in.u8();
        layer.clipping = in.u8();
        layer.flags = in.u8();
        in.skip(1);
        const uint32_t extra = in.u32();
        Span extraSpan = in.take(extra);
        if (!in.ok()) return bad(error, "layer record overruns the file");

        Reader ex(extraSpan);
        const uint32_t maskSize = ex.u32();
        Span maskSpan = ex.take(maskSize);
        layer.maskData = maskSpan;
        if (ex.ok() && maskSize >= 18) {
            Reader m(maskSpan);
            Mask &mask = layer.mask;
            mask.present = true;
            mask.rect.top = m.i32();
            mask.rect.left = m.i32();
            mask.rect.bottom = m.i32();
            mask.rect.right = m.i32();
            mask.outside = m.u8();
            const uint8_t flags = m.u8();
            mask.unlinked = flags & 1;
            mask.disabled = flags & 2;
            mask.inverted = flags & 4;
            mask.fromRendering = flags & 8;
            // A vector mask paired with a pixel mask adds a second record before the
            // parameters. Check for enough space for both. Parameters alone can occupy 18
            // bytes.
            if (m.remaining() >= 18 + ((flags & 16) ? 1u : 0u)) {
                const uint8_t real = m.u8();
                mask.realDisabled = real & 2;
                mask.realOutside = m.u8();
                mask.realRect.top = m.i32();
                mask.realRect.left = m.i32();
                mask.realRect.bottom = m.i32();
                mask.realRect.right = m.i32();
                mask.hasReal = m.ok();
            }
            if (flags & 16) {
                const uint8_t parameters = m.u8();
                if (parameters & 1) mask.userDensity = m.u8() / 255.0;
                if (parameters & 2) { const uint64_t v = m.u64(); double d; std::memcpy(&d, &v, 8); mask.userFeather = d; }
                if (parameters & 4) mask.vectorDensity = m.u8() / 255.0;
                if (parameters & 8) { const uint64_t v = m.u64(); double d; std::memcpy(&d, &v, 8); mask.vectorFeather = d; }
            }
            // As with the layer's own rect, an inverted one has no pixels. A mask too large to be
            // one is lost alone; the rest of the document still opens.
            const auto empty = [](const Rect32 &r) { return r.width() < 0 || r.height() < 0; };
            const auto oversize = [](const Rect32 &r) { return r.width() > 300000 || r.height() > 300000; };
            if (empty(mask.rect)) mask.rect = {};
            if (empty(mask.realRect)) mask.realRect = {};
            if (oversize(mask.realRect)) {
                mask.hasReal = false;
                mask.realRect = {};
            }
            if (oversize(mask.rect)) mask = Mask{};
        }
        const uint32_t rangesSize = ex.u32();
        layer.blendingRanges = ex.take(rangesSize);
        const std::size_t nameStart = ex.position();
        const uint8_t nameLength = ex.u8();
        Span nameSpan = ex.take(nameLength);
        if (nameSpan.data) layer.name = macRomanToUtf8(nameSpan.data, nameSpan.size);
        ex.align(nameStart, 4);
        if (!ex.ok()) return bad(error, "layer record overruns itself");

        while (ex.remaining() >= 12) {
            const std::size_t start = ex.position();
            char blockSignature[5];
            ex.key(blockSignature);
            if (std::strcmp(blockSignature, "8BIM") && std::strcmp(blockSignature, "8B64")) {
                ex.fail();
                break;
            }
            InfoBlock block;
            ex.key(block.key);
            const uint64_t size = blockLength(ex, m_big, blockSignature, block.key, m_legacyPsbLengths);
            block.data = ex.take(size);
            if (!ex.ok()) break;
            // Lengths are rounded up by the writer to the block's padding.
            const std::size_t used = ex.position() - start;
            if (used % 2 && ex.remaining()) ex.skip(1);
            layer.info.push_back(block);
        }
        // A damaged trailing block costs the blocks after it, not the document.
        if (const InfoBlock *unicode = layer.find("luni"); unicode && unicode->data.size >= 4) {
            Reader u(unicode->data);
            const uint32_t units = u.u32();
            if (units <= (unicode->data.size - 4) / 2) layer.name = utf16ToUtf8(u.here(), units);
        }
        const InfoBlock *divider = layer.find("lsct");
        if (!divider) divider = layer.find("lsdk");
        if (divider && divider->data.size >= 4) {
            Reader d(divider->data);
            const uint32_t type = d.u32();
            if (type <= 3) layer.section = Section(type);
            if (divider->data.size >= 12) {
                char signature2[5];
                d.key(signature2);
                d.key(layer.sectionKey);
            }
        }
    }
    // Channel data follows all the records, in the same order.
    for (int i = 0; i < count; ++i)
        for (std::size_t c = 0; c < layers[std::size_t(i)].channels.size(); ++c) {
            const uint64_t size = lengths[std::size_t(i)][c];
            layers[std::size_t(i)].channels[c].data = in.take(size);
            if (!in.ok()) return bad(error, "channel data overruns the file");
        }
    m_layers = std::move(layers);
    return true;
}

bool PsdFile::parse(std::string *error) {
    Reader in(Span{m_map, m_size});
    char signature[5];
    in.key(signature);
    if (std::strcmp(signature, "8BPS")) return bad(error, "not a PSD or PSB file");
    const uint16_t version = in.u16();
    if (version != 1 && version != 2) return bad(error, "unknown PSD or PSB version");
    m_big = version == 2;
    in.skip(6);
    m_channels = in.u16();
    const uint32_t height = in.u32(), width = in.u32();
    m_depth = in.u16();
    m_mode = in.u16();
    const uint32_t limit = m_big ? 300000 : 30000;
    if (!in.ok() || m_channels < 1 || m_channels > 99 || !width || !height)
        return bad(error, "impossible image size or channel count");
    if (width > limit || height > limit)
        return bad(error, m_big ? "the image is larger than the PSB format allows (300,000 pixels per side)"
                                : "the image is larger than the PSD format allows (30,000 pixels per side). Use PSB instead");
    if (m_depth != 1 && m_depth != 8 && m_depth != 16 && m_depth != 32) return bad(error, "unknown bit depth");
    switch (m_mode) {
    case kBitmap: case kGrayscale: case kIndexed: case kRGB: case kCMYK: case kMultichannel: case kDuotone: case kLab: break;
    default: return bad(error, "unknown colour mode");
    }
    if (m_mode == kBitmap && m_depth != 1) return bad(error, "bitmap mode must be one bit");
    m_width = int(width);
    m_height = int(height);

    m_colourModeData = in.take(in.u32());
    if (!in.ok()) return bad(error, "colour mode data overruns the file");
    if (m_mode == kIndexed && m_colourModeData.size != 768) return bad(error, "indexed colour table is the wrong size");
    const uint32_t resourceSize = in.u32();
    const Reader resourceStart = in;
    Span resources = in.take(resourceSize);
    if (!in.ok()) return bad(error, "image resources overrun the file");
    // Some third-party exports overstate an ICC record and its enclosing section
    // by two bytes. Only accept that correction when the next signature is
    // exactly there and the remaining records parse to the corrected end.
    // Discard the incomplete profile before any colour processing.
    if (!parseResources(resources) && !m_resources.empty() && m_resources.back().id == 1039) {
        const Span icc = m_resources.back().data;
        const std::size_t tailSize = (resources.data + resources.size) - (icc.data + icc.size);
        if (icc.size >= 132 && icc.size % 2 == 0 && tailSize >= 12 &&
            Reader(icc).u32() == icc.size && !std::memcmp(icc.data + 36, "acsp", 4) &&
            !std::memcmp(icc.data + icc.size - 2, "8BIM", 4)) {
            const auto count = m_resources.size();
            if (parseResources({icc.data + icc.size - 2, tailSize})) {
                m_resources.erase(m_resources.begin() + count - 1);
                in = resourceStart;
                in.skip(resourceSize - 2);
            } else {
                m_resources.resize(count);
            }
        }
    }

    const uint64_t layerAndMask = m_big ? in.u64() : in.u32();
    Span section = in.take(layerAndMask);
    if (!in.ok()) return bad(error, "layer section overruns the file");
    if (!section.empty()) {
        Reader s(section);
        const uint64_t infoSize = m_big ? s.u64() : s.u32();
        Span info = s.take(infoSize);
        if (!s.ok()) return bad(error, "layer info overruns its section");
        if (!parseLayerInfo(info, error)) return false;
        // The global mask, then the document's own blocks.
        const uint32_t globalMask = s.remaining() >= 4 ? s.u32() : 0;
        s.skip(globalMask);
        while (s.ok() && s.remaining() >= 12) {
            const std::size_t start = s.position();
            char blockSignature[5];
            s.key(blockSignature);
            if (std::strcmp(blockSignature, "8BIM") && std::strcmp(blockSignature, "8B64")) break;
            InfoBlock block;
            s.key(block.key);
            const uint64_t size = blockLength(s, m_big, blockSignature, block.key, m_legacyPsbLengths);
            block.data = s.take(size);
            if (!s.ok()) break;
            s.align(start, 4);
            m_globalInfo.push_back(block);
            // 16 and 32-bit documents keep their layers in here.
            if ((!std::strcmp(block.key, "Lr16") || !std::strcmp(block.key, "Lr32") || !std::strcmp(block.key, "Layr")) && m_layers.empty())
                if (!parseLayerInfo(block.data, error)) return false;
        }
    }
    m_merged = in.remaining() ? Span{in.here(), in.remaining()} : Span{};
    parseMergedLayout();
    return true;
}

bool PsdFile::parseMergedLayout() {
    if (m_merged.size < 2) return false;
    Reader in(m_merged);
    m_mergedCompression = in.u16();
    if (m_mergedCompression != 1) return true;
    const std::size_t rows = std::size_t(m_height) * m_channels;
    const std::size_t counters = m_big ? 4 : 2;
    if (rows > in.remaining() / counters) {
        m_mergedCompression = -1;
        return false;
    }
    m_mergedRows.resize(rows);
    std::size_t offset = 2 + rows * counters;
    for (std::size_t r = 0; r < rows; ++r) {
        const std::size_t size = m_big ? in.u32() : in.u16();
        if (size > m_merged.size - std::min(offset, m_merged.size)) {
            m_mergedCompression = -1;
            m_mergedRows.clear();
            return false;
        }
        m_mergedRows[r] = {offset, size};
        offset += size;
    }
    return true;
}

bool PsdFile::decodeChannel(const Channel &channel, int64_t width, int64_t height, float *dest) const {
    return decodeChannelSamples(channel, width, height, m_depth, m_big, dest);
}

bool PsdFile::channelCanHold(const Channel &channel, int64_t width, int64_t height) const {
    return channelDataCanHold(channel, width, height, m_depth, m_big);
}

bool channelDataCanHold(const Channel &channel, int64_t width, int64_t height, int depth, bool big) {
    if (width <= 0 || height <= 0) return true;
    std::size_t row = 0;
    if (!rowBytes(depth, width, &row) || height > (int64_t(1) << 31) || !channel.data.data || channel.data.size < 2) return false;
    const std::size_t bodySize = channel.data.size - 2, rows = std::size_t(height);
    if (!row) return true;
    switch (channel.data.data[0] << 8 | channel.data.data[1]) {
    case 0: return rows <= bodySize / row;
    case 1: {
        // A row counter each, then PackBits, which turns two bytes into at most 128.
        const std::size_t counters = big ? 4 : 2;
        if (rows > bodySize / counters) return false;
        return rows <= (bodySize - rows * counters) * 64 / row + 1;
    }
    // Deflate cannot make more than about 1032 bytes from one.
    case 2: case 3: return rows <= (bodySize + 64) * 1040 / row + 1;
    default: return false;
    }
}

namespace {
std::atomic<std::size_t> g_planeMemory{0};
}
std::size_t planeMemoryLimit() {
    if (const std::size_t set = g_planeMemory.load(std::memory_order_relaxed)) return set;
#if defined(_WIN32)
    const long long pages = oma_physical_pages(), size = oma_page_size();
#else
    const long pages = sysconf(_SC_PHYS_PAGES), size = sysconf(_SC_PAGE_SIZE);
#endif
    return pages > 0 && size > 0 ? std::size_t(pages) / 4 * std::size_t(size) : std::size_t(1) << 32;
}
void setPlaneMemoryLimit(std::size_t bytes) { g_planeMemory.store(bytes, std::memory_order_relaxed); }
void requirePlaneMemory(int64_t width, int64_t height, int planes) {
    if (width <= 0 || height <= 0 || planes <= 0) return;
    const std::size_t limit = planeMemoryLimit() / sizeof(float) / std::size_t(planes);
    if (std::size_t(width) > limit / std::size_t(height)) throw std::bad_alloc();
}

namespace {
// One cursor per simultaneous channel. Keep zlib state across scanlines,
// including when the output ends exactly at the end of a deflate block.
class ChannelRows {
    const uint8_t *body = nullptr;
    std::size_t size = 0, row = 0, offset = 0, counter = 0, counterBytes = 0;
    int compression = -1, depth = 0;
    int64_t width = 0;
    std::vector<uint8_t> line, planes;
    z_stream stream{};
    bool initialized = false, ended = false;

    bool inflateRow() {
        std::size_t done = 0;
        while (done < row) {
            if (ended) return false;
            if (!stream.avail_in && offset < size) {
                stream.next_in = const_cast<Bytef *>(body + offset);
                stream.avail_in = uInt(std::min<std::size_t>(size - offset, 1u << 30));
                offset += stream.avail_in;
            }
            stream.next_out = line.data() + done;
            const uInt chunk = uInt(std::min<std::size_t>(row - done, 1u << 30));
            stream.avail_out = chunk;
            const int result = inflate(&stream, Z_NO_FLUSH);
            if (result != Z_OK && result != Z_STREAM_END) return false;
            ended = result == Z_STREAM_END;
            done += chunk - stream.avail_out;
        }
        return true;
    }
public:
    ChannelRows() = default;
    ChannelRows(const ChannelRows &) = delete;
    ChannelRows &operator=(const ChannelRows &) = delete;
    ~ChannelRows() { if (initialized) inflateEnd(&stream); }

    bool start(Span data, int64_t w, int64_t rows, int bits, bool big,
               std::size_t firstRow = 0, std::size_t firstRleByte = 0) {
        if (!data.data || data.size < 2 || w <= 0 || rows <= 0 || firstRow >= std::size_t(rows) ||
            !rowBytes(bits, w, &row) || !row) return false;
        width = w;
        depth = bits;
        compression = data.data[0] << 8 | data.data[1];
        body = data.data + 2;
        size = data.size - 2;
        if (compression == 0) {
            if (std::size_t(rows) > size / row) return false;
            offset = firstRow * row;
        } else if (compression == 1) {
            counterBytes = big ? 4 : 2;
            if (std::size_t(rows) > size / counterBytes) return false;
            counter = firstRow * counterBytes;
            offset = firstRleByte ? firstRleByte : std::size_t(rows) * counterBytes;
            if (offset > size) return false;
            line.resize(row);
        } else if (compression == 2 || compression == 3) {
            if (std::size_t(rows) > (std::size_t(1) << 40) / row || inflateInit(&stream) != Z_OK) return false;
            initialized = true;
            line.resize(row);
            for (std::size_t y = 0; y < firstRow; ++y) if (!inflateRow()) return false;
        } else return false;
        return true;
    }

    bool read(float *dest) {
        const uint8_t *samples = line.data();
        if (compression == 0) {
            if (row > size - offset) return false;
            samples = body + offset;
            offset += row;
        } else if (compression == 1) {
            if (counterBytes > size - counter) return false;
            std::size_t n = 0;
            for (std::size_t i = 0; i < counterBytes; ++i) n = (n << 8) | body[counter++];
            if (n > size - offset || !unpackBits(body + offset, n, line.data(), row)) return false;
            offset += n;
        } else {
            if (!inflateRow()) return false;
            if (dest && compression == 3) unpredict(line.data(), depth, width, row, planes);
        }
        if (dest) samplesToFloat(samples, depth, width, dest);
        return true;
    }
};
} // namespace

bool decodeChannelSamples(const Channel &channel, int64_t width, int64_t height, int depth, bool big, float *dest) {
    if (depth != 1 && depth != 8 && depth != 16 && depth != 32) return false;
    if (width <= 0 || height <= 0) return true;
    ChannelRows rows;
    if (!dest || !rows.start(channel.data, width, height, depth, big)) return false;
    for (int64_t y = 0; y < height; ++y)
        if (!rows.read(dest + y * width)) return false;
    return true;
}

bool PsdFile::mergedCanHold() const {
    std::size_t row = 0;
    if (m_merged.size < 2 || m_width <= 0 || m_height <= 0 || m_channels <= 0 || !rowBytes(m_depth, m_width, &row)) return false;
    if (!row) return true;
    const std::size_t rows = std::size_t(m_height) * m_channels, bodySize = m_merged.size - 2;
    switch (m_mergedCompression) {
    case 0: return rows <= bodySize / row;
    case 1: {
        const std::size_t counters = rows * (m_big ? 4 : 2);
        return m_mergedRows.size() == rows && counters <= bodySize && rows <= (bodySize - counters) * 64 / row + 1;
    }
    case 2: case 3: return rows <= (bodySize + 64) * 1040 / row + 1;
    default: return false;
    }
}

bool PsdFile::decodeMerged(int plane, float *dest) const {
    if (plane < 0 || plane >= m_channels || !dest || !mergedCanHold()) return false;
    const std::size_t first = std::size_t(plane) * m_height;
    ChannelRows rows;
    if (!rows.start(m_merged, m_width, int64_t(m_channels) * m_height, m_depth, m_big, first,
                    m_mergedCompression == 1 ? m_mergedRows[first].first - 2 : 0)) return false;
    for (int y = 0; y < m_height; ++y)
        if (!rows.read(dest + std::size_t(y) * m_width)) return false;
    // The merged ZIP is a single stream. A damaged tail invalidates the image.
    if (m_mergedCompression >= 2)
        for (int64_t y = 0; y < int64_t(m_channels - plane - 1) * m_height; ++y)
            if (!rows.read(nullptr)) return false;
    return true;
}

bool PsdFile::decodeRows(const Channel *channels, int count, int width, int height, const RowConsumer &consume) const {
    if (count <= 0 || count > 99 || width <= 0 || height <= 0 || !consume) return false;
    if (!channels && (width != m_width || height != m_height || count > m_channels || !mergedCanHold())) return false;
    auto cursors = std::make_unique<ChannelRows[]>(count);
    std::vector<std::vector<float>> planes(count);
    for (int c = 0; c < count; ++c) {
        if (channels && !channelCanHold(channels[c], width, height)) return false;
        const std::size_t first = channels ? 0 : std::size_t(c) * height;
        const std::size_t offset = !channels && m_mergedCompression == 1 ? m_mergedRows[first].first - 2 : 0;
        if (!cursors[c].start(channels ? channels[c].data : m_merged, width,
                              channels ? height : int64_t(m_channels) * height, m_depth, m_big, first, offset)) return false;
        planes[c].resize(width);
    }
    for (int y = 0; y < height; ++y) {
        for (int c = 0; c < count; ++c)
            if (!cursors[c].read(planes[c].data())) return false;
        consume(y, planes);
    }
    if (!channels && m_mergedCompression >= 2)
        for (int64_t y = 0; y < int64_t(m_channels - count) * height; ++y)
            if (!cursors[count - 1].read(nullptr)) return false;
    return true;
}

std::string utf16Name(const uint8_t *data, std::size_t units) { return utf16ToUtf8(data, units); }

}  // namespace oma::psd
