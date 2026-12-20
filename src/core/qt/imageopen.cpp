// Opens flat images into the working space: unassociated linear Rec.709 float.
// Qt decodes the file; colour is ours. sRGB uses the exact curve, and a tagged image
// goes through LCMS in unbounded float, because Qt's conversion rounds 16-bit codes
// together. layered documents arrive with the PSD reader in phase 2.
#include "../smart.h"
#include "../psd/psdimport.h"
#include "../openwork.h"
#include <QBuffer>
#include <QColorSpace>
#include <QFile>
#include <QDir>
#include <QImage>
#include <QImageReader>
#include <QImageWriter>
#include <QSaveFile>
#include <QScopeGuard>
#include <QString>

#include <csetjmp>
#include <cstdio>
extern "C" {
#include <jpeglib.h>
}
#include <sys/stat.h>
#include "../port/stattime.h"
#include <QTemporaryFile>

#include <lcms2.h>
#include <tiffio.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include <stddef.h>
#include <stdint.h>
extern "C" {
#include "../api/bridge.h"
int oma_core_adopt_pixels(const float *rgba, int width, int height, double resolution, const char *path);
int oma_core_open_psd(const char *path);
int oma_doc_open(const char *path);
int oma_core_set_xmp(const char *xml, const char *name);
void oma_core_set_source_icc(const unsigned char *icc, int size);
}
std::string omaFieldsOnlyXmp();   // metadata.cpp
bool omaIsExr(const char *path);   // exropen.cpp
int omaWriteExr(const char *path, const float *rgba, int width, int height, double xres, double yres, const unsigned char *icc, int iccSize,
                const OmaExportOptions *options);
int omaOpenExr(const char *path);
bool omaDecodeExr(const char *path, std::vector<float> &rgba, int *width, int *height);

extern "C" bool oma_core_profile_is_srgb(const unsigned char *icc, std::size_t size) {
    return QColorSpace::fromIccProfile(QByteArray::fromRawData(reinterpret_cast<const char *>(icc), size)) == QColorSpace(QColorSpace::SRgb);
}

// Use the same ICC equivalence as the interface's choice of file processor.
extern "C" bool oma_core_same_rgb_profile(const unsigned char *a, int na, const unsigned char *b, int nb) {
    const QColorSpace source = QColorSpace::fromIccProfile(QByteArray::fromRawData(reinterpret_cast<const char *>(a), na));
    const QColorSpace target = QColorSpace::fromIccProfile(QByteArray::fromRawData(reinterpret_cast<const char *>(b), nb));
    return source.isValid() && source.colorModel() == QColorSpace::ColorModel::Rgb && source == target;
}

static float decodeSrgb(float v) {
    return v <= 0.04045f ? v / 12.92f : float(std::pow((double(v) + 0.055) / 1.055, 2.4));
}

// The linear Rec.709 D65 working profile, as LCMS sees it.
static cmsHPROFILE workingProfile() {
    cmsCIExyY white;
    cmsWhitePointFromTemp(&white, 6504);
    white.x = 0.3127; white.y = 0.3290; white.Y = 1.0;
    const cmsCIExyYTRIPLE primaries = {{0.64, 0.33, 1.0}, {0.30, 0.60, 1.0}, {0.15, 0.06, 1.0}};
    cmsToneCurve *linear = cmsBuildGamma(nullptr, 1.0);
    cmsToneCurve *curves[3] = {linear, linear, linear};
    cmsHPROFILE profile = cmsCreateRGBProfile(&white, &primaries, curves);
    cmsFreeToneCurve(linear);
    return profile;
}

static bool toLinear(const QColorSpace &source, std::vector<float> &samples) {
    if (!source.isValid() || source == QColorSpace(QColorSpace::SRgb)) {
        for (std::size_t i = 0; i < samples.size(); i += 4)
            for (int c = 0; c < 3; ++c) samples[i + c] = decodeSrgb(samples[i + c]);
        return true;
    }
    if (source == QColorSpace(QColorSpace::SRgbLinear)) return true;
    const QByteArray icc = source.iccProfile();
    cmsHPROFILE from = icc.isEmpty() ? nullptr : cmsOpenProfileFromMem(icc.constData(), cmsUInt32Number(icc.size()));
    if (!from) return false;
    cmsHPROFILE to = workingProfile();
    // A grey profile takes one number a pixel, not three: the samples hold the grey in each of
    // red, green and blue, as read.
    const bool grey = cmsGetColorSpace(from) == cmsSigGrayData;
    cmsHTRANSFORM transform = grey ? cmsCreateTransform(from, TYPE_GRAY_FLT, to, TYPE_RGB_FLT, INTENT_RELATIVE_COLORIMETRIC, cmsFLAGS_NOOPTIMIZE)
                                   : cmsCreateTransform(from, TYPE_RGBA_FLT, to, TYPE_RGBA_FLT, INTENT_RELATIVE_COLORIMETRIC,
                                                        cmsFLAGS_COPY_ALPHA | cmsFLAGS_NOOPTIMIZE);
    cmsCloseProfile(from);
    cmsCloseProfile(to);
    if (!transform) return false;
    if (grey) {
        constexpr std::size_t block = 4096;
        float in[block], out[block * 3];
        for (std::size_t at = 0, pixels = samples.size() / 4; at < pixels; at += block) {
            const std::size_t count = std::min(block, pixels - at);
            for (std::size_t i = 0; i < count; ++i) in[i] = samples[(at + i) * 4];
            cmsDoTransform(transform, in, out, cmsUInt32Number(count));
            for (std::size_t i = 0; i < count; ++i) std::memcpy(&samples[(at + i) * 4], out + i * 3, 3 * sizeof(float));
        }
    } else {
        cmsDoTransform(transform, samples.data(), samples.data(), cmsUInt32Number(samples.size() / 4));
    }
    cmsDeleteTransform(transform);
    return true;
}

// The colour space the samples will be read in. Inks have no place in red, green and blue
// samples, so a CMYK image is taken through its own profile to sRGB first, while it is still
// CMYK; without a usable profile it is read as plain inks and called sRGB, as before.
static QColorSpace sourceSpace(QImage &image) {
    if (image.colorSpace().isValid() && image.colorSpace().colorModel() == QColorSpace::ColorModel::Cmyk) {
        const bool floating = image.pixelFormat().typeInterpretation() == QPixelFormat::FloatingPoint;
        QImage converted = image.convertedToColorSpace(QColorSpace(QColorSpace::SRgb), floating ? QImage::Format_RGBA32FPx4 : QImage::Format_RGBA64);
        if (!converted.isNull() && converted.colorSpace().colorModel() == QColorSpace::ColorModel::Rgb) image = std::move(converted);
        else image.setColorSpace(QColorSpace());
    }
    return image.colorSpace();
}

// The Qt TIFF plugin reads 8-bit RGBA through a premultiplied buffer. At
// alpha 1/255 that leaves just two possible values per colour channel.
// Read straight scanlines for this layout, both from files and placed bytes.
// Leave other layouts and orientation handling to the general image reader.
static QImage straightTiff(QIODevice &input) {
    const auto magic = input.peek(4);
    if (magic != QByteArrayLiteral("II*\0") && magic != QByteArrayLiteral("MM\0*")) return {};
    auto read = [](thandle_t h, void *p, tmsize_t n) -> tmsize_t {
        return static_cast<QIODevice *>(h)->read(static_cast<char *>(p), n);
    };
    auto seek = [](thandle_t h, toff_t offset, int whence) -> toff_t {
        auto &device = *static_cast<QIODevice *>(h);
        const qint64 base = whence == SEEK_SET ? 0 : whence == SEEK_CUR ? device.pos() : device.size();
        const auto delta = qint64(offset);
        if (base < 0 || delta < -base || delta > device.size() - base || !device.seek(base + delta)) return toff_t(-1);
        return toff_t(device.pos());
    };
    auto size = [](thandle_t h) -> toff_t { return static_cast<QIODevice *>(h)->size(); };
    std::unique_ptr<TIFFOpenOptions, decltype(&TIFFOpenOptionsFree)> options(TIFFOpenOptionsAlloc(), TIFFOpenOptionsFree);
    if (!options) return {};
    TIFFOpenOptionsSetMaxSingleMemAlloc(options.get(), 64u << 20);
    std::unique_ptr<TIFF, decltype(&TIFFClose)> handle(TIFFClientOpenExt("image", "rm", &input, read,
        [](thandle_t, void *, tmsize_t) -> tmsize_t { return -1; }, seek, [](thandle_t) { return 0; },
        size, nullptr, nullptr, options.get()), TIFFClose);
    TIFF *tif = handle.get();
    if (!tif || TIFFIsTiled(tif)) return {};
    auto field = [tif](uint32_t tag) {
        uint16_t value = 0;
        TIFFGetFieldDefaulted(tif, tag, &value);
        return value;
    };
    uint16_t extras = 0, *types = nullptr;
    uint32_t width = 0, height = 0;
    if (field(TIFFTAG_BITSPERSAMPLE) != 8 || field(TIFFTAG_SAMPLESPERPIXEL) != 4 ||
        field(TIFFTAG_SAMPLEFORMAT) != SAMPLEFORMAT_UINT || field(TIFFTAG_PHOTOMETRIC) != PHOTOMETRIC_RGB ||
        field(TIFFTAG_PLANARCONFIG) != PLANARCONFIG_CONTIG || field(TIFFTAG_ORIENTATION) != ORIENTATION_TOPLEFT ||
        !TIFFGetField(tif, TIFFTAG_EXTRASAMPLES, &extras, &types) || extras != 1 || !types || types[0] != EXTRASAMPLE_UNASSALPHA ||
        !TIFFGetField(tif, TIFFTAG_IMAGEWIDTH, &width) || !TIFFGetField(tif, TIFFTAG_IMAGELENGTH, &height) ||
        !oma::core::OpenWork::rasterFits(width, height) || TIFFScanlineSize64(tif) != width * 4u) return {};
    const int limit = QImageReader::allocationLimit();
    if (limit > 0 && uint64_t(width) * height * 4 > (uint64_t(limit) << 20)) return {};
    QImage image(int(width), int(height), QImage::Format_RGBA8888);
    if (image.isNull()) return {};
    for (uint32_t y = 0; y < height; ++y)
        if (TIFFReadScanline(tif, image.scanLine(int(y)), y, 0) < 0) return {};
    uint32_t length = 0;
    void *bytes = nullptr;
    if (TIFFGetField(tif, TIFFTAG_ICCPROFILE, &length, &bytes) && bytes)
        image.setColorSpace(QColorSpace::fromIccProfile(QByteArray(static_cast<const char *>(bytes), length)));
    if (TIFFGetField(tif, TIFFTAG_XMLPACKET, &length, &bytes) && bytes && length <= (8u << 20))
        image.setText(QStringLiteral("XML:com.adobe.xmp"), QString::fromUtf8(static_cast<const char *>(bytes), length));
    const int unit = field(TIFFTAG_RESOLUTIONUNIT);
    const double factor = unit == RESUNIT_INCH ? 1. / .0254 : unit == RESUNIT_CENTIMETER ? 100. : 0.;
    float dpi = 0;
    if (TIFFGetField(tif, TIFFTAG_XRESOLUTION, &dpi) && dpi * factor > 0 && dpi * factor < INT_MAX)
        image.setDotsPerMeterX(qRound(dpi * factor));
    if (TIFFGetField(tif, TIFFTAG_YRESOLUTION, &dpi) && dpi * factor > 0 && dpi * factor < INT_MAX)
        image.setDotsPerMeterY(qRound(dpi * factor));
    return image;
}

// Read straight samples before applying the source profile. Qt's conversion from
// integer RGBA directly to float rounds translucent RGB through premultiplication.
static bool readSamples(QImage image, std::vector<float> &samples) {
    const bool floating = image.pixelFormat().typeInterpretation() == QPixelFormat::FloatingPoint;
    image.setColorSpace(QColorSpace());
    image = image.convertToFormat(floating ? QImage::Format_RGBA32FPx4 : QImage::Format_RGBA64);
    if (image.isNull()) return false;
    const int width = image.width();
    samples.resize(std::size_t(width) * image.height() * 4);
    for (int y = 0; y < image.height(); ++y) {
        float *out = samples.data() + std::size_t(y) * width * 4;
        if (floating) {
            std::memcpy(out, image.constScanLine(y), std::size_t(width) * 4 * sizeof(float));
        } else {
            const auto *row = reinterpret_cast<const QRgba64 *>(image.constScanLine(y));
            for (int x = 0; x < width; ++x) {
                out[4*x] = row[x].red() / 65535.f;
                out[4*x+1] = row[x].green() / 65535.f;
                out[4*x+2] = row[x].blue() / 65535.f;
                out[4*x+3] = row[x].alpha() / 65535.f;
            }
        }
    }
    return true;
}

// A flat image file decoded small, into working light, without opening it as a document (the
// export dialog's preview of what it wrote). At most max_w x max_h, aspect kept.
int oma_file_preview_linear(const char *path, int maxW, int maxH, float *dest, int *outW, int *outH) {
    if (!path || !dest || maxW < 1 || maxH < 1) return 1;
    const auto name = QString::fromUtf8(path);
    if (name.endsWith(".psd", Qt::CaseInsensitive) || name.endsWith(".psb", Qt::CaseInsensitive))
        return oma::core::previewPsd(path, maxW, maxH, dest, outW, outH) ? 0 : 1;
    if (omaIsExr(path)) {
        // Decoded whole, then sampled down by nearest pixel to fit.
        std::vector<float> full;
        int w = 0, h = 0;
        if (!omaDecodeExr(path, full, &w, &h)) return 1;
        const double scale = std::min({1.0, double(maxW) / w, double(maxH) / h});
        const int ow = std::max(1, int(std::lround(w * scale))), oh = std::max(1, int(std::lround(h * scale)));
        for (int y = 0; y < oh; ++y)
            for (int x = 0; x < ow; ++x) {
                const std::size_t from = (std::size_t(std::min(h - 1, int(y / scale))) * w + std::size_t(std::min(w - 1, int(x / scale)))) * 4;
                std::memcpy(dest + (std::size_t(y) * ow + x) * 4, full.data() + from, 4 * sizeof(float));
            }
        if (outW) *outW = ow;
        if (outH) *outH = oh;
        return 0;
    }
    QImageReader reader(name);
    reader.setAutoTransform(true);
    const QSize full = reader.size();
    if (full.isValid() && (full.width() > maxW || full.height() > maxH))
        reader.setScaledSize(full.scaled(maxW, maxH, Qt::KeepAspectRatio));
    QImage image;
    if (reader.format() == "tiff") {
        QFile input(name);
        if (input.open(QIODevice::ReadOnly)) image = straightTiff(input);
    }
    if (image.isNull()) image = reader.read();
    if (image.isNull()) return 1;
    if (image.width() > maxW || image.height() > maxH) image = image.scaled(maxW, maxH, Qt::KeepAspectRatio, Qt::SmoothTransformation);
    const QColorSpace source = sourceSpace(image);
    const int width = image.width(), height = image.height();
    std::vector<float> samples;
    if (!readSamples(std::move(image), samples) || !toLinear(source, samples)) return 1;
    std::memcpy(dest, samples.data(), samples.size() * sizeof(float));
    if (outW) *outW = width;
    if (outH) *outH = height;
    return 0;
}

bool oma::core::smart::decodeRaster(const uint8_t *data, std::size_t size, Decoded &out, bool nativePixels) {
    if (!data || !size || size > std::size_t(INT32_MAX)) return false;
    // OpenEXR through its own reader (Qt has none): from a private copy of the bytes.
    if (size >= 4 && data[0] == 0x76 && data[1] == 0x2f && data[2] == 0x31 && data[3] == 0x01) {
        QTemporaryFile file(QDir::tempPath() + QStringLiteral("/omaimage-XXXXXX.exr"));
        if (!file.open() || file.write(reinterpret_cast<const char *>(data), qint64(size)) != qint64(size) || !file.flush()) return false;
        return omaDecodeExr(file.fileName().toUtf8().constData(), out.rgba, &out.width, &out.height);
    }
    QBuffer input;
    input.setData(QByteArray::fromRawData(reinterpret_cast<const char *>(data), qsizetype(size)));
    if (!input.open(QIODevice::ReadOnly)) return false;
    QImage image = straightTiff(input);
    if (image.isNull()) {
        // Match File > Open for photos whose orientation is in metadata.
        // A TIFF layout probe can have consumed bytes before deferring to Qt.
        if (!input.seek(0)) return false;
        QImageReader reader(&input);
        reader.setAutoTransform(true);
        image = reader.read();
    }
    if (image.isNull()) return false;
    if (image.dotsPerMeterX() > 0) out.resolution = image.dotsPerMeterX() * .0254;
    const QPixelFormat format = image.pixelFormat();   // as stored, before any change of model
    const QColorSpace source = sourceSpace(image);
    if (nativePixels && format.typeInterpretation() != QPixelFormat::FloatingPoint) {
        out.depth = format.redSize() > 8 || format.alphaSize() > 8 ? 16 : 8;
        const QByteArray icc = source.iccProfile();
        out.sourceEncoding = source.isValid() && source.colorModel() == QColorSpace::ColorModel::Rgb ?
            ColourEncoding::fromProfile(reinterpret_cast<const uint8_t *>(icc.constData()), std::size_t(icc.size()), false) :
            ColourEncoding::srgb();
        if (!out.sourceEncoding) return false;
    }
    out.width = image.width();
    out.height = image.height();
    return readSamples(std::move(image), out.rgba) && (out.sourceEncoding || toLinear(source, out.rgba));
}

// An image as sRGB bytes with straight alpha, for a pattern made from it. Malloc'd; null when the
// file is not an image Qt reads.
extern "C" unsigned char *oma_core_decode_srgb8(const char *path, int *w, int *h) {
    QImageReader reader(QString::fromUtf8(path));
    reader.setAutoTransform(true);
    QImage image = reader.read();
    if (image.isNull() || image.width() > 10000 || image.height() > 10000 || qint64(image.width()) * image.height() > 64000000) return nullptr;
    if (image.colorSpace().isValid() && image.colorSpace() != QColorSpace(QColorSpace::SRgb))
        image.convertToColorSpace(QColorSpace(QColorSpace::SRgb));
    image = image.convertToFormat(QImage::Format_RGBA8888);
    const std::size_t row = std::size_t(image.width()) * 4;
    auto *out = static_cast<unsigned char *>(std::malloc(row * std::size_t(image.height())));
    if (!out) return nullptr;
    for (int y = 0; y < image.height(); ++y) std::memcpy(out + row * std::size_t(y), image.constScanLine(y), row);
    *w = image.width();
    *h = image.height();
    return out;
}

// RGB bytes as a baseline JPEG, for a PSD's thumbnail. Malloc'd; 0 when done.
extern "C" int oma_core_encode_jpeg(const unsigned char *rgb, int w, int h, int quality, unsigned char **out, std::size_t *size) {
    if (!rgb || w < 1 || h < 1 || !out || !size) return 1;
    QImage image(rgb, w, h, w * 3, QImage::Format_RGB888);
    QByteArray bytes;
    QBuffer buffer(&bytes);
    if (!buffer.open(QIODevice::WriteOnly)) return 1;
    QImageWriter writer(&buffer, "jpeg");
    writer.setQuality(quality);
    if (!writer.write(image)) return 1;
    *out = static_cast<unsigned char *>(std::malloc(std::size_t(bytes.size())));
    if (!*out) return 1;
    std::memcpy(*out, bytes.constData(), std::size_t(bytes.size()));
    *size = std::size_t(bytes.size());
    return 0;
}

extern "C" int oma_core_set_open_identity(const char *before, const char *path, const char *input);
extern "C" unsigned oma_core_progress_begin(const char *text, int cancellable);
extern "C" void oma_core_progress_step(double fraction);
extern "C" void oma_core_progress_end(unsigned token);
extern "C" int oma_progress_cancelled(void);
std::string omaColourInputName();   // exropen.cpp
static int openFile(const char *path);

// Opens a file as a document, noting which file it was read from (for the session journal):
// the identity before it was read must still be the file's afterwards.
int oma_doc_open(const char *path) {
    if (!path || !*path) return 1;
    struct stat info;
    char before[128] = "";
    if (stat(path, &info) == 0 && S_ISREG(info.st_mode) && info.st_size > 0)
        std::snprintf(before, sizeof before, "%llu:%lld:%lld.%09ld", (unsigned long long)info.st_ino, (long long)info.st_size,
                      (long long)oma_mtime_seconds(&info), (long)oma_mtime_nanoseconds(&info));
    const std::string input = omaColourInputName();
    const std::string name = std::string(path).substr(std::string(path).rfind('/') == std::string::npos ? 0 : std::string(path).rfind('/') + 1);
    // The editor keeps its scope open through the first canvas draw.
    const unsigned progress = oma::core::OpenWork::active() ? 0 : oma_core_progress_begin(("Opening " + name).c_str(), 0);
    if (progress) oma_core_progress_step(0);
    const int failed = openFile(path);
    if (progress) {
        oma_core_progress_step(1);
        oma_core_progress_end(progress);
    }
    if (failed) return 1;
    oma_core_set_open_identity(before, path, input.c_str());
    return 0;
}

extern "C" int oma_core_import_layers(int from, int into);

// File > Open as Layers: the file read as it would open, its layers then moved into the current
// image in one step. The current image stays current; the file is only read.
int oma_doc_open_layers(const char *path) {
    const int target = oma_docs_current();
    if (target < 0 || !path || !*path) return 1;
    const int before = oma_docs_count();
    if (openFile(path)) {
        while (oma_docs_count() > before) oma_docs_close(oma_docs_count() - 1);
        // Re-selecting the same tab dirties the entire canvas, which would
        // schedule another full render after a failed layer import.
        if (oma_docs_current() != target) oma_docs_select(target);
        return 1;
    }
    if (oma_docs_count() != before + 1) return 1;
    return oma_core_import_layers(before, target);
}

static int openFile(const char *path) {
    using oma::core::OpenWork;
    if (!path || !*path) return 1;
    const QString file = QString::fromUtf8(path);
    bool layered = false, exr = false, oversize = false;
    QImage image;
    const auto read = [&] {
        QFile probe(file);
        if (!probe.open(QIODevice::ReadOnly)) return;
        layered = probe.peek(4) == QByteArrayLiteral("8BPS");
        if (!layered) image = straightTiff(probe);
        probe.close();
        if (layered || !image.isNull()) return;
        exr = omaIsExr(path);
        if (exr) return;
        QImageReader reader(file);
        reader.setAutoTransform(true);
        // Check the header before allocating the decoded image and float planes.
        // Some codecs only know the size after reading, so check again below.
        const auto size = reader.size();
        if (size.isValid() && !OpenWork::rasterFits(size.width(), size.height())) {
            oversize = true;
            return;
        }
        image = reader.read();
    };
    {
        // Qt's limit is process-wide. Change it on the owning thread and
        // restore it even if the read is cancelled. The largest accepted
        // image at four float channels needs 4096 MiB.
        const int previous = QImageReader::allocationLimit();
        constexpr int maxMiB = 4096;
        const bool raise = previous > 0 && previous < maxMiB;
        if (raise) QImageReader::setAllocationLimit(maxMiB);
        const auto restore = qScopeGuard([=] {
            if (raise) QImageReader::setAllocationLimit(previous);
        });
        OpenWork::run(OpenWork::Reading, read);
    }
    if (layered) return oma_core_open_psd(path);
    if (exr) return omaOpenExr(path);
    if (oversize) return OpenWork::rejectRasterSize();
    if (image.isNull()) return 1;
    if (!OpenWork::rasterFits(image.width(), image.height())) return OpenWork::rejectRasterSize();
    const QByteArray xmp = image.text(QStringLiteral("XML:com.adobe.xmp")).toUtf8();
    const double resolution = image.dotsPerMeterX() > 0 ? image.dotsPerMeterX() * 0.0254 : 72.0;
    const int width = image.width(), height = image.height();
    std::vector<float> samples;
    QColorSpace source;
    bool converted = false;
    OpenWork::run(OpenWork::Colour, [&] {
        source = sourceSpace(image);
        converted = readSamples(std::move(image), samples) && toLinear(source, samples);
    });
    if (!converted) return 1;
    if (oma_core_adopt_pixels(samples.data(), width, height, resolution, path)) return 1;
    if (source.isValid() && source.colorModel() == QColorSpace::ColorModel::Rgb) {
        const QByteArray icc = source.iccProfile();
        oma_core_set_source_icc(reinterpret_cast<const unsigned char *>(icc.constData()), icc.size());
    }
    // The file's own metadata comes with it, not as an edit.
    if (!xmp.isEmpty()) oma_core_set_xmp(xmp.constData(), nullptr);
    return 0;
}

// TIFF through libtiff: float or integer samples, LZW or Deflate with a predictor, unassociated
// alpha, resolution and the ICC profile. Written beside the destination, then renamed into place.
static int writeTiff(const char *path, const float *rgba, int width, int height, const unsigned char *icc, int iccSize,
                     const OmaExportOptions *options) {
    const int bits = options->bits == 32 ? 32 : options->bits == 16 ? 16 : 8;
    const int samples = options->alpha ? 4 : 3;
    const std::string temporary = std::string(path) + ".writing";
    TIFF *tiff = TIFFOpen(temporary.c_str(), "w");
    if (!tiff) return 1;
    TIFFSetField(tiff, TIFFTAG_IMAGEWIDTH, uint32_t(width));
    TIFFSetField(tiff, TIFFTAG_IMAGELENGTH, uint32_t(height));
    TIFFSetField(tiff, TIFFTAG_SAMPLESPERPIXEL, uint16_t(samples));
    TIFFSetField(tiff, TIFFTAG_BITSPERSAMPLE, uint16_t(bits));
    TIFFSetField(tiff, TIFFTAG_SAMPLEFORMAT, uint16_t(bits == 32 ? SAMPLEFORMAT_IEEEFP : SAMPLEFORMAT_UINT));
    TIFFSetField(tiff, TIFFTAG_PHOTOMETRIC, uint16_t(PHOTOMETRIC_RGB));
    TIFFSetField(tiff, TIFFTAG_PLANARCONFIG, uint16_t(PLANARCONFIG_CONTIG));
    if (samples == 4) {
        const uint16_t extra[] = {EXTRASAMPLE_UNASSALPHA};
        TIFFSetField(tiff, TIFFTAG_EXTRASAMPLES, uint16_t(1), extra);
    }
    const uint16_t compression = options->compression == 1 ? COMPRESSION_LZW : options->compression == 2 ? COMPRESSION_ADOBE_DEFLATE : COMPRESSION_NONE;
    TIFFSetField(tiff, TIFFTAG_COMPRESSION, compression);
    if (compression != COMPRESSION_NONE) TIFFSetField(tiff, TIFFTAG_PREDICTOR, uint16_t(bits == 32 ? PREDICTOR_FLOATINGPOINT : PREDICTOR_HORIZONTAL));
    TIFFSetField(tiff, TIFFTAG_ROWSPERSTRIP, TIFFDefaultStripSize(tiff, 0));
    double xres = 72, yres = 72;
    oma_image_get_resolution(&xres, &yres);
    TIFFSetField(tiff, TIFFTAG_XRESOLUTION, float(xres));
    TIFFSetField(tiff, TIFFTAG_YRESOLUTION, float(yres));
    TIFFSetField(tiff, TIFFTAG_RESOLUTIONUNIT, uint16_t(RESUNIT_INCH));
    if (icc && iccSize > 0) TIFFSetField(tiff, TIFFTAG_ICCPROFILE, uint32_t(iccSize), icc);
    std::vector<uint8_t> row(std::size_t(width) * samples * (bits / 8));
    bool ok = true;
    for (int y = 0; y < height && ok; ++y) {
        const float *in = rgba + std::size_t(y) * width * 4;
        for (int x = 0; x < width; ++x)
            for (int c = 0; c < samples; ++c) {
                const float v = in[x * 4 + c];
                const std::size_t i = std::size_t(x) * samples + c;
                if (bits == 32) std::memcpy(row.data() + i * 4, &v, 4);
                else if (bits == 16) {
                    const uint16_t s = uint16_t(std::lround(std::clamp(v, 0.f, 1.f) * 65535.f));
                    std::memcpy(row.data() + i * 2, &s, 2);
                } else row[i] = uint8_t(std::lround(std::clamp(v, 0.f, 1.f) * 255.f));
            }
        ok = TIFFWriteScanline(tiff, row.data(), uint32_t(y), 0) >= 0;
    }
    TIFFClose(tiff);
    if (!ok || std::rename(temporary.c_str(), path) != 0) {
        std::remove(temporary.c_str());
        return 1;
    }
    return 0;
}

// The pixels written in the format the file's name says (PNG, JPEG, WebP, TIFF, OpenEXR), with
// each format's usual settings: OpenEXR and TIFF keep floats, the others 8 bits.
int oma_doc_write_output(const char *path, const float *rgba, const unsigned char *icc, int iccSize, int linear) {
    if (!path) return 1;
    const QString name = QString::fromUtf8(path).toLower();
    int format = -1;
    if (name.endsWith(QStringLiteral(".png"))) format = 0;
    else if (name.endsWith(QStringLiteral(".jpg")) || name.endsWith(QStringLiteral(".jpeg"))) format = 1;
    else if (name.endsWith(QStringLiteral(".webp"))) format = 2;
    else if (name.endsWith(QStringLiteral(".tif")) || name.endsWith(QStringLiteral(".tiff"))) format = 3;
    else if (name.endsWith(QStringLiteral(".exr"))) format = 4;
    if (format < 0) return 1;
    const OmaExportOptions options{format, 92, format >= 3 ? 32 : 8, format == 4 ? 1 : 6, 0, 0, 0, format != 1, 0};
    return oma_doc_write_output_options(path, rgba, icc, iccSize, linear, &options);
}

namespace {
struct JpegError {
    jpeg_error_mgr manager;
    jmp_buf jump;
};
void jpegFail(j_common_ptr info) { longjmp(reinterpret_cast<JpegError *>(info->err)->jump, 1); }

// The 8-bit YCbCr whose decode (JFIF, as libjpeg's decoder) lands nearest an RGB colour: plain
// rounding of the forward transform can leave a code off (204, 51, 26 comes back 205, 51, 27,
// where 204, 50, 26 is reachable).
void nearestYCbCr(const uint8_t *rgb, uint8_t *out) {
    const double r = rgb[0], g = rgb[1], b = rgb[2];
    const int y0 = int(std::lround(.299 * r + .587 * g + .114 * b));
    const int cb0 = int(std::lround(-.168736 * r - .331264 * g + .5 * b + 128));
    const int cr0 = int(std::lround(.5 * r - .418688 * g - .081312 * b + 128));
    int best = 1 << 30;
    for (int dy = -1; dy <= 1; ++dy)
        for (int db = -1; db <= 1; ++db)
            for (int dr = -1; dr <= 1; ++dr) {
                const int y = std::clamp(y0 + dy, 0, 255), cb = std::clamp(cb0 + db, 0, 255), cr = std::clamp(cr0 + dr, 0, 255);
                const int R = std::clamp(int(std::lround(y + 1.402 * (cr - 128))), 0, 255);
                const int G = std::clamp(int(std::lround(y - .344136 * (cb - 128) - .714136 * (cr - 128))), 0, 255);
                const int B = std::clamp(int(std::lround(y + 1.772 * (cb - 128))), 0, 255);
                const int e = (R - rgb[0]) * (R - rgb[0]) + (G - rgb[1]) * (G - rgb[1]) + (B - rgb[2]) * (B - rgb[2]);
                if (e < best) {
                    best = e;
                    out[0] = uint8_t(y);
                    out[1] = uint8_t(cb);
                    out[2] = uint8_t(cr);
                }
            }
}
}  // namespace

// JPEG: quality, progressive; full-resolution colour at quality 90 and above; density, the
// profile and XMP as markers.
bool writeJpeg(const QImage &source, const OmaExportOptions &options, const QByteArray &icc, const QByteArray &xmp, double xres, double yres,
               QByteArray *out) {
    const QImage image = source.convertToFormat(QImage::Format_RGB888);
    if (image.isNull()) return false;
    jpeg_compress_struct info;
    JpegError error;
    info.err = jpeg_std_error(&error.manager);
    error.manager.error_exit = jpegFail;
    unsigned char *memory = nullptr;
    unsigned long size = 0;
    if (setjmp(error.jump)) {
        jpeg_destroy_compress(&info);
        std::free(memory);
        return false;
    }
    jpeg_create_compress(&info);
    jpeg_mem_dest(&info, &memory, &size);
    info.image_width = JDIMENSION(image.width());
    info.image_height = JDIMENSION(image.height());
    info.input_components = 3;
    info.in_color_space = JCS_YCbCr;
    jpeg_set_defaults(&info);
    jpeg_set_colorspace(&info, JCS_YCbCr);
    jpeg_set_quality(&info, std::clamp(options.quality, 1, 100), TRUE);
    if (options.quality >= 90)
        for (int c = 0; c < 3; ++c) info.comp_info[c].h_samp_factor = info.comp_info[c].v_samp_factor = 1;
    if (options.progressive) jpeg_simple_progression(&info);
    info.density_unit = 1;
    info.X_density = UINT16(std::clamp(std::lround(xres), 1L, 65535L));
    info.Y_density = UINT16(std::clamp(std::lround(yres), 1L, 65535L));
    info.write_JFIF_header = TRUE;
    jpeg_start_compress(&info, TRUE);
    if (!icc.isEmpty()) jpeg_write_icc_profile(&info, reinterpret_cast<const JOCTET *>(icc.constData()), unsigned(icc.size()));
    if (!xmp.isEmpty()) {
        QByteArray marker("http://ns.adobe.com/xap/1.0/", 29);
        marker += xmp;
        if (marker.size() <= 65533) jpeg_write_marker(&info, JPEG_APP0 + 1, reinterpret_cast<const JOCTET *>(marker.constData()), unsigned(marker.size()));
    }
    std::vector<uint8_t> row(std::size_t(image.width()) * 3);
    while (info.next_scanline < info.image_height) {
        const uint8_t *in = image.constScanLine(int(info.next_scanline));
        for (int x = 0; x < image.width(); ++x) nearestYCbCr(in + x * 3, row.data() + x * 3);
        JSAMPROW rows[1] = {row.data()};
        jpeg_write_scanlines(&info, rows, 1);
    }
    jpeg_finish_compress(&info);
    jpeg_destroy_compress(&info);
    *out = QByteArray(reinterpret_cast<const char *>(memory), qsizetype(size));
    std::free(memory);
    return true;
}

// Writes pixels the caller has already put in the output colour space.
int oma_doc_write_output_options(const char *path, const float *rgba, const unsigned char *icc, int iccSize, int linear,
                                 const OmaExportOptions *options) {
    return oma_pixels_write_output(path, rgba, oma_doc_width(), oma_doc_height(), icc, iccSize, linear, options);
}

int oma_pixels_write_output(const char *path, const float *rgba, int width, int height, const unsigned char *icc,
                            int iccSize, int, const OmaExportOptions *options) {
    if (!path || !rgba || !options) return 1;
    if (width < 1 || height < 1 || options->format < 0 || options->format > 4) return 1;
    if (options->format == 4) {
        double xres = 72, yres = 72;
        oma_image_get_resolution(&xres, &yres);
        return omaWriteExr(path, rgba, width, height, xres, yres, icc, iccSize, options);
    }
    if (options->format == 3) return writeTiff(path, rgba, width, height, icc, iccSize, options);
    const bool deep = options->bits > 8 && options->format == 0;
    QImage image(width, height, deep ? QImage::Format_RGBA64 : QImage::Format_RGBA8888);
    if (image.isNull()) return 1;
    for (int y = 0; y < height; ++y) {
        const float *in = rgba + std::size_t(y) * width * 4;
        if (deep) {
            auto *out = reinterpret_cast<quint16 *>(image.scanLine(y));
            for (int i = 0; i < width * 4; ++i) out[i] = quint16(std::lround(std::clamp(in[i], 0.f, 1.f) * 65535.f));
        } else {
            uchar *out = image.scanLine(y);
            for (int i = 0; i < width * 4; ++i) out[i] = uchar(std::lround(std::clamp(in[i], 0.f, 1.f) * 255.f));
        }
    }
    if (icc && iccSize > 0)
        image.setColorSpace(QColorSpace::fromIccProfile(QByteArray::fromRawData(reinterpret_cast<const char *>(icc), iccSize)));
    double xres = 72, yres = 72;
    oma_image_get_resolution(&xres, &yres);
    image.setDotsPerMeterX(int(std::lround(xres / 0.0254)));
    image.setDotsPerMeterY(int(std::lround(yres / 0.0254)));
    // As XMP: the authored description fields alone (1), or the document's whole packet (2).
    if (options->metadata == 1) {
        const std::string fields = omaFieldsOnlyXmp();
        if (!fields.empty()) image.setText(QStringLiteral("XML:com.adobe.xmp"), QString::fromStdString(fields));
    } else if (options->metadata == 2) {
        char *xml = oma_doc_metadata_xml();
        if (xml && *xml) image.setText(QStringLiteral("XML:com.adobe.xmp"), QString::fromUtf8(xml));
        std::free(xml);
    }
    static const char *formats[] = {"png", "jpeg", "webp"};
    QSaveFile file(QString::fromUtf8(path));
    if (!file.open(QIODevice::WriteOnly)) return 1;
    // JPEG through libjpeg itself: each pixel's YCbCr chosen to come back nearest its colour.
    if (options->format == 1) {
        QByteArray bytes;
        const QByteArray profile = icc && iccSize > 0 ? QByteArray(reinterpret_cast<const char *>(icc), iccSize) : QByteArray();
        if (!writeJpeg(image, *options, profile, image.text(QStringLiteral("XML:com.adobe.xmp")).toUtf8(), xres, yres, &bytes)) return 1;
        if (file.write(bytes) != bytes.size()) return 1;
        return file.commit() ? 0 : 1;
    }
    QImageWriter writer(&file, formats[options->format]);
    // Qt's PNG writer takes its zlib level from quality: 100 none, 0 the most.
    if (options->format == 0) writer.setQuality(100 - std::clamp(options->compression, 0, 9) * 100 / 9);
    if (options->format == 1) {
        writer.setQuality(options->quality);
        writer.setProgressiveScanWrite(options->progressive != 0);
    }
    // WebP at quality 100 is its lossless coding.
    if (options->format == 2) writer.setQuality(options->lossless ? 100 : std::min(options->quality, 99));
    if (!writer.write(image)) return 1;
    return file.commit() ? 0 : 1;
}
