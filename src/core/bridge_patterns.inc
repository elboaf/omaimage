// The pattern library: stock tiles and the user's own in the profile's patterns folder (legacy's
// .pat, and images, which edits save as .pat copies), the Patterns panel's drafts, and the tile
// the Paint Bucket fills with. Included after bridge_library.inc.

#include "patterns.h"

// The interface's image decoder, when the app is linked with it: sRGB bytes, straight alpha.
extern "C" unsigned char *oma_core_decode_srgb8(const char *path, int *w, int *h) __attribute__((weak));

namespace oma::core {
using PatternEntryPtr = std::shared_ptr<const Resource<Pattern>>;
}  // namespace oma::core

namespace bridge {

inline bool imageExtension(const std::string &ext) {
    for (const char *e : {".png", ".jpg", ".jpeg", ".tif", ".tiff", ".webp", ".bmp", ".gif", ".tga"})
        if (ext == e) return true;
    return false;
}

template <>
struct Traits<Pattern> {
    static constexpr const char *folder = "patterns", *noun = "pattern";
    static constexpr const char *unreadable = "That file is not a pattern or an image OmaImage can read.";
    static const std::string &name(const Pattern &p) { return p.name; }
    static void rename(Pattern &p, const std::string &name) { p.name = name; }
    static std::vector<Pattern> read(const fs::path &path) {
        const std::string ext = lowerExtension(path);
        Pattern p;
        if (ext == ".pat") {
            std::string bytes;
            if (readWhole(path, &bytes) && readPat(bytes, &p)) return {p};
            return {};
        }
        if (!imageExtension(ext) || !oma_core_decode_srgb8) return {};
        int w = 0, h = 0;
        unsigned char *rgba = oma_core_decode_srgb8(path.string().c_str(), &w, &h);
        if (!rgba) return {};
        p.name = path.stem().string();
        p.width = w;
        p.height = h;
        if (w > 0 && h > 0) p.rgba.assign(rgba, rgba + std::size_t(w) * h * 4);
        std::free(rgba);
        return p.valid() ? std::vector<Pattern>{p} : std::vector<Pattern>{};
    }
    static std::string write(const Pattern &p) { return writePat(p); }
    static const char *extension(const Pattern &) { return ".pat"; }
    static bool sameKind(const Pattern &, const Pattern &) { return true; }
    static std::vector<Pattern> stock() { return stockPatterns(); }
};

inline Library<Pattern> g_patterns;

// The current tile, for the Paint Bucket.
inline PatternEntryPtr currentPattern() { return g_patterns.get().current; }

// A tile fitted to max_w by max_h (and grown to it when smaller), as linear sRGB with straight alpha.
inline int patternThumbnailLinear(const Pattern &p, int maxW, int maxH, float *dest, int *outW, int *outH) {
    if (!p.valid() || !dest || maxW < 1 || maxH < 1) return 1;
    const double scale = std::min(double(maxW) / p.width, double(maxH) / p.height);
    const int w = std::max(1, std::min(maxW, int(std::floor(p.width * scale)))), h = std::max(1, std::min(maxH, int(std::floor(p.height * scale))));
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            // The tile's pixels this one covers, coverage-weighted.
            const int sx0 = int(std::floor(x / scale)), sx1 = std::max(sx0 + 1, std::min(p.width, int(std::floor((x + 1) / scale))));
            const int sy0 = int(std::floor(y / scale)), sy1 = std::max(sy0 + 1, std::min(p.height, int(std::floor((y + 1) / scale))));
            double sum[4] = {0, 0, 0, 0};
            int n = 0;
            for (int sy = std::min(sy0, p.height - 1); sy < sy1; ++sy)
                for (int sx = std::min(sx0, p.width - 1); sx < sx1; ++sx, ++n) {
                    const uint8_t *s = &p.rgba[(std::size_t(sy) * p.width + sx) * 4];
                    const double a = s[3] / 255.0;
                    for (int k = 0; k < 3; ++k) sum[k] += srgbDecode(s[k] / 255.f) * a;
                    sum[3] += a;
                }
            float *d = dest + (std::size_t(y) * w + x) * 4;
            for (int k = 0; k < 3; ++k) d[k] = sum[3] > 0 ? float(sum[k] / sum[3]) : 0.f;
            d[3] = n ? float(sum[3] / n) : 0.f;
        }
    if (outW) *outW = w;
    if (outH) *outH = h;
    return 0;
}

// A pattern's tile in the document's values, and its greys.
struct PreparedTile {
    int w = 0, h = 0;
    std::vector<float> rgba, grey;
};
inline PreparedTile prepareTile(const DocumentState &state, const Pattern &p) {
    PreparedTile t;
    t.w = p.width;
    t.h = p.height;
    const std::size_t n = std::size_t(t.w) * t.h;
    t.rgba.resize(n * 4);
    t.grey.resize(n);
    for (std::size_t i = 0; i < n; ++i) {
        const uint8_t *s = &p.rgba[i * 4];
        double srgb[3];
        for (int k = 0; k < 3; ++k) {
            srgb[k] = s[k] / 255.0;
            t.rgba[i * 4 + std::size_t(k)] = srgbDecode(float(srgb[k]));
        }
        t.rgba[i * 4 + 3] = 1;
        t.grey[i] = float(grey(srgb));
    }
    state.encoding->fromLinear(t.rgba.data(), n);
    for (std::size_t i = 0; i < n; ++i) t.rgba[i * 4 + 3] = p.rgba[i * 4 + 3] / 255.f;
    return t;
}

}  // namespace

// A private tile the Patterns panel edits, with the tile it began as.
struct OmaPatternDraft {
    Pattern tile, original;
    PatternEntryPtr source;
};

extern "C" {

int oma_pattern_count(void);
#if BRIDGE_HERE
int oma_pattern_count(void) { return g_patterns.count(); }
#endif
const char *oma_pattern_name(int i);
#if BRIDGE_HERE
const char *oma_pattern_name(int i) {
    const PatternEntryPtr entry = g_patterns.at(i);
    return entry ? entry->data.name.c_str() : nullptr;
}
#endif

float *oma_pattern_capture(int selection, int *w, int *h, char *message, int size);
#if BRIDGE_HERE
float *oma_pattern_capture(int selection, int *w, int *h, char *message, int size) {
    return captureImage(selection, false, w, h, message, size);
}
#endif

OmaPatternDraft *oma_pattern_draft_new(const unsigned char *rgba, int w, int h);
#if BRIDGE_HERE
OmaPatternDraft *oma_pattern_draft_new(const unsigned char *rgba, int w, int h) {
    if (!rgba || w < 1 || h < 1 || w > 10000 || h > 10000 || uint64_t(w) * h > 64000000) return nullptr;
    auto *draft = new OmaPatternDraft;
    draft->tile.name = "Custom Pattern";
    draft->tile.width = w;
    draft->tile.height = h;
    draft->tile.rgba.assign(rgba, rgba + std::size_t(w) * h * 4);
    draft->original = draft->tile;
    return draft;
}
#endif
OmaPatternDraft *oma_pattern_draft_edit(int index);
#if BRIDGE_HERE
OmaPatternDraft *oma_pattern_draft_edit(int index) {
    const PatternEntryPtr entry = g_patterns.at(index);
    if (!entry || !entry->data.valid()) return nullptr;
    auto *draft = new OmaPatternDraft;
    draft->tile = draft->original = entry->data;
    draft->source = entry;
    return draft;
}
#endif
// Images stay images: edits of one save as .pat copies.
int oma_pattern_draft_can_update(OmaPatternDraft *draft);
#if BRIDGE_HERE
int oma_pattern_draft_can_update(OmaPatternDraft *draft) { return draft && g_patterns.canUpdate(draft->source, draft->tile); }
#endif
unsigned char *oma_pattern_draft_pixels(OmaPatternDraft *draft, int *w, int *h);
#if BRIDGE_HERE
unsigned char *oma_pattern_draft_pixels(OmaPatternDraft *draft, int *w, int *h) {
    if (!draft || !w || !h || !draft->tile.valid()) return nullptr;
    auto *out = static_cast<unsigned char *>(std::malloc(draft->tile.rgba.size()));
    if (!out) return nullptr;
    std::copy(draft->tile.rgba.begin(), draft->tile.rgba.end(), out);
    *w = draft->tile.width;
    *h = draft->tile.height;
    return out;
}
#endif
int oma_pattern_draft_replace(OmaPatternDraft *draft, const unsigned char *rgba, int w, int h);
#if BRIDGE_HERE
int oma_pattern_draft_replace(OmaPatternDraft *draft, const unsigned char *rgba, int w, int h) {
    if (!draft || !rgba || w < 1 || h < 1 || w > 10000 || h > 10000 || uint64_t(w) * h > 64000000) return 1;
    draft->tile.width = w;
    draft->tile.height = h;
    draft->tile.rgba.assign(rgba, rgba + std::size_t(w) * h * 4);
    return 0;
}
#endif
void oma_pattern_draft_reset(OmaPatternDraft *draft);
#if BRIDGE_HERE
void oma_pattern_draft_reset(OmaPatternDraft *draft) {
    if (draft) draft->tile = draft->original;
}
#endif
void oma_pattern_draft_free(OmaPatternDraft *draft);
#if BRIDGE_HERE
void oma_pattern_draft_free(OmaPatternDraft *draft) { delete draft; }
#endif
int oma_pattern_draft_preview(OmaPatternDraft *draft, int maxW, int maxH, float *dest, int *w, int *h);
#if BRIDGE_HERE
int oma_pattern_draft_preview(OmaPatternDraft *draft, int maxW, int maxH, float *dest, int *w, int *h) {
    return draft ? patternThumbnailLinear(draft->tile, maxW, maxH, dest, w, h) : 1;
}
#endif
int oma_pattern_draft_save(OmaPatternDraft *draft, const char *name, int asCopy, char *message, int size);
#if BRIDGE_HERE
int oma_pattern_draft_save(OmaPatternDraft *draft, const char *name, int asCopy, char *message, int size) {
    if (!draft) {
        say(message, size, "Capture a pattern first.");
        return -1;
    }
    const PatternEntryPtr saved = g_patterns.save(draft->tile, draft->source, asCopy != 0, name, message, size);
    if (!saved) return -1;
    g_patterns.current = saved;
    return g_patterns.index(saved);
}
#endif
int oma_pattern_draft_checkpoint(OmaPatternDraft *draft, const char *path, char *message, int size);
#if BRIDGE_HERE
int oma_pattern_draft_checkpoint(OmaPatternDraft *draft, const char *path, char *message, int size) {
    say(message, size, "");
    if (!draft || !path || path[0] != '/' || lowerExtension(path) != ".pat") {
        say(message, size, "Choose a new native file for this resource snapshot.");
        return 1;
    }
    Pattern copy = draft->tile;
    if (copy.name.empty()) copy.name = "Recovery draft";
    if (!writeExclusive(path, writePat(copy))) {
        say(message, size, "The resource snapshot could not be written.");
        return 1;
    }
    return 0;
}
#endif
OmaPatternDraft *oma_pattern_draft_restore(const char *path, char *message, int size);
#if BRIDGE_HERE
OmaPatternDraft *oma_pattern_draft_restore(const char *path, char *message, int size) {
    say(message, size, "");
    std::string bytes;
    Pattern p;
    if (!readSnapshot(path, {".pat"}, &bytes) || !readPat(bytes, &p)) {
        say(message, size, "The resource snapshot is incomplete, too large or invalid.");
        return nullptr;
    }
    auto *draft = new OmaPatternDraft;
    draft->tile = draft->original = p;
    return draft;
}
#endif

}  // extern "C"
