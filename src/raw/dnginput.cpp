// SPDX-License-Identifier: GPL-3.0-or-later
// This product includes DNG technology under license by Adobe.
#include "dnginput.h"
#include "dng_jxl.h"
#include <tiffio.h>
#include <array>
#include <cerrno>
#include <sys/stat.h>
#include <unistd.h>
#if defined(_WIN32)
#include "../port/winshim.h"
#endif

namespace omaraw {
namespace {
constexpr uint16_t linearRaw = 34892;
constexpr uint16_t jpegXl = 52546;
constexpr uint16_t columnInterleave = 52547;
constexpr uint64_t maxBlock = 512ull << 20;
constexpr uint64_t maxImage = 1ull << 30;
constexpr uint64_t maxBuffer = 2ull << 30;

int quiet(TIFF *, void *, const char *, const char *, va_list) { return 1; }

// Find the primary sensor or LinearRaw image. The first directory is often
// just a small, fully rendered JPEG. Never develop that as the RAW.
bool selectRaw(TIFF *tif) {
    uint8_t *version = nullptr;
    if (!TIFFGetField(tif, TIFFTAG_DNGVERSION, &version) || !version || version[0] != 1) return false;
    std::vector<uint64_t> children;
    uint64_t best = 0, area = 0;
    auto consider = [&] {
        uint32_t type = 0, w = 0, h = 0;
        uint16_t photo = 0;
        TIFFGetField(tif, TIFFTAG_SUBFILETYPE, &type);
        if (type || !TIFFGetField(tif, TIFFTAG_PHOTOMETRIC, &photo) ||
            (photo != PHOTOMETRIC_CFA && photo != linearRaw)) return;
        TIFFGetField(tif, TIFFTAG_IMAGEWIDTH, &w);
        TIFFGetField(tif, TIFFTAG_IMAGELENGTH, &h);
        if (uint64_t(w)*h > area) {
            area = uint64_t(w)*h;
            best = TIFFCurrentDirOffset(tif);
        }
    };
    for (unsigned i = 0; i < 32; ++i) {
        consider();
        uint16_t n = 0;
        uint64_t *offsets = nullptr;
        if (TIFFGetField(tif, TIFFTAG_SUBIFD, &n, &offsets) && offsets) {
            if (children.size()+n > 128) return false;
            children.insert(children.end(), offsets, offsets+n);
        }
        if (!TIFFReadDirectory(tif)) break;
    }
    for (auto offset : children)
        if (offset && TIFFSetSubDirectory(tif, offset)) consider();
    return best && TIFFSetSubDirectory(tif, best);
}

struct Layout {
    uint32_t width = 0, height = 0, tw = 0, th = 0;
    uint16_t channels = 1, bits = 0, compression = 0, format = SAMPLEFORMAT_UINT;
    bool tiled = false;
    bool jxl() const { return compression == jpegXl || compression == COMPRESSION_JXL; }
    bool floating() const { return format == SAMPLEFORMAT_IEEEFP; }
    unsigned outputBits() const { return jxl() ? (floating() ? 32 : 16) : bits; }
    unsigned stride() const { return channels * (outputBits()/8); }
    uint64_t size() const { return uint64_t(width) * height * stride(); }

    bool read(TIFF *tif) {
        uint16_t planar = 0, photo = 0;
        if (!TIFFGetField(tif, TIFFTAG_IMAGEWIDTH, &width) || !TIFFGetField(tif, TIFFTAG_IMAGELENGTH, &height)
            || !TIFFGetField(tif, TIFFTAG_BITSPERSAMPLE, &bits) || !TIFFGetField(tif, TIFFTAG_PHOTOMETRIC, &photo)
            || !TIFFGetFieldDefaulted(tif, TIFFTAG_SAMPLESPERPIXEL, &channels)
            || !TIFFGetFieldDefaulted(tif, TIFFTAG_PLANARCONFIG, &planar)) return false;
        TIFFGetFieldDefaulted(tif, TIFFTAG_SAMPLEFORMAT, &format);
        if (planar != PLANARCONFIG_CONTIG || (channels != 1 && !(channels == 3 && photo == linearRaw)) ||
            !width || !height || width > 65535 || height > 65535) return false;
        if (floating()) {
            if (bits != 16 && bits != 32) return false;
        } else if (format != SAMPLEFORMAT_UINT || bits < 8 || bits > 16 || (!jxl() && bits != 8 && bits != 16)) return false;

        tiled = TIFFIsTiled(tif);
        if (tiled) {
            if (!TIFFGetField(tif, TIFFTAG_TILEWIDTH, &tw) || !TIFFGetField(tif, TIFFTAG_TILELENGTH, &th)) return false;
        } else {
            tw = width;
            if (!TIFFGetFieldDefaulted(tif, TIFFTAG_ROWSPERSTRIP, &th)) return false;
            th = std::min(th, height);
        }
        if (!tw || !th || tw > 65536 || th > 65536 || size() > maxImage || uint64_t(tw)*th*stride() > maxBlock)
            return false;
        const uint64_t blocks = uint64_t((width+tw-1)/tw) * ((height+th-1)/th);
        return blocks <= 262144 && blocks == (tiled ? TIFFNumberOfTiles(tif) : TIFFNumberOfStrips(tif));
    }
};

// Only rewrite the storage entries in an in-memory copy. Keep the raw
// directory at its original offset, so SubIFD, camera calibration, crop,
// orientation, EXIF and all out-of-line values retain their references.
using Entry = std::array<uint8_t, 12>;
struct Order {
    bool big;
    uint32_t get(const uint8_t *p, int n) const {
        uint32_t v = 0;
        for (int i=0; i<n; ++i) v = (v << 8) | p[big ? i : n-1-i];
        return v;
    }
    void put(uint8_t *p, uint32_t v, int n) const {
        for (int i=0; i<n; ++i) { p[big ? n-1-i : i] = uint8_t(v); v >>= 8; }
    }
    uint16_t tag(const Entry &e) const { return uint16_t(get(e.data(),2)); }
    Entry value(uint16_t key, uint32_t v, uint16_t type = TIFF_LONG, uint32_t count = 1) const {
        Entry e{};
        put(&e[0],key,2);
        put(&e[2],type,2);
        put(&e[4],count,4);
        put(&e[8],v,type == TIFF_SHORT && count == 1 ? 2 : 4);
        return e;
    }
};

bool singleStrip(const Layout &layout, TIFF *tif, std::vector<uint8_t> &input, size_t sourceBytes,
                 size_t pixels, uint32_t &rows, uint32_t &columns) {
    const Order order{bool(TIFFIsBigEndian(tif))};
    const auto offset = TIFFCurrentDirOffset(tif);
    if (offset < 8 || offset > sourceBytes || sourceBytes-offset < 6) return false;
    uint8_t *const ifd = input.data()+offset;
    const uint32_t count = order.get(ifd,2);
    if (count > 4096 || count*12+6 > sourceBytes-offset) return false;
    const uint32_t next = order.get(ifd+2+count*12,4);
    std::vector<Entry> entries;
    bool white = false;
    for (uint32_t i=0; i<count; ++i) {
        Entry e;
        std::memcpy(e.data(),ifd+2+i*12,e.size());
        const auto key = order.tag(e);
        switch (key) {
        case TIFFTAG_COMPRESSION: case TIFFTAG_PREDICTOR: case TIFFTAG_FILLORDER:
        case TIFFTAG_TILEWIDTH: case TIFFTAG_TILELENGTH: case TIFFTAG_TILEOFFSETS: case TIFFTAG_TILEBYTECOUNTS:
        case TIFFTAG_ROWSPERSTRIP: case TIFFTAG_STRIPOFFSETS: case TIFFTAG_STRIPBYTECOUNTS:
        case TIFFTAG_BITSPERSAMPLE:
            continue;
        case TIFFTAG_ROWINTERLEAVEFACTOR: case columnInterleave: {
            const auto type = order.get(&e[2],2);
            if ((type != TIFF_LONG && type != TIFF_SHORT) || order.get(&e[4],4) != 1) return false;
            (key == columnInterleave ? columns : rows) = order.get(&e[8],type == TIFF_SHORT ? 2 : 4);
            continue;
        }
        case TIFFTAG_SUBTILEBLOCKSIZE:
            if (order.get(&e[2],2) != TIFF_SHORT || order.get(&e[4],4) != 2 ||
                order.get(&e[8],2) != 1 || order.get(&e[10],2) != 1) return false;
            continue;
        case TIFFTAG_WHITELEVEL: white = true; break;
        }
        entries.push_back(e);
    }
    if (!rows || !columns || rows > layout.height || columns > layout.width) return false;
    const auto depth = layout.outputBits();
    const auto bitsOffset = uint32_t(pixels-8);
    for (unsigned c=0; c<layout.channels; ++c) order.put(input.data()+bitsOffset+c*2,depth,2);
    entries.push_back(order.value(TIFFTAG_BITSPERSAMPLE,layout.channels == 1 ? depth : bitsOffset,TIFF_SHORT,layout.channels));
    if (!white && layout.bits < depth && !layout.floating())
        entries.push_back(order.value(TIFFTAG_WHITELEVEL,(1u<<layout.bits)-1));
    entries.push_back(order.value(TIFFTAG_COMPRESSION,COMPRESSION_NONE,TIFF_SHORT));
    entries.push_back(order.value(TIFFTAG_STRIPOFFSETS,uint32_t(pixels)));
    entries.push_back(order.value(TIFFTAG_STRIPBYTECOUNTS,uint32_t(layout.size())));
    if (entries.size() < count) entries.push_back(order.value(TIFFTAG_ROWSPERSTRIP,layout.height));
    if (entries.size() > count) return false;
    std::sort(entries.begin(),entries.end(),[&](const Entry &a,const Entry &b){ return order.tag(a)<order.tag(b); });
    order.put(ifd,uint32_t(entries.size()),2);
    std::memcpy(ifd+2,entries.data(),entries.size()*12);
    order.put(ifd+2+entries.size()*12,next,4);
    return true;
}

std::vector<uint32_t> unpackOrder(uint32_t length, uint32_t factor) {
    std::vector<uint32_t> out(length);
    for (uint32_t i=0; i<length; ++i) out[oma_dng::interleavedIndex(i,length,factor)] = i;
    return out;
}

bool unpack(const Layout &layout, TIFF *tif, std::vector<uint8_t> &input) {
    struct stat st{};
    const int fd = TIFFFileno(tif);
    if (fd < 0 || fstat(fd,&st) || !S_ISREG(st.st_mode) || st.st_size < 8 ||
        uint64_t(st.st_size) > maxBuffer-layout.size()-16) return false;
    const size_t fileBytes = size_t(st.st_size);
    // Reject a partial copy before reserving space for the full camera frame.
    const uint32_t blocks = layout.tiled ? TIFFNumberOfTiles(tif) : TIFFNumberOfStrips(tif);
    for (uint32_t i=0; i<blocks; ++i) {
        const auto offset = TIFFGetStrileOffset(tif,i), length = TIFFGetStrileByteCount(tif,i);
        if (offset < 8 || !length || length > maxBlock || offset > fileBytes || length > fileBytes-offset) return false;
    }
    const size_t pixels = ((fileBytes+7) & ~size_t(7)) + 8;
    input.resize(pixels+size_t(layout.size()));
    for (size_t done=0; done<fileBytes;) {
        const ssize_t n = pread(fd,input.data()+done,fileBytes-done,off_t(done));
        if (n<0 && errno == EINTR) continue;
        if (n<=0) return false;
        done+=size_t(n);
    }
    uint32_t rows = 1, columns = 1;
    if (!singleStrip(layout,tif,input,fileBytes,pixels,rows,columns)) return false;
    const auto row = unpackOrder(layout.height,rows), column = unpackOrder(layout.width,columns);
    const unsigned stride = layout.stride(), sample = layout.outputBits()/8;
    std::vector<uint8_t> block;
    uint32_t index = 0;
    for (uint32_t y=0; y<layout.height; y+=layout.th) {
        const uint32_t h = std::min(layout.th,layout.height-y);
        const uint32_t bh = layout.tiled ? layout.th : h;
        for (uint32_t x=0; x<layout.width; x+=layout.tw,++index) {
            const uint32_t w = std::min(layout.tw,layout.width-x);
            const size_t bytes = size_t(layout.tw)*bh*stride;
            if (layout.jxl()) {
                const auto offset = TIFFGetStrileOffset(tif,index), length = TIFFGetStrileByteCount(tif,index);
                if (!oma_dng::decodeJxl(input.data()+offset,size_t(length),layout.tw,bh,layout.channels,
                                        layout.bits,layout.floating(),block) || block.size()!=bytes) return false;
            } else {
                block.resize(bytes);
                const auto got = layout.tiled ? TIFFReadEncodedTile(tif,index,block.data(),tmsize_t(bytes))
                                              : TIFFReadEncodedStrip(tif,index,block.data(),tmsize_t(bytes));
                if (got != tmsize_t(bytes)) return false;
            }
            // Both codecs return native-endian samples. LibRaw will interpret
            // the replacement strip using the byte order of the original DNG.
            if (TIFFIsByteSwapped(tif) && sample>1)
                for (size_t i=0; i<bytes; i+=sample) std::reverse(block.data()+i,block.data()+i+sample);
            for (uint32_t r=0; r<h; ++r) {
                const auto *src = block.data()+size_t(r)*layout.tw*stride;
                auto *dst = input.data()+pixels+size_t(row[y+r])*layout.width*stride;
                if (columns == 1) std::memcpy(dst+size_t(x)*stride,src,size_t(w)*stride);
                else for (uint32_t u=0; u<w; ++u) std::memcpy(dst+size_t(column[x+u])*stride,src+size_t(u)*stride,stride);
            }
        }
    }
    return true;
}
} // namespace

bool prepareDng(const std::string &path, std::vector<uint8_t> &input, std::string &error) {
    input.clear();
    using Options = std::unique_ptr<TIFFOpenOptions,decltype(&TIFFOpenOptionsFree)>;
    Options opts(TIFFOpenOptionsAlloc(),TIFFOpenOptionsFree);
    if (!opts) return true;
    TIFFOpenOptionsSetMaxSingleMemAlloc(opts.get(),64u<<20);
    TIFFOpenOptionsSetErrorHandlerExtR(opts.get(),quiet,nullptr);
    TIFFOpenOptionsSetWarningHandlerExtR(opts.get(),quiet,nullptr);
    std::unique_ptr<TIFF,decltype(&TIFFClose)> tif(TIFFOpenExt(path.c_str(),"rmc",opts.get()),TIFFClose);
    if (!tif || TIFFIsBigTIFF(tif.get()) || !selectRaw(tif.get())) return true;
    Layout layout;
    if (!TIFFGetField(tif.get(),TIFFTAG_COMPRESSION,&layout.compression)) return true;
    if (!layout.jxl() && layout.compression != COMPRESSION_ADOBE_DEFLATE &&
        layout.compression != COMPRESSION_DEFLATE && layout.compression != COMPRESSION_LZW) return true;
    // Some DNG predictors are private to the format. Leave these to
    // LibRaw rather than interpreting the prediction residuals as pixels.
    if (!layout.jxl()) {
        uint16_t predictor = PREDICTOR_NONE;
        TIFFGetFieldDefaulted(tif.get(),TIFFTAG_PREDICTOR,&predictor);
        if (predictor!=PREDICTOR_NONE && predictor!=PREDICTOR_HORIZONTAL && predictor!=PREDICTOR_FLOATINGPOINT) return true;
    }
    if (!layout.read(tif.get())) {
        if (!layout.jxl()) return true;
        error="This JPEG XL DNG has an unsupported layout or exceeds the RAW size limit.";
        return false;
    }
    if (!unpack(layout,tif.get(),input)) {
        error=layout.jxl() ? "The JPEG XL data in this DNG could not be decoded. Check that the original was copied completely."
                           : "The compressed DNG data could not be decoded. Check that the original was copied completely.";
        return false;
    }
    return true;
}
} // namespace omaraw
