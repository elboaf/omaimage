// The interface's engine functions for documents, layers and undo, on src/core.
// Runs on the document thread, as the interface already guarantees.
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include "../port/stattime.h"
#include <unistd.h>
#ifdef __GLIBC__
#include <malloc.h>
#endif

#include <algorithm>
#include <unordered_map>
#include <chrono>
#include <ctime>
#include <cstdio>
#include <map>
#include <deque>
#include <thread>
#include <cctype>
#include <cfloat>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <functional>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

#include "../common/parallel.h"
#include "document.h"
#include "scratcherror.h"
#include "psd/psdfile.h"
#include "psd/psdimport.h"
#include "psd/psdoriginal.h"
#include "psd/psdwrite.h"
#include "psd/artboardcanvas.h"
#include "psd/linked.h"
#include "psd/vectormask.h"
#include "smart.h"
#include "openwork.h"
#include "psd/nativecolour.h"
#include "styleedit.h"
#include "stylepresets.h"
#include "adjust/adjust.h"
#include "filters/adjedit.h"
#include "filters/ops.h"
#include "filters/gaussiancost.h"
#include "filters/params.h"
#include "filters/psadjust.h"
#include "filters/pssmart.h"
#include "filters/psmenu.h"
#include "comps.h"
#include "sha256.h"
#include "selection.h"
#include "paths.h"
#include "segment.h"
#include <glib.h>
#include <pango/pangocairo.h>
#include <pango/pangofc-fontmap.h>
#include <fontconfig/fontconfig.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include <fontconfig/fcfreetype.h>
#include FT_MULTIPLE_MASTERS_H

#include "text/fonts.h"
#include "text/textlayout.h"
#include "text/typewrite.h"

extern "C" {
#include <stddef.h>
#include "api/bridge.h"
#include "api/omaprojection.h"
#include "api/toolstack.h"
}

std::string omaFieldsOnlyXmp() __attribute__((weak));

using namespace oma::core;

// The bridge compiles as several translation units (bridge_part1.cpp ...): each one includes all of
// this, so every type and helper is the same in each (helpers and shared state are inline, one
// copy for the program), and compiles only its own part's extern "C" definitions: BRIDGE_HERE.
// This file itself is part 0, with what is written here; the included files are given a part each.
#ifndef BRIDGE_PART
#define BRIDGE_PART 0
#endif
#define BRIDGE_HERE (BRIDGE_PART == 0)
namespace bridge {}
using namespace bridge;

namespace bridge {

enum class SourceRedraw { Replaced, Edited, Opened };
inline bool redrawPlacements(DocumentState &state, const SmartSource &source, std::string *error, SourceRedraw why = SourceRedraw::Replaced);
inline bool prepareRawExport(DocumentState &state, const std::shared_ptr<const ColourEncoding> &target, int bits, std::string &error);
// Ends the gestures and canvas sessions of the document in front (defined after the tools).
inline void leaveDocument();
// A warp shown but not yet applied becomes its history step (defined with the Warp tool).
inline void settleWarp();
inline bool prepareNativeContentsExport(DocumentState &state, std::string &error);

struct Handlers {
    OmaMessageFunc message = nullptr; void *messageData = nullptr;
    OmaBusyFunc busy = nullptr; void *busyData = nullptr;
    OmaDirtyFunc dirty = nullptr; void *dirtyData = nullptr;
    OmaProgressFunc progress = nullptr; void *progressData = nullptr;
    OmaResizedFunc resized = nullptr; void *resizedData = nullptr;
    OmaResizedFunc guides = nullptr; void *guidesData = nullptr;
    OmaLayersChangedFunc layers = nullptr; void *layersData = nullptr;
};

struct Engine {
    Handlers handlers;
    std::vector<std::unique_ptr<Document>> documents;
    int current = -1;
    int nextDocumentId = 1;
    int nextUntitled = 1;      // "Untitled 1", "Untitled 2": a new image's name until it is saved
    int nextItemId = 1;
    int historyStates = 50;
    int interpolation = 3;
    int threads = 0;
    int tileCacheMb = 0;
    uint64_t historySerial = 0;
    std::vector<int> maskTargets;    // layers whose mask, not pixels, is the paint target (view state, not undone)
    int filterMaskTarget = -1;       // the Smart Object whose shared Smart Filter mask is the paint target, or -1
    OmaStats stats{};
    double pressureGamma = 1.0;
    double axes[4] = {0, 0, 0, 0};
    bool blurEnabled = true, blurAccepted = false;
    OmaGpuBlurHook blurHook = nullptr;
    OmaGpuBlurPlanHook blurPlanHook = nullptr;
    bool adaptiveBlurPlan = false;
    filters::GaussianCosts blurCosts;
    void *blurPlanUser = nullptr;
    void *blurUser = nullptr;
    int blurWidth = 0, blurHeight = 0;
    double foreground[3] = {0, 0, 0};
    double background[3] = {1, 1, 1};
    bool started = false;
    std::string text;      // backs a returned const char *
};

inline Engine &engine() {
    static Engine instance;
    return instance;
}

inline Document *doc() {
    Engine &e = engine();
    return e.current >= 0 && e.current < int(e.documents.size()) ? e.documents[e.current].get() : nullptr;
}

inline Document *docAt(int index) {
    Engine &e = engine();
    return index >= 0 && index < int(e.documents.size()) ? e.documents[index].get() : nullptr;
}

// Whether the pointer is still one of the open documents (a session may outlive its document).
inline bool documentOpen(const Document *d) {
    for (const auto &document : engine().documents)
        if (document.get() == d) return d != nullptr;
    return false;
}

inline void forgetDocumentFilters(const Document &d);

inline const Layer *layerById(int id) {
    Document *d = doc();
    return d ? findLayer(d->state(), id) : nullptr;
}

// Tells the interface what the last edit changed. Handlers queue; they never call back.
inline void notify(bool layersChanged = true) {
    Engine &e = engine();
    Document *d = doc();
    if (d) {
        const Rect area = d->takeDirty();
        if (!area.empty() && e.handlers.dirty) e.handlers.dirty(area.x, area.y, area.w, area.h, e.handlers.dirtyData);
    }
    if (layersChanged && e.handlers.layers) e.handlers.layers(e.handlers.layersData);
}

inline void notifyWhole() {
    Engine &e = engine();
    if (Document *d = doc()) {
        d->takeDirty();
        if (e.handlers.dirty) e.handlers.dirty(0, 0, d->state().width, d->state().height, e.handlers.dirtyData);
    }
    if (e.handlers.layers) e.handlers.layers(e.handlers.layersData);
    // Undo, redo, a canvas change or another document: the guides drawn may differ.
    if (e.handlers.guides) e.handlers.guides(e.handlers.guidesData);
}

inline void postMessage(int severity, const char *domain, const std::string &text) {
    const auto &handlers = engine().handlers;
    if (handlers.message) {
        if (std::getenv("OMA_MESSAGE_TRACE")) std::fprintf(stderr, "message [%s] %s\n", domain, text.c_str());
        handlers.message(severity, domain, text.c_str(), handlers.messageData);
    }
}

inline void refuse(const std::string &why) {
    postMessage(OMA_MSG_WARNING, "core", why);
}

// The list that holds a layer, and its index there.
inline const std::vector<LayerPtr> *ownerList(const DocumentState &state, int id, int *index) {
    const std::vector<int> path = layerPath(state, id);
    if (path.empty()) return nullptr;
    const std::vector<LayerPtr> *list = &state.layers;
    for (std::size_t i = 0; i + 1 < path.size(); ++i) list = &(*list)[path[i]]->children;
    if (index) *index = path.back();
    return list;
}

int parentOf(const DocumentState &state, int id);
// A layer's locks with its groups': a group's lock holds everything in it.
inline int inheritedLocks(const DocumentState &state, int id) {
    int locks = 0;
    for (int at = id; at >= 0; at = parentOf(state, at))
        if (const Layer *l = findLayer(state, at)) locks |= l->locks;
    if (locks & kLockAll) locks |= kLockPixels | kLockPosition;   // Lock All holds its place and its pixels too
    return locks;
}
inline int parentOf(const DocumentState &state, int id) {
    const std::vector<int> path = layerPath(state, id);
    if (path.size() < 2) return -1;
    const std::vector<LayerPtr> *list = &state.layers;
    int parent = -1;
    for (std::size_t i = 0; i + 1 < path.size(); ++i) {
        parent = (*list)[path[i]]->id;
        list = &(*list)[path[i]]->children;
    }
    return parent;
}

// Physical memory of this computer; a cgroup limit applies on Linux only.
#if defined(_WIN32)
#include "../port/winshim.h"
inline std::size_t physicalMemoryBytes() { return std::size_t(oma_physical_pages()) * std::size_t(oma_page_size()); }
#else
inline std::size_t physicalMemoryBytes() { return std::size_t(sysconf(_SC_PHYS_PAGES)) * std::size_t(sysconf(_SC_PAGE_SIZE)); }
#endif

// The tightest memory limit on this process's cgroup or its ancestors; 0 when there is none.
#if !defined(_WIN32)
inline std::size_t cgroupMemoryLimit() {
    std::size_t bytes = 0;
    std::ifstream cgroup("/proc/self/cgroup");
    std::string line;
    while (std::getline(cgroup, line)) {
        if (line.rfind("0::", 0) != 0) continue;
        std::string path = "/sys/fs/cgroup" + line.substr(3);
        // Any ancestor's limit applies.
        while (path.size() >= std::strlen("/sys/fs/cgroup")) {
            std::ifstream limit(path + "/memory.max");
            std::size_t value = 0;
            if (limit >> value && value > 0) bytes = bytes ? std::min(bytes, value) : value;
            const std::size_t slash = path.find_last_of('/');
            if (slash == std::string::npos || path == "/sys/fs/cgroup") break;
            path.resize(slash);
        }
    }
    return bytes;
}
#endif // !defined(_WIN32)

// Physical memory, or this process's cgroup limit when that is lower.
inline std::size_t usableMemoryBytes() {
#if !defined(_WIN32)
    const std::size_t limit = cgroupMemoryLimit();
    return limit ? std::min(physicalMemoryBytes(), limit) : physicalMemoryBytes();
#else
    return physicalMemoryBytes();
#endif
}

// A third of what is available: pixels, the composite and undo share this budget.
inline std::size_t defaultTileBudget() { return usableMemoryBytes() / 3; }

// Sorted top to bottom, ancestors of other selected layers only.
inline std::vector<int> selectedRoots(const DocumentState &state) {
    std::vector<int> roots;
    forEachLayer(state, [&](const Layer &layer) {
        if (std::find(state.selected.begin(), state.selected.end(), layer.id) == state.selected.end()) return;
        for (int id : roots)
            if (const Layer *root = findLayer(state, id); root && isDescendant(*root, layer.id)) return;
        roots.push_back(layer.id);
    });
    return roots;
}

inline float srgbEncode(float v) {
    v = std::clamp(v, 0.f, 1.f);
    return v <= 0.0031308f ? v * 12.92f : 1.055f * std::pow(v, 1.f / 2.4f) - 0.055f;
}

inline float srgbDecode(float v) { return v <= 0.04045f ? v / 12.92f : std::pow((v + 0.055f) / 1.055f, 2.4f); }

inline void fitSize(int w, int h, int maxW, int maxH, int *outW, int *outH) {
    const double scale = std::min(double(maxW) / std::max(w, 1), double(maxH) / std::max(h, 1));
    *outW = std::max(1, int(std::lround(w * std::min(scale, 1.0))));
    *outH = std::max(1, int(std::lround(h * std::min(scale, 1.0))));
}

// Aspect-fit, area averaged in premultiplied light, unassociated linear float out.
inline void thumbnail(const std::function<void(const Rect &, float *)> &read, int w, int h, int maxW, int maxH,
               float *dest, int *outW, int *outH) {
    int tw, th;
    fitSize(w, h, maxW, maxH, &tw, &th);
    // Column x used to land in floor(x * tw / w). Compute those same bin
    // boundaries once and average in scan order within each output row.
    std::vector<int> edges(std::size_t(tw) + 1);
    for (int x = 0; x <= tw; ++x) edges[x] = int(((long long)x * w + tw - 1) / tw);
    oma::eachRow(th, [&](int ty) {
        const int y0 = int((long long)ty * h / th), y1 = std::max(y0 + 1, int((long long)(ty + 1) * h / th));
        std::vector<float> line(std::size_t(w) * 4);
        std::vector<double> sums(std::size_t(tw) * 4);
        for (int y = y0; y < y1; ++y) {
            read({0, y, w, 1}, line.data());
            for (int tx = 0; tx < tw; ++tx) {
                double *sum = sums.data() + std::size_t(tx) * 4;
                for (int x = edges[tx]; x < edges[tx + 1]; ++x) {
                    const float *p = line.data() + std::size_t(x) * 4;
                    for (int c = 0; c < 3; ++c) sum[c] += double(p[c]) * p[3];
                    sum[3] += p[3];
                }
            }
        }
        for (int tx = 0; tx < tw; ++tx) {
            const double *sum = sums.data() + std::size_t(tx) * 4;
            const double count = double(edges[tx + 1] - edges[tx]) * (y1 - y0);
            float *out = dest + (std::size_t(ty) * tw + tx) * 4;
            for (int c = 0; c < 3; ++c) out[c] = sum[3] > 0 ? float(sum[c] / sum[3]) : 0.f;
            out[3] = count > 0 ? float(sum[3] / count) : 0.f;
        }
    }, std::size_t(w) * h >= 65536);
    if (outW) *outW = tw;
    if (outH) *outH = th;
}

inline void layerRead(const Layer &layer, const Rect &rect, float *dest) { layer.pixels.read(rect, dest); }

inline LayerPtr cloneTree(const Layer &source, const std::string &name) {
    auto copy = std::make_shared<Layer>(source);
    copy->id = engine().nextItemId++;
    if (!name.empty()) copy->name = name;
    for (auto &child : copy->children) child = cloneTree(*child, "");
    return copy;
}

// A new image-sized layer holding the composite of the given layers.
inline std::shared_ptr<Layer> flattened(const DocumentState &state, std::vector<LayerPtr> layers, const std::string &name) {
    DocumentState part;
    part.width = state.width;
    part.height = state.height;
    part.encoding = state.encoding;
    part.compositeLevels = state.compositeLevels;
    part.layers = std::move(layers);
    auto merged = std::make_shared<Layer>();
    merged->id = engine().nextItemId++;
    merged->name = name;
    merged->pixels = Surface(state.width, state.height);
    compositeInto(part, {0, 0, state.width, state.height}, merged->pixels);
    return merged;
}

}  // namespace

extern "C" {

// ---- engine ----

void oma_engine_set_message_handler(OmaMessageFunc fn, void *data);
#if BRIDGE_HERE
void oma_engine_set_message_handler(OmaMessageFunc fn, void *data) { engine().handlers.message = fn; engine().handlers.messageData = data; }
#endif
void oma_engine_set_busy_handler(OmaBusyFunc fn, void *data);
#if BRIDGE_HERE
void oma_engine_set_busy_handler(OmaBusyFunc fn, void *data) { engine().handlers.busy = fn; engine().handlers.busyData = data; }
#endif
void oma_engine_set_dirty_handler(OmaDirtyFunc fn, void *data);
#if BRIDGE_HERE
void oma_engine_set_dirty_handler(OmaDirtyFunc fn, void *data) { engine().handlers.dirty = fn; engine().handlers.dirtyData = data; }
#endif
void oma_engine_set_progress_handler(OmaProgressFunc fn, void *data);
#if BRIDGE_HERE
void oma_engine_set_progress_handler(OmaProgressFunc fn, void *data) { engine().handlers.progress = fn; engine().handlers.progressData = data; }
#endif
void oma_engine_set_resized_handler(OmaResizedFunc fn, void *data);
#if BRIDGE_HERE
void oma_engine_set_resized_handler(OmaResizedFunc fn, void *data) { engine().handlers.resized = fn; engine().handlers.resizedData = data; }
#endif
void oma_engine_set_guides_handler(OmaResizedFunc fn, void *data);
#if BRIDGE_HERE
void oma_engine_set_guides_handler(OmaResizedFunc fn, void *data) { engine().handlers.guides = fn; engine().handlers.guidesData = data; }
#endif
void oma_layers_set_changed_handler(OmaLayersChangedFunc fn, void *data);
#if BRIDGE_HERE
void oma_layers_set_changed_handler(OmaLayersChangedFunc fn, void *data) { engine().handlers.layers = fn; engine().handlers.layersData = data; }
#endif

}  // extern "C"

// ---- Progress ------------------------------------------------------------------------------
// A long operation's progress, shown by the interface's card. The first level begun owns it;
// levels begun inside it (a file's decoder inside an open) show their own words and may allow
// Cancel, and their end goes back to the level below. An end that is late (its level already
// gone) changes nothing, and nothing but the owner's end ends the card. Only the owner's thread
// calls the interface; steps reach it at most every 50 ms.
namespace bridge {
struct ProgressLevel {
    unsigned token;
    std::string text;
    bool cancellable;
};
struct ProgressState {
    std::vector<ProgressLevel> levels;
    std::thread::id owner;
    unsigned next = 0;
    bool cancelRequested = false, lastCancelled = false;
    std::chrono::steady_clock::time_point lastStep{};
    double lastFraction = -1;
};
inline ProgressState &progressState() {
    static ProgressState s;
    return s;
}
inline void progressCall(int active, double fraction, const char *text) {
    const Engine &e = engine();
    if (e.handlers.progress && std::this_thread::get_id() == progressState().owner) e.handlers.progress(active, fraction, text, e.handlers.progressData);
}
}  // namespace

extern "C" {

unsigned oma_core_progress_begin(const char *text, int cancellable);
#if BRIDGE_HERE
unsigned oma_core_progress_begin(const char *text, int cancellable) {
    ProgressState &p = progressState();
    if (p.levels.empty()) {
        p.owner = std::this_thread::get_id();   // the thread that begins it owns it
        p.cancelRequested = false;
        p.lastStep = {};
        p.lastFraction = -1;
    } else if (std::this_thread::get_id() != p.owner) {
        return 0;   // a worker does not take the card
    }
    const unsigned token = ++p.next;
    p.levels.push_back({token, text ? text : "", cancellable != 0});
    progressCall(1, -1, p.levels.back().text.c_str());
    return token;
}
#endif

void oma_core_progress_step(double fraction);
#if BRIDGE_HERE
void oma_core_progress_step(double fraction) {
    ProgressState &p = progressState();
    if (p.levels.empty() || std::this_thread::get_id() != p.owner) return;
    const auto now = std::chrono::steady_clock::now();
    if (fraction < 1 && fraction >= p.lastFraction && fraction - p.lastFraction < .1 && now - p.lastStep < std::chrono::milliseconds(50)) return;
    p.lastStep = now;
    p.lastFraction = fraction;
    progressCall(1, fraction, nullptr);
}
#endif

// After an open publishes its document, later canvas events may keep the
// card moving but must never accept a cancellation for an installed tab.
void oma_core_open_published(unsigned token);
#if BRIDGE_HERE
void oma_core_open_published(unsigned token) {
    auto &p = progressState();
    if (!token || p.levels.empty() || p.levels.back().token != token || p.owner != std::this_thread::get_id()) return;
    p.levels.back().cancellable = false;
    p.lastStep = {};
}
#endif

void oma_core_progress_end(unsigned token);
#if BRIDGE_HERE
void oma_core_progress_end(unsigned token) {
    ProgressState &p = progressState();
    const auto at = std::find_if(p.levels.begin(), p.levels.end(), [&](const ProgressLevel &l) { return l.token == token; });
    if (!token || at == p.levels.end()) return;   // late: its level is gone
    p.levels.erase(at, p.levels.end());
    if (p.levels.empty()) {
        p.lastCancelled = p.cancelRequested;
        p.cancelRequested = false;
        progressCall(0, 1, "");
    } else {
        progressCall(1, -1, p.levels.back().text.c_str());
    }
}
#endif

int oma_progress_active(void);
#if BRIDGE_HERE
int oma_progress_active(void) { return progressState().levels.empty() ? 0 : 1; }
#endif
int oma_progress_cancellable(void);
#if BRIDGE_HERE
int oma_progress_cancellable(void) {
    const ProgressState &p = progressState();
    return !p.levels.empty() && p.levels.back().cancellable ? 1 : 0;
}
#endif
void oma_progress_cancel(void);
#if BRIDGE_HERE
void oma_progress_cancel(void) {
    if (oma_progress_cancellable()) progressState().cancelRequested = true;
}
#endif
int oma_progress_cancelled(void);
#if BRIDGE_HERE
int oma_progress_cancelled(void) {
    const ProgressState &p = progressState();
    return (p.levels.empty() ? p.lastCancelled : p.cancelRequested) ? 1 : 0;
}
#endif

// Every running OmaImage holds a shared lock on its profile's oma-cache.lock; clearing the disk
// cache needs it alone, so another window on the same profile keeps the cache as it is.
inline int g_cacheLease = -1;
inline std::string engineProfileDir() {
    for (const char *name : {"GIMP3_DIRECTORY", "OMAIMAGE_GIMP_DIR"})
        if (const char *v = getenv(name); v && *v) return v;
    const char *config = getenv("XDG_CONFIG_HOME");
    const char *home = getenv("HOME");
    return (config && *config ? std::string(config) : std::string(home ? home : "/tmp") + "/.config") + "/omaimage/engine";
}

int oma_engine_init(const char *);
#if BRIDGE_HERE
int oma_engine_init(const char *) {
    engine().started = true;
    if (g_cacheLease < 0) {
        const std::string dir = engineProfileDir();
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        g_cacheLease = open((dir + "/oma-cache.lock").c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
        if (g_cacheLease >= 0) flock(g_cacheLease, LOCK_SH);
    }
    setTileSwapDirectory(oma_prefs_cache_path());
    if (!engine().tileCacheMb) setTileBudget(defaultTileBudget());
    return 0;
}
#endif
const char *oma_engine_version(void);
#if BRIDGE_HERE
const char *oma_engine_version(void) { return "OmaImage 0.1.0-beta.3"; }
#endif
void oma_engine_shutdown(void);
#if BRIDGE_HERE
void oma_engine_shutdown(void) {
    Engine &e = engine();
    for (const auto &d : e.documents) forgetDocumentFilters(*d);
    e.documents.clear();
    e.current = -1;
    e.started = false;
}
#endif

void oma_stats_reset(void);
#if BRIDGE_HERE
void oma_stats_reset(void) { engine().stats = OmaStats{}; }
#endif
void oma_stats_get(OmaStats *out);
#if BRIDGE_HERE
void oma_stats_get(OmaStats *out) { if (out) *out = engine().stats; }
#endif

int oma_prefs_get_history_states(void);
#if BRIDGE_HERE
int oma_prefs_get_history_states(void) { return engine().historyStates; }
#endif
void oma_prefs_set_history_states(int n);
#if BRIDGE_HERE
void oma_prefs_set_history_states(int n) {
    Engine &e = engine();
    e.historyStates = std::max(n, 0);
    for (auto &d : e.documents) d->limitHistory(e.historyStates);
}
#endif
int oma_prefs_get_interpolation(void);
#if BRIDGE_HERE
int oma_prefs_get_interpolation(void) { return engine().interpolation; }
#endif
void oma_prefs_set_interpolation(int t);
#if BRIDGE_HERE
void oma_prefs_set_interpolation(int t) { engine().interpolation = t; }
#endif
int oma_prefs_get_tile_cache_mb(void);
#if BRIDGE_HERE
int oma_prefs_get_tile_cache_mb(void) { return engine().tileCacheMb; }
#endif
void oma_prefs_set_tile_cache_mb(int mb);
#if BRIDGE_HERE
void oma_prefs_set_tile_cache_mb(int mb) {
    engine().tileCacheMb = std::max(mb, 0);
    setTileBudget(mb > 0 ? std::size_t(mb) * 1024 * 1024 : defaultTileBudget());
}
#endif
// The machine's memory, as the Preferences dialog states it.
int oma_prefs_system_memory_mb(void);
#if BRIDGE_HERE
int oma_prefs_system_memory_mb(void) { return int(std::min<std::size_t>(physicalMemoryBytes() >> 20, 1048576)); }
#endif
// The most a custom memory budget may be: three quarters of the machine, a third of a cgroup's
// limit, never under 64 MB.
int oma_prefs_max_memory_mb(void);
#if BRIDGE_HERE
int oma_prefs_max_memory_mb(void) {
    std::size_t mb = std::min<std::size_t>(std::size_t(oma_prefs_system_memory_mb()) * 3 / 4, 262144);
#if !defined(_WIN32)
    if (const std::size_t limit = cgroupMemoryLimit()) mb = std::min(mb, (limit / 3) >> 20);
#endif
    return int(std::max<std::size_t>(mb, 64));
}
#endif
const char *oma_prefs_cache_path(void);
#if BRIDGE_HERE
const char *oma_prefs_cache_path(void) {
    Engine &e = engine();
    for (const char *name : {"GIMP3_DIRECTORY", "OMAIMAGE_GIMP_DIR"})
        if (const char *profile = getenv(name); profile && *profile) {
            e.text = std::string(profile) + "/cache";
            return e.text.c_str();
        }
    const char *cache = getenv("XDG_CACHE_HOME");
    const char *home = getenv("HOME");
    e.text = cache && *cache ? std::string(cache) + "/omaimage/engine"
                             : std::string(home ? home : "/tmp") + "/.cache/omaimage/engine";
    return e.text.c_str();
}
#endif
int oma_prefs_get_threads(void);
#if BRIDGE_HERE
int oma_prefs_get_threads(void) { return engine().threads; }
#endif
void oma_prefs_set_threads(int n);
#if BRIDGE_HERE
void oma_prefs_set_threads(int n) { engine().threads = std::max(n, 0); }
#endif
int oma_engine_gegl_threads(void);
#if BRIDGE_HERE
int oma_engine_gegl_threads(void) { return engine().threads; }
#endif
void oma_engine_set_gegl_threads(int n);
#if BRIDGE_HERE
void oma_engine_set_gegl_threads(int n) { engine().threads = std::max(n, 0); }
#endif

void oma_history_finish_merge(void);
#if BRIDGE_HERE
void oma_history_finish_merge(void) { if (auto *d = doc()) d->finishMerge(); }
#endif
int oma_action_begin(const char *name);
#if BRIDGE_HERE
int oma_action_begin(const char *name) {
    Document *d = doc();
    if (!d) return 1;
    d->beginAction(name ? name : "");
    return 0;
}
#endif
int oma_action_end(int cancel);
#if BRIDGE_HERE
int oma_action_end(int cancel) {
    Document *d = doc();
    if (!d || !d->inAction()) return 1;
    // A played action that changed something and then failed is rolled back, and Redo forgets what
    // was undone before it, as after any edit.
    const bool changed = d->changedInAction();
    d->endAction(cancel != 0);
    if (cancel && changed) d->dropRedo();
    notify();
    return 0;
}
#endif
void oma_free(void *p);
#if BRIDGE_HERE
void oma_free(void *p) { std::free(p); }
#endif

// ---- documents ----

int oma_docs_count(void);
#if BRIDGE_HERE
int oma_docs_count(void) { return int(engine().documents.size()); }
#endif
int oma_docs_current(void);
#if BRIDGE_HERE
int oma_docs_current(void) { return engine().current; }
#endif
int oma_docs_select(int index);
#if BRIDGE_HERE
int oma_docs_select(int index) {
    if (!docAt(index)) return 1;
    // What is under way belongs to the document in front: it ends there before another comes forward.
    if (index != engine().current) leaveDocument();
    engine().current = index;
    notifyWhole();
    return 0;
}
#endif
int oma_docs_close(int index);
#if BRIDGE_HERE
int oma_docs_close(int index) {
    Engine &e = engine();
    Document *closing = docAt(index);
    if (!closing) return 1;
#ifdef __GLIBC__
    const auto beforeClose = tileBytes();
#endif
    forgetDocumentFilters(*closing);
    e.documents.erase(e.documents.begin() + index);
    if (e.current >= index) e.current--;
    if (e.current < 0 && !e.documents.empty()) e.current = 0;
    if (e.documents.empty()) e.current = -1;
    notify();
#ifdef __GLIBC__
    // After a large close, release free pages held in worker arenas. Avoid
    // walking the allocator on small tab changes or in the paint loop.
    if (beforeClose >= tileBytes() + (128u << 20)) malloc_trim(0);
#endif
    return 0;
}
#endif
const char *oma_docs_path(int index);
#if BRIDGE_HERE
const char *oma_docs_path(int index) { Document *d = docAt(index); return d ? d->path.c_str() : ""; }
#endif
// A file as the session journal recognises it: inode, size and modification time; empty when it
// is not a regular non-empty file.
std::string fileIdentity(const char *path);
#if BRIDGE_HERE
std::string fileIdentity(const char *path) {
    struct stat info;
    if (!path || stat(path, &info) || !S_ISREG(info.st_mode) || info.st_size <= 0) return {};
    char text[128];
    std::snprintf(text, sizeof text, "%llu:%lld:%lld.%09ld", (unsigned long long)info.st_ino, (long long)info.st_size,
                  (long long)oma_mtime_seconds(&info), (long)oma_mtime_nanoseconds(&info));
    return text;
}
#endif
const char *oma_docs_source_identity(int index);
#if BRIDGE_HERE
const char *oma_docs_source_identity(int index) {
    Document *d = docAt(index);
    return d ? d->sourceIdentity.c_str() : "";
}
#endif
const char *oma_docs_open_input(int index);
#if BRIDGE_HERE
const char *oma_docs_open_input(int index) {
    Document *d = docAt(index);
    return d ? d->openInput.c_str() : "";
}
#endif
// The interface's opener tells the engine which file the current document was read from (the
// identity taken before it was read) and under which colour input.
int oma_core_set_open_identity(const char *before, const char *path, const char *input);
#if BRIDGE_HERE
int oma_core_set_open_identity(const char *before, const char *path, const char *input) {
    Document *d = doc();
    if (!d) return 1;
    const std::string after = fileIdentity(path);
    if (before && *before && after == before) {
        d->sourceIdentity = after;
        d->openInput = input ? input : "";
    } else {
        d->sourceIdentity.clear();
        d->openInput.clear();
    }
    return 0;
}
#endif

// Contents whose parent has closed have nowhere to save into: unsaved until Save As.
}  // extern "C"
namespace bridge {
bool textEditOn(const Document &d);   // bridge_text.inc
}  // namespace
extern "C" {
// Unsaved: changes since the save, or type being edited that has changed something (what is typed
// is the document's, as PSD marks it while typing; an open style preview is not).
int oma_docs_is_dirty(int index);
#if BRIDGE_HERE
int oma_docs_is_dirty(int index) {
    Document *d = docAt(index);
    return d && (d->dirty() || (d->changedInAction() && textEditOn(*d)) || d->recovered ||
                 (!d->smartKey.empty() && oma_docs_smart_owner(index) < 0));
}
#endif
int oma_docs_id(int index);
#if BRIDGE_HERE
int oma_docs_id(int index) { Document *d = docAt(index); return d ? d->id() : -1; }
#endif
uint64_t oma_docs_revision(int index);
#if BRIDGE_HERE
uint64_t oma_docs_revision(int index) { Document *d = docAt(index); return d ? d->changes() : 0; }
#endif
int oma_docs_is_untitled(int index);
#if BRIDGE_HERE
int oma_docs_is_untitled(int index) { Document *d = docAt(index); return d && d->untitled; }
#endif
int oma_docs_reorder(int from, int to);
#if BRIDGE_HERE
int oma_docs_reorder(int from, int to) {
    Engine &e = engine();
    if (!docAt(from) || !docAt(to)) return 1;
    Document *active = doc();
    auto moving = std::move(e.documents[from]);
    e.documents.erase(e.documents.begin() + from);
    e.documents.insert(e.documents.begin() + to, std::move(moving));
    for (std::size_t i = 0; i < e.documents.size(); ++i)
        if (e.documents[i].get() == active) e.current = int(i);
    if (e.handlers.layers) e.handlers.layers(e.handlers.layersData);
    return 0;
}
#endif

int oma_doc_new(int width, int height, double resolution, int background);
#if BRIDGE_HERE
int oma_doc_new(int width, int height, double resolution, int background) {
    Engine &e = engine();
    if (!e.started || width < 1 || height < 1 || width > 100000 || height > 100000 ||
        (uint64_t)width * height > 268435456 || !std::isfinite(resolution) || resolution < 1 || resolution > 9600 ||
        background < 0 || background > 3)
        return 1;
    auto document = std::make_unique<Document>(e.nextDocumentId++, width, height, resolution);
    document->limitHistory(e.historyStates);
    auto layer = std::make_shared<Layer>();
    layer->id = e.nextItemId++;
    layer->name = "Background";
    layer->pixels = Surface(width, height);
    if (background) {
        const double *colour = background == 2 ? e.foreground : e.background;
        Colour fill{1, 1, 1, 1};
        if (background != 1)
            for (int c = 0; c < 3; ++c) fill[c] = srgbDecode(float(colour[c]));
        layer->pixels.fill({0, 0, width, height}, fill);
        // the reference editor’s opaque new document: a Background, transparency and position protected.
        layer->locks = kLockAlpha | kLockPosition;
        layer->isBackground = true;
    }
    DocumentState state = document->state();
    state.layers = {layer};
    state.selected = {layer->id};
    document->replaceQuietly(std::move(state));
    document->invalidateAll();
    document->markNeverSaved();   // closing an untouched new image still asks
    document->path = "Untitled " + std::to_string(e.nextUntitled++);
    e.documents.push_back(std::move(document));
    e.current = int(e.documents.size()) - 1;
    notifyWhole();
    if (e.handlers.resized) e.handlers.resized(e.handlers.resizedData);
    return 0;
}
#endif

// A new clean document holding decoded pixels, as its opened file.
int oma_core_adopt_pixels(const float *rgba, int width, int height, double resolution, const char *path);
int adoptImagePixels(const float *rgba, int width, int height, double resolution, const char *path,
                     const std::shared_ptr<const ColourEncoding> &encoding, int levels);
#if BRIDGE_HERE
int oma_core_adopt_pixels(const float *rgba, int width, int height, double resolution, const char *path) {
    return adoptImagePixels(rgba, width, height, resolution, path, nullptr, 0);
}
int adoptImagePixels(const float *rgba, int width, int height, double resolution, const char *path,
                     const std::shared_ptr<const ColourEncoding> &encoding, int levels) {
    Engine &e = engine();
    if (!e.started || !rgba) return 1;
    if (!OpenWork::rasterFits(width, height)) return OpenWork::rejectRasterSize();
    const std::string file = path ? path : "";
    const std::size_t slash = file.find_last_of('/');
    auto document = std::make_unique<Document>(e.nextDocumentId++, width, height, std::clamp(resolution, 1.0, 9600.0));
    document->limitHistory(e.historyStates);
    document->path = file;
    document->untitled = false;
    auto layer = std::make_shared<Layer>();
    layer->id = e.nextItemId++;
    layer->name = slash == std::string::npos ? file : file.substr(slash + 1);
    OpenWork::run(OpenWork::Preparing, [&] {
        layer->pixels = Surface(width, height);
        layer->pixels.write({0, 0, width, height}, rgba);
    });
    DocumentState state = document->state();
    if (encoding) {
        state.encoding = encoding;
        state.compositeLevels = levels;
    }
    state.layers = {layer};
    state.selected = {layer->id};
    document->replaceQuietly(std::move(state));
    document->invalidateAll();
    if (OpenWork::active() && !OpenWork::importingLayers())
        OpenWork::run(OpenWork::Composing, [&] { document->composite(); });
    e.documents.push_back(std::move(document));
    e.current = int(e.documents.size()) - 1;
    if (OpenWork::importingLayers()) return 0;  // private source, never shown as a tab
    notifyWhole();
    if (e.handlers.resized) e.handlers.resized(e.handlers.resizedData);
    return 0;
}
#endif

// Opens a PSD or PSB file. Called by oma_doc_open once it has seen the signature.
int oma_core_open_psd(const char *path);
int openPsdView(const char *path, PsdView view, const std::vector<uint8_t> *assumed = nullptr);
#if BRIDGE_HERE
int oma_core_open_psd(const char *path) { return openPsdView(path, PsdView::Document); }
static std::unique_ptr<Document> decodePsdDocument(int documentId, int &nextItemId, int historyStates,
                                                   const char *path, PsdView view,
                                                   const std::vector<uint8_t> *assumed, std::string &error) {
    DocumentState state;
    double resolution = 72;
    auto original = std::make_shared<OriginalPsd>();
    if (!importPsd(path, state, &resolution, [&] { return nextItemId++; }, &error, view, assumed, original.get())) return nullptr;
    const char *redraw = std::getenv("OMA_PSD_SMART_RERENDER");
    smart::cacheNativeSources(state);
    const bool force = redraw && !std::strcmp(redraw, "1");
    std::map<std::string, bool> projections;
    forEachLayer(state, [&](const Layer &l) {
        if (nativecolour::projected(l)) projections[l.smart->sourceId] |= !l.pixels.width();
    });
    if (const auto sources = state.smartSources)
        for (const auto &s : *sources) {
            if (!s || (!force && !projections.count(s->id))) continue;
            DocumentState drawn = state;
            if (redrawPlacements(drawn, *s, &error, SourceRedraw::Opened)) state = std::move(drawn);
            else if (force || projections[s->id]) {
                error = "Cannot redraw embedded contents: " + error;
                return nullptr;
            }
            // Other editors may add a filter we cannot draw. The stored layer cache
            // remains usable on a working-file reopen, as it is for a public PSD.
        }
    auto document = std::make_unique<Document>(documentId, state.width, state.height, std::clamp(resolution, 1.0, 9600.0));
    document->limitHistory(historyStates);
    document->path = path;
    document->untitled = false;
    state.xResolution = state.yResolution = std::clamp(resolution, 1.0, 9600.0);
    document->replaceQuietly(std::move(state));
    document->setAllGroupsExpanded(false);
    if (original->bytes) {
        original->opened = document->snapshot();
        document->originalPsd = std::move(original);
    }
    document->invalidateAll();
    return document;
}
static std::unique_ptr<Document> loadPsdDocument(Engine &e, const char *path, PsdView view,
                                                 const std::vector<uint8_t> *assumed, std::string &error) {
    const int id = e.nextDocumentId, history = e.historyStates;
    int nextItem = e.nextItemId;
    std::unique_ptr<Document> document;
    OpenWork::run(OpenWork::Layers, [&] {
        document = decodePsdDocument(id, nextItem, history, path, view, assumed, error);
    });
    if (!document) return nullptr;
    if (OpenWork::active() && !OpenWork::importingLayers())
        OpenWork::run(OpenWork::Composing, [&] { document->composite(); });
    e.nextItemId = nextItem;
    ++e.nextDocumentId;
    return document;
}
int openPsdView(const char *path, PsdView view, const std::vector<uint8_t> *assumed) {
    Engine &e = engine();
    if (!e.started || !path) return 1;
    std::string error;
    auto document = loadPsdDocument(e, path, view, assumed, error);
    if (!document) { refuse("Cannot open this file: " + error + "."); return 1; }
    const std::string animation = psdAnimationNotice(document->state());
    e.documents.push_back(std::move(document));
    e.current = int(e.documents.size()) - 1;
    if (OpenWork::importingLayers()) return 0;
    notifyWhole();
    if (e.handlers.resized) e.handlers.resized(e.handlers.resizedData);
    if (!animation.empty()) postMessage(OMA_MSG_INFO, "file", animation);
    return 0;
}
#endif

// ---- Saving ----------------------------------------------------------------------------------

std::string exportDestination(const Document &d);   // the open export scope's destination, below

namespace bridge {

inline bool hasExtension(const std::string &path, const char *extension) {
    const std::size_t n = std::strlen(extension);
    if (path.size() < n) return false;
    for (std::size_t i = 0; i < n; ++i)
        if (std::tolower(static_cast<unsigned char>(path[path.size() - n + i])) != extension[i]) return false;
    return true;
}

inline bool isLayeredPath(const std::string &path) { return hasExtension(path, ".psd") || hasExtension(path, ".psb"); }

// Writes the document; the caller decides what a successful write changes.
// the reference editor’s thumbnail resource (1036): the composite at most 160 pixels on its long side, over
// white, as a JPEG behind a 28-byte header. Empty where no JPEG encoder is linked (the
// interface's, src/core/qt/imageopen.cpp).
extern "C" __attribute__((weak)) int oma_core_encode_jpeg(const unsigned char *rgb, int w, int h, int quality,
                                                          unsigned char **out, std::size_t *size);
inline std::vector<uint8_t> thumbnailResource(const Surface &composite, const ColourEncoding &encoding) {
    const int w = composite.width(), h = composite.height();
    if (!oma_core_encode_jpeg || w < 1 || h < 1) return {};
    const double scale = std::min(1.0, 160.0 / std::max(w, h));
    const int tw = std::max(1, int(std::lround(w * scale))), th = std::max(1, int(std::lround(h * scale)));
    std::vector<unsigned char> rgb(std::size_t(tw) * th * 3);
    std::vector<double> sum(std::size_t(tw) * 4);
    std::vector<float> band;
    for (int ty = 0; ty < th; ++ty) {
        const int y0 = int(std::floor(double(ty) * h / th)), y1 = std::max(y0 + 1, int(std::floor(double(ty + 1) * h / th)));
        band.resize(std::size_t(w) * (y1 - y0) * 4);
        composite.read({0, y0, w, y1 - y0}, band.data());
        encoding.toLinear(band.data(), std::size_t(w) * (y1 - y0));
        std::fill(sum.begin(), sum.end(), 0.0);
        for (int tx = 0; tx < tw; ++tx) {
            const int x0 = int(std::floor(double(tx) * w / tw)), x1 = std::max(x0 + 1, int(std::floor(double(tx + 1) * w / tw)));
            double *s = sum.data() + std::size_t(tx) * 4;
            for (int y = 0; y < y1 - y0; ++y)
                for (int x = x0; x < x1; ++x) {
                    const float *p = band.data() + (std::size_t(y) * w + x) * 4;
                    const double a = std::clamp(double(p[3]), 0.0, 1.0);
                    for (int c = 0; c < 3; ++c) s[c] += std::clamp(double(p[c]), 0.0, 1.0) * a + (1 - a);
                    s[3] += 1;
                }
            for (int c = 0; c < 3; ++c)
                rgb[(std::size_t(ty) * tw + tx) * 3 + c] = (unsigned char)std::lround(srgbEncode(float(s[c] / s[3])) * 255.f);
        }
    }
    unsigned char *jpeg = nullptr;
    std::size_t size = 0;
    if (oma_core_encode_jpeg(rgb.data(), tw, th, 80, &jpeg, &size) || !jpeg) return {};
    std::vector<uint8_t> out;
    const auto u32 = [&](uint32_t v) { for (int shift = 24; shift >= 0; shift -= 8) out.push_back(uint8_t(v >> shift)); };
    const uint32_t widthBytes = (uint32_t(tw) * 24 + 31) / 32 * 4;
    u32(1);                       // JPEG RGB
    u32(uint32_t(tw));
    u32(uint32_t(th));
    u32(widthBytes);
    u32(widthBytes * uint32_t(th));
    u32(uint32_t(size));
    out.push_back(0); out.push_back(24);   // bits per pixel
    out.push_back(0); out.push_back(1);    // planes
    out.insert(out.end(), jpeg, jpeg + size);
    std::free(jpeg);
    return out;
}

inline int writeDocument(Document &d, const std::string &path, bool publicExport = false) try {
    if (!isLayeredPath(path)) {
        refuse("Documents save as PSD or PSB.");
        return 1;
    }
    std::string error;
    const auto &original = d.originalPsd;
    if (!publicExport && original && original->opened.lock() == d.snapshot() && d.state().psd &&
        d.state().psd->big == hasExtension(path, ".psb")) {
        // Do not transplant relative external links unchanged into another folder.
        std::error_code ec;
        const auto target = exportDestination(d);
        if (original->linkedDirectory.empty() || original->linkedDirectory ==
            std::filesystem::absolute(target.empty() ? path : target, ec).parent_path().lexically_normal().string()) {
            if (writeOriginalPsd(*original, d.state(), path, &error)) return 0;
            refuse("Cannot save: " + error);
            return 1;
        }
    }
    PsdWriteOptions options;
    options.big = hasExtension(path, ".psb");
    options.publicExport = publicExport;
    options.renderThumbnail = thumbnailResource;
    options.destination = exportDestination(d);
    DocumentState prepared;
    if (publicExport) {
        prepared = d.state();
        if (!prepareRawExport(prepared, prepared.encoding, psdDepth(prepared), error) || !prepareNativeContentsExport(prepared, error)) {
            refuse(error);
            return 1;
        }
    }
    if (!writePsd(publicExport ? prepared : d.state(), path, options, &error)) {
        refuse("Cannot save: " + error);
        return 1;
    }
    return 0;
} catch (const ScratchReadError &failure) {
    refuse(failure.what());
    return 1;
}

}  // namespace

bool publishSmartContents(Document &editor);   // bridge_smart.inc

unsigned oma_core_progress_begin(const char *text, int cancellable);
void oma_core_progress_step(double fraction);
void oma_core_progress_end(unsigned token);
int oma_doc_save(void);
#if BRIDGE_HERE
int oma_doc_save(void) {
    Document *d = doc();
    // A Smart Object's contents save into their parent.
    if (d && !d->smartKey.empty()) return publishSmartContents(*d) ? 0 : 1;
    if (!d || d->untitled || d->recovered || !isLayeredPath(d->path)) return 1;
    const unsigned progress = oma_core_progress_begin("Saving", 0);
    const bool failed = writeDocument(*d, d->path);
    oma_core_progress_step(1);
    oma_core_progress_end(progress);
    if (failed) return 1;
    d->markSaved();
    // The file holds this document now, written with its own profile.
    d->sourceIdentity = fileIdentity(d->path.c_str());
    d->openInput = d->sourceIdentity.empty() ? "" : "Automatic (ICC)";
    return 0;
}
#endif

int oma_doc_save_as(const char *path);
#if BRIDGE_HERE
int oma_doc_save_as(const char *path) {
    Document *d = doc();
    if (!d || !path || !*path) return 1;
    if (writeDocument(*d, path)) return 1;
    d->path = path;
    d->untitled = false;
    d->recovered = false;
    // Save As makes Smart Object contents a document of their own (Save Copy keeps the binding).
    d->smartOwner = -1;
    d->smartKey.clear();
    d->sourceIdentity = fileIdentity(path);
    d->openInput = d->sourceIdentity.empty() ? "" : "Automatic (ICC)";
    d->markSaved();
    return 0;
}
#endif

int oma_doc_save_copy(const char *path);
#if BRIDGE_HERE
int oma_doc_save_copy(const char *path) {
    Document *d = doc();
    if (!d || !path || !*path) return 1;
    return writeDocument(*d, path);
}
#endif

// ---- Metadata --------------------------------------------------------------------------------
// The document's XMP packet. Reading and editing its fields and tags is the interface side's
// (src/core/qt/metadata.cpp); the engine keeps the packet, saves it and makes edits undoable.

char *oma_doc_metadata_xml(void);
#if BRIDGE_HERE
char *oma_doc_metadata_xml(void) {
    Document *d = doc();
    return strdup(d ? d->state().xmp.c_str() : "");
}
#endif

// Replaces the packet: an undoable edit named name, or quietly (an opened file's own metadata).
extern "C" int oma_core_set_xmp(const char *xml, const char *name);
#if BRIDGE_HERE
extern "C" int oma_core_set_xmp(const char *xml, const char *name) {
    Document *d = doc();
    if (!d || !xml) return 1;
    DocumentState next = d->state();
    next.xmp = xml;
    if (name) {
        d->commit(name, std::move(next));
        notify(false);
    } else {
        d->replaceQuietly(std::move(next));
    }
    return 0;
}
#endif

// ---- Export scopes --------------------------------------------------------------------------
// An export writes a staging file synchronously and then copies it into place. The engine's part
// is to refuse a second publication while one runs, and to give the document back afterwards.

namespace bridge {
struct ExportScope {
    const Document *document = nullptr;
    bool committed = false;
    std::string destination;   // where an export written elsewhere first ends up
};
inline ExportScope *g_publication = nullptr;
inline std::vector<ExportScope *> g_destinations;   // open destination scopes, innermost last
}  // namespace

// The destination of the innermost open export scope of d, or empty.
std::string exportDestination(const Document &d);
#if BRIDGE_HERE
std::string exportDestination(const Document &d) {
    for (auto it = g_destinations.rbegin(); it != g_destinations.rend(); ++it)
        if ((*it)->document == &d) return (*it)->destination;
    return {};
}
#endif

void *oma_doc_export_destination_begin(const char *path);
#if BRIDGE_HERE
void *oma_doc_export_destination_begin(const char *path) {
    if (!path || !*path) return nullptr;
    auto *scope = new ExportScope{doc(), false, path};
    g_destinations.push_back(scope);
    return scope;
}
#endif

void oma_doc_export_destination_end(void *context);
#if BRIDGE_HERE
void oma_doc_export_destination_end(void *context) {
    auto *scope = static_cast<ExportScope *>(context);
    if (!scope) return;
    g_destinations.erase(std::remove(g_destinations.begin(), g_destinations.end(), scope), g_destinations.end());
    Engine &e = engine();
    for (std::size_t i = 0; i < e.documents.size(); ++i)
        if (e.documents[i].get() == scope->document && e.current != int(i)) {
            e.current = int(i);
            notifyWhole();
        }
    delete scope;
}
#endif

void *oma_doc_export_publish_begin(const char *path);
#if BRIDGE_HERE
void *oma_doc_export_publish_begin(const char *path) {
    if (!path || !*path || g_publication) return nullptr;
    g_publication = new ExportScope{doc(), false, {}};
    return g_publication;
}
#endif

int oma_doc_export_publish_step(void *context, uint64_t, uint64_t);
#if BRIDGE_HERE
int oma_doc_export_publish_step(void *context, uint64_t, uint64_t) { return context && context == g_publication; }
#endif

void oma_doc_export_publish_committed(void *context);
#if BRIDGE_HERE
void oma_doc_export_publish_committed(void *context) {
    if (context && context == g_publication) g_publication->committed = true;
}
#endif

void oma_doc_export_publish_end(void *context);
#if BRIDGE_HERE
void oma_doc_export_publish_end(void *context) {
    if (!context || context != g_publication) return;
    delete g_publication;
    g_publication = nullptr;
}
#endif

// Save tracing is an optional diagnostic of the previous engine; the core keeps no trace.
uint64_t oma_save_trace_begin(const char *, uint64_t);
#if BRIDGE_HERE
uint64_t oma_save_trace_begin(const char *, uint64_t) { return 0; }
#endif
void oma_save_trace_end(uint64_t, int);
#if BRIDGE_HERE
void oma_save_trace_end(uint64_t, int) {}
#endif
void oma_save_trace_gap(uint64_t);
#if BRIDGE_HERE
void oma_save_trace_gap(uint64_t) {}
#endif
void oma_save_trace_dump(void);
#if BRIDGE_HERE
void oma_save_trace_dump(void) {}
#endif

extern "C" __attribute__((weak)) bool oma_core_profile_is_srgb(const unsigned char *, std::size_t);
extern "C" __attribute__((weak)) bool oma_core_same_rgb_profile(const unsigned char *, int, const unsigned char *, int);

// Sparse and constant tiles can be inspected without expanding them. Only the tiles
// that the integer writer would clip need a private copy.
inline bool clipToUnit(Surface &pixels) {
    const auto bounded = [](float v) { return v >= 0.f && v <= 1.f; };
    const auto clamp = [](float v) { return std::clamp(std::isfinite(v) ? v : 0.f, 0.f, 1.f); };
    bool changed = false;
    for (int y = 0; y < pixels.rows(); ++y) {
        for (int x = 0; x < pixels.columns(); ++x) {
            const Tile *tile = pixels.tile(x, y);
            if (!tile) continue;
            if (tile->isSolid()) {
                Colour colour = tile->solid();
                if (std::all_of(colour.begin(), colour.end(), bounded)) continue;
                std::transform(colour.begin(), colour.end(), colour.begin(), clamp);
                pixels.setSolidTile(x, y, colour);
            } else {
                const Rect area = pixels.tileRect(x, y);
                const TilePin read(tile);
                TilePin write;
                for (int row = 0; row < area.h; ++row) {
                    const std::size_t offset = std::size_t(row) * kTileSize * 4;
                    const float *begin = read.samples() + offset, *end = begin + area.w * 4;
                    if (std::all_of(begin, end, bounded)) continue;
                    if (!write.samples()) write = pixels.writableTile(x, y);
                    std::transform(begin, end, write.samples() + offset, clamp);
                }
                if (!write.samples()) continue;
            }
            changed = true;
        }
    }
    return changed;
}

// An integer PSD clamps each layer before blending. Compare the two composites
// wherever a layer is out of range, including when only the depth changes.
inline bool clippingChangesComposite(const DocumentState &state, const std::shared_ptr<const ColourEncoding> &target) {
    bool unbounded = false;
    DocumentState clipped = state;
    const std::function<LayerPtr(const LayerPtr &)> clip = [&](const LayerPtr &layer) -> LayerPtr {
        auto copy = std::make_shared<Layer>(*layer);
        for (auto &child : copy->children) child = clip(child);
        if (clipToUnit(copy->pixels)) unbounded = true;
        return copy;
    };
    for (auto &layer : clipped.layers) layer = clip(layer);
    if (unbounded) {
        DocumentState converted = state;
        converted.encoding = clipped.encoding = target;
        const Rect all{0, 0, converted.width, converted.height};
        Surface before(converted.width, converted.height), after(converted.width, converted.height);
        compositeInto(converted, all, before);
        compositeInto(clipped, all, after);
        std::vector<float> a(std::size_t(converted.width) * 4), b(a.size());
        bool same = true;
        for (int y = 0; y < converted.height && same; ++y) {
            before.read({0, y, converted.width, 1}, a.data());
            after.read({0, y, converted.width, 1}, b.data());
            target->toLinear(a.data(), converted.width);
            target->toLinear(b.data(), converted.width);
            // Compare the visible difference over black and white in sRGB, as the
            // editor's clipping guard does. Hidden RGB and rounding across an integer
            // boundary can differ even when the two composites look identical.
            constexpr float tolerance = 1.f / 255.f;
            for (std::size_t i = 0; i < a.size() && same; i += 4) {
                const float aa = a[i + 3], ba = b[i + 3];
                same = std::abs(aa - ba) <= tolerance;
                for (int c = 0; c < 3 && same; ++c) {
                    const float ac = std::clamp(srgbEncode(a[i + c]), 0.f, 1.f);
                    const float bc = std::clamp(srgbEncode(b[i + c]), 0.f, 1.f);
                    const float black = ac * aa - bc * ba;
                    same = std::isfinite(a[i + c]) && std::isfinite(b[i + c]) &&
                           std::abs(black) <= tolerance && std::abs(black + ba - aa) <= tolerance;
                }
            }
        }
        return !same;
    }
    return false;
}

int oma_doc_psd_layered_duotone(void);
#if BRIDGE_HERE
static bool plainProfileExport(const DocumentState &state) {
    const auto &top = state.layers;
    return top.size() == 1 && !top.front()->isGroup && !top.front()->isAdjustment &&
           top.front()->blend == Blend::Normal && !top.front()->style && !top.front()->effects &&
           !top.front()->textGamma;
}

// Ink curves map eight-bit codes to colours. Converting separate layers before
// blending would change the result. A single plain layer can still be converted.
int oma_doc_psd_layered_duotone(void) {
    const Document *d = doc();
    return d && d->state().encoding && d->state().encoding->isDuotone() && !plainProfileExport(d->state());
}
#endif

// A layered PSD in another colour space and depth: every layer's pixels go through convert, from
// working light to the output's encoded values, and the output profile is embedded.
int oma_doc_export_layered(const char *path, const unsigned char *icc, int iccSize, int linear, int bits, OmaLayerConvertFunc convert, void *user, const OmaExportOptions *request);
#if BRIDGE_HERE
int oma_doc_export_layered(const char *path, const unsigned char *icc, int iccSize, int linear, int bits,
                           OmaLayerConvertFunc convert, void *user, const OmaExportOptions *request) {
    Document *d = doc();
    if (!d || !path || !convert || (bits != 8 && bits != 16 && bits != 32)) return 1;
    std::vector<uint8_t> profile;
    if (icc && iccSize > 0) profile.assign(icc, icc + iccSize);
    // Both the unchanged-encoding writer and the converted writer honour
    // the same File Information choice, without changing the open document.
    std::optional<std::string> filteredXmp;
    if (request && request->metadata != 2) {
        if (request->metadata == 1 && !omaFieldsOnlyXmp) {
            refuse("Cannot extract the description fields for this export.");
            return 1;
        }
        filteredXmp = request->metadata == 1 ? omaFieldsOnlyXmp() : std::string{};
    }
    // A PSD opened without a profile and exported in its source profile stays untagged: the
    // interface hands over sRGB, the profile it was read in, but the file names none.
    int ownSize = 0;
    const unsigned char *own = oma_doc_source_profile(&ownSize);
    // A flat image's carried input profile can differ from its PSD storage profile.
    std::vector<uint8_t> storage;
    if (d->state().sourceIcc) {
        storage = d->state().encoding->describingProfile();
        own = storage.empty() ? nullptr : storage.data();
        ownSize = int(storage.size());
    }
    const bool untagged = request && request->source_profile && d->state().psd && !own;
    // In the document's own profile and depth: the layers as a Save writes them, untouched ones
    // byte for byte.
    {
        const DocumentState &state = d->state();
        // Neutral gray layers retain their own gray codes and ICC, including an
        // absent tag. A 32-bit PSD needs linear samples to carry HDR values.
        const bool gray = state.psd && state.psd->mode == oma::psd::kGrayscale &&
                          (bits < 32 || state.encoding->linearLight()) && !psdGrayHasColour(state);
        // Untagged RGB PSDs decode in built-in sRGB; exporting them to sRGB keeps
        // their encoded codes and style descriptors without a lossy OCIO round trip.
        const bool implicitSrgb = !own && state.psd && state.psd->mode == oma::psd::kRGB &&
                                  state.encoding && !state.encoding->linearLight() && state.encoding->profile().empty() &&
                                  icc && iccSize > 0 && oma_core_profile_is_srgb &&
                                  oma_core_profile_is_srgb(icc, std::size_t(iccSize));
        const bool ownEncoding = untagged || implicitSrgb || (own && ownSize > 0 && icc && iccSize > 0 &&
            ((iccSize == ownSize && std::equal(profile.begin(), profile.end(), own)) ||
             (oma_core_same_rgb_profile && oma_core_same_rgb_profile(own, ownSize, icc, iccSize))));
        const int sourceDepth = psdDepth(state);
        // An integer-to-integer save in the document's profile changes the
        // code precision only. A trip through two colour processors changes
        // some of those codes, especially in high-contrast blend modes.
        const bool duotone = state.encoding->isDuotone();
        const bool nativeSource = request && request->source_profile && bits < 32 && state.psd &&
                                  (state.psd->mode == oma::psd::kCMYK || state.psd->mode == oma::psd::kLab);
        if (nativeSource || gray || (duotone ? bits == 8 && request && request->source_profile :
                     ownEncoding && (bits == sourceDepth || (sourceDepth < 32 && bits < 32)))) {
            DocumentState output = state;
            std::string error;
            if (!prepareRawExport(output, state.encoding, bits, error) || !prepareNativeContentsExport(output, error)) { refuse(error); return 1; }
            if (!nativeSource && bits < 32 && clippingChangesComposite(output, state.encoding)) return OMA_LAYERED_EXPORT_CLIPPING;
            PsdWriteOptions same;
            same.publicExport = true;
            same.filteredXmp = std::move(filteredXmp);
            if (!gray && !duotone && !untagged && (!request || !request->source_profile)) same.icc = &profile;
            same.big = hasExtension(path, ".psb");
            same.depth = bits;
            same.renderThumbnail = thumbnailResource;
            same.destination = exportDestination(*d);
            if (!writePsd(output, path, same, &error)) {
                if (error == kTextCompositionError) return OMA_LAYERED_EXPORT_TEXT_COMPOSITION;
                refuse("Cannot export: " + error);
                return 1;
            }
            return 0;
        }
    }
    DocumentState converted = d->state();
    const auto source = converted.encoding;
    std::shared_ptr<const ColourEncoding> target = profile.empty() ? (linear ? ColourEncoding::linear() : ColourEncoding::srgb())
                                                                   : ColourEncoding::fromProfile(profile.data(), profile.size(), false);
    if (!target) {
        refuse("The export profile cannot be used.");
        return 1;
    }
    // Layers blend in the document's own encoding unless it is linear light. A profile other
    // than sRGB can't be exported into another one: the same layers would combine into something
    // else, unless nothing is left to combine (one plain Normal layer). sRGB profiles from other
    // makers sit within 1/255 of the built-in one (HP's differs by 0.002 at pure green); other
    // curves, such as gamma 2.2 or 2.4, differ far more.
    bool ownProfile = !source->linearLight() && !(source->profile() == profile);
    if (ownProfile) {
        std::vector<float> probe;
        for (int r = 0; r < 3; ++r)
            for (int g = 0; g < 3; ++g)
                for (int b = 0; b < 3; ++b) probe.insert(probe.end(), {r * .5f, g * .5f, b * .5f, 1.f});
        std::vector<float> back = probe;
        source->toLinear(back.data(), back.size() / 4);
        ColourEncoding::srgb()->fromLinear(back.data(), back.size() / 4);
        float worst = 0;
        for (std::size_t i = 0; i < probe.size(); ++i) worst = std::max(worst, std::fabs(back[i] - probe[i]));
        ownProfile = !(worst <= 1.f / 255);
    }
    if (ownProfile) {
        const bool plain = plainProfileExport(converted);
        bool same = true;
        std::vector<float> grid;
        for (int r = 0; r < 9; ++r)
            for (int g = 0; g < 9; ++g)
                for (int b = 0; b < 9; ++b) grid.insert(grid.end(), {r / 8.f, g / 8.f, b / 8.f, 1.f});
        std::vector<float> through = grid;
        source->toLinear(through.data(), through.size() / 4);
        target->fromLinear(through.data(), through.size() / 4);
        for (std::size_t i = 0; i < grid.size() && same; ++i)
            same = std::isfinite(through[i]) && std::fabs(through[i] - grid[i]) <= 1e-4f;   // below a visible 16-bit step
        if (!same && !plain) {
            refuse("This document blends layers in its source colour profile. Choose Source profile for layered PSD export, or merge the layers before changing the output profile.");
            return 1;
        }
    }
    bool ok = true;
    // RGBC components use the document's encoding at every depth, including an
    // integer PSD with a linear ICC profile. Convert them the same way as paint.
    const std::function<void(oma::psd::Descriptor &, bool *)> convertColours = [&](oma::psd::Descriptor &d, bool *changed) {
        if (d.classId == "RGBC") {
            float rgba[4] = {0, 0, 0, 1};
            const bool floats = d.find("redFloat");
            const char *keys[3] = {floats ? "redFloat" : "Rd  ", floats ? "greenFloat" : "Grn ", floats ? "blueFloat" : "Bl  "};
            const double scale = floats ? 1.0 : 255.0;
            for (int c = 0; c < 3; ++c) {
                rgba[c] = float(d.number(keys[c], 0) / scale);
            }
            const float before[3] = {rgba[0], rgba[1], rgba[2]};
            source->toLinear(rgba, 1);
            if (convert(rgba, 1, user)) { ok = false; return; }
            if (changed) for (int c = 0; c < 3; ++c) *changed |= std::fabs(rgba[c] - before[c]) > 1e-6f;
            for (int c = 0; c < 3; ++c)
                for (auto &item : d.items)
                    if (item.first == keys[c]) {
                        const double v = std::clamp(double(rgba[c]), 0.0, 1.0);
                        item.second.kind = oma::psd::DescriptorValue::Double;
                        item.second.type = "doub";
                        item.second.number = floats && bits == 32 ? rgba[c] : v * scale;
                    }
            return;
        }
        for (auto &item : d.items) {
            if (item.second.object) {
                item.second.object = std::make_shared<oma::psd::Descriptor>(*item.second.object);
                convertColours(*item.second.object, changed);
            }
            for (auto &entry : item.second.list)
                if (entry.object) {
                    entry.object = std::make_shared<oma::psd::Descriptor>(*entry.object);
                    convertColours(*entry.object, changed);
                }
        }
    };
    const auto convertColourBlock = [&](const std::vector<uint8_t> &block, std::size_t prefix, bool *changed = nullptr) {
        if (block.size() <= prefix) return block;
        auto parsed = oma::psd::parseDescriptor(block.data() + prefix, block.size() - prefix);
        if (!parsed) return block;
        if (converted.psd && converted.psd->mode == oma::psd::kGrayscale) oma::psd::promoteGraySwatches(*parsed);
        convertColours(*parsed, changed);
        std::vector<uint8_t> out(block.begin(), block.begin() + prefix);
        const auto body = oma::psd::writeDescriptor(*parsed);
        out.insert(out.end(), body.begin(), body.end());
        return out;
    };
    const auto convertEffects = [&](const std::shared_ptr<const std::vector<uint8_t>> &block) {
        return block ? std::make_shared<const std::vector<uint8_t>>(convertColourBlock(*block, 8)) : block;
    };
    DocumentState effectState = converted;
    effectState.encoding = target;
    effectState.compositeLevels = bits == 8 ? 255 : bits == 16 ? 32768 : 0;
    const std::function<LayerPtr(const LayerPtr &)> convertLayer = [&](const LayerPtr &layer) -> LayerPtr {
        bool vectorColoursChanged = false;
        auto copy = std::make_shared<Layer>(*layer);
        for (auto &child : copy->children) child = convertLayer(child);
        if (copy->psd) {
            std::shared_ptr<PsdLayerSource> retained;
            for (std::size_t i = 0; i < copy->psd->blocks.size(); ++i) {
                const auto &field = copy->psd->blocks[i];
                if (field.key != "GdFl" && field.key != "SoCo" && field.key != "vscg" && field.key != "vstk") continue;
                auto data = convertColourBlock(field.data, field.key == "vscg" ? 8 : 4, &vectorColoursChanged);
                if (data == field.data) continue;
                if (!retained) retained = std::make_shared<PsdLayerSource>(*copy->psd);
                retained->blocks[i].data = std::move(data);
            }
            if (retained) copy->psd = std::move(retained);
        }
        copy->effects = convertEffects(copy->effects);
        if (copy->comps) {
            auto states = std::make_shared<LayerCompStates>(*copy->comps);
            for (auto &[id, state] : states->states) state.effects = convertEffects(state.effects);
            copy->comps = std::move(states);
        }
        // Text colours go the pixels' way; the type record written for the old values is stale.
        if (copy->text && ok) {
            auto text = std::make_shared<textlayer::TextContent>(*copy->text);
            const auto toFile = [&](float *rgba) {
                source->toLinear(rgba, 1);
                if (convert(rgba, 1, user)) ok = false;
            };
            float base[4] = {float(text->colour[0]), float(text->colour[1]), float(text->colour[2]), 1.f};
            toFile(base);
            // Within half an 8-bit level is the conversion's own rounding: the colour stays as it was.
            bool same = true;
            for (int c = 0; c < 3; ++c) same &= std::fabs(std::clamp(double(base[c]), 0.0, 1.0) - text->colour[c]) <= .5 / 255;
            if (!same)
                for (int c = 0; c < 3; ++c) text->colour[c] = std::clamp(double(base[c]), 0.0, 1.0);
            const std::string markup = textlayer::mapColours(text->markup, toFile);
            same &= markup == text->markup;
            text->markup = markup;
            // Colours the file holds as they were: the type record still describes them.
            if (!same) text->sourceRecord = false;
            copy->text = std::move(text);
        }
        const int w = copy->pixels.width(), h = copy->pixels.height();
        if (w > 0 && h > 0 && ok) {
            std::vector<float> rgba(std::size_t(w) * h * 4);
            copy->pixels.read({0, 0, w, h}, rgba.data());
            source->toLinear(rgba.data(), std::size_t(w) * h);
            if (convert(rgba.data(), w * h, user)) ok = false;
            copy->pixels = Surface(w, h);
            copy->pixels.write({0, 0, w, h}, rgba.data());
        }
        // The independent stroke and its cached paint must use the same output
        // encoding. Its provenance is separate from unchanged saved channels.
        if (ok && copy->psd && copy->psd->vectorStroke &&
            layer->pixels.sharesAllTiles(copy->psd->vectorStrokePaint) &&
            !(vectorColoursChanged && rebuildSolidVectorShape(effectState, *copy))) {
            auto saved = std::make_shared<PsdLayerSource>(*copy->psd);
            auto stroke = std::make_shared<Layer>(*saved->vectorStroke);
            const int sw = stroke->pixels.width(), sh = stroke->pixels.height();
            std::vector<float> rgba(std::size_t(sw) * sh * 4);
            stroke->pixels.read({0, 0, sw, sh}, rgba.data());
            source->toLinear(rgba.data(), std::size_t(sw) * sh);
            if (convert(rgba.data(), sw * sh, user)) ok = false;
            stroke->pixels = Surface(sw, sh);
            stroke->pixels.write({0, 0, sw, sh}, rgba.data());
            saved->vectorStroke = std::move(stroke);
            saved->vectorStrokePaint = copy->pixels;
            copy->psd = std::move(saved);
        }
        if (copy->style && copy->effects) copy->style = renderLayerEffects(effectState, *copy, *copy->effects);
        return copy;
    };
    const bool pending = compsPending(d->state());
    for (auto &layer : converted.layers) layer = convertLayer(layer);
    if (!ok) return 1;
    std::string error;
    if (!prepareRawExport(converted, target, bits, error) || !prepareNativeContentsExport(converted, error)) { refuse(error); return 1; }
    if (bits < 32 && clippingChangesComposite(converted, target)) return OMA_LAYERED_EXPORT_CLIPPING;
    // Converting the pixels is not an edit: the comps stay as current as they were.
    if (!pending) markCompBaseline(converted);
    converted.encoding = target;
    converted.compositeLevels = bits == 8 ? 255 : bits == 16 ? 32768 : 0;
    PsdWriteOptions options;
    options.big = hasExtension(path, ".psb");
    options.depth = bits;
    const std::vector<uint8_t> none;
    options.icc = untagged ? &none : &profile;
    options.publicExport = true;
    options.filteredXmp = std::move(filteredXmp);
    options.renderThumbnail = thumbnailResource;
    options.destination = exportDestination(*d);
    if (!writePsd(converted, path, options, &error)) {
        if (error == kTextCompositionError) return OMA_LAYERED_EXPORT_TEXT_COMPOSITION;
        refuse("Cannot export: " + error);
        return 1;
    }
    return 0;
}
#endif

// A copy in any format. The editor's file pipeline supplies the chosen transform and
// output options. A core-only caller uses the image codecs directly.
extern "C" __attribute__((weak)) int oma_core_export_flat(const char *path);
extern "C" __attribute__((weak)) int oma_doc_write_output_options(const char *path, const float *rgba, const unsigned char *icc,
                                                                  int iccSize, int linear, const OmaExportOptions *options);
int oma_doc_export(const char *path);
#if BRIDGE_HERE
int oma_doc_export(const char *path) try {
    Document *d = doc();
    if (!d || !path || !*path) return 1;
    const std::string p = path;
    if (isLayeredPath(p)) return writeDocument(*d, p, true);
    int format = -1;
    if (hasExtension(p, ".png")) format = 0;
    else if (hasExtension(p, ".jpg") || hasExtension(p, ".jpeg")) format = 1;
    else if (hasExtension(p, ".webp")) format = 2;
    else if (hasExtension(p, ".tif") || hasExtension(p, ".tiff")) format = 3;
    else if (hasExtension(p, ".exr")) format = 4;
    if (format < 0 || !oma_doc_write_output_options) {
        refuse("This file type cannot be exported.");
        return 1;
    }
    if (oma_core_export_flat) {
        const int result = oma_core_export_flat(path);
        if (result >= 0) return result;
    }
    const int w = d->state().width, h = d->state().height;
    std::vector<float> rgba(std::size_t(w) * h * 4);
    if (oma_doc_read_linear(0, 0, w, h, rgba.data())) return 1;
    // OpenEXR keeps the working light as it is, below zero and above white, tagged linear sRGB.
    if (format == 4) {
        const std::vector<uint8_t> linear = ColourEncoding::linear()->describingProfile();
        OmaExportOptions options{4, 92, 32, 1, 0, 0, 0, 1, 0};
        return oma_doc_write_output_options(path, rgba.data(), linear.data(), int(linear.size()), 1, &options);
    }
    const auto &icc = d->state().sourceIcc;
    if (icc) {
        const auto source = ColourEncoding::fromProfile(icc->data(), icc->size(), false);
        if (!source) return 1;
        source->fromLinear(rgba.data(), std::size_t(w) * h);
    }
    for (std::size_t i = 0; i < rgba.size(); i += 4) {
        const float a = std::clamp(rgba[i + 3], 0.f, 1.f);
        for (int c = 0; c < 3; ++c) {
            const float v = icc ? std::clamp(rgba[i + c], 0.f, 1.f) : srgbEncode(std::clamp(rgba[i + c], 0.f, 1.f));
            rgba[i + c] = format == 1 ? v * a + (1.f - a) : v;   // JPEG has no alpha: over white
        }
        if (format == 1) rgba[i + 3] = 1.f;
    }
    OmaExportOptions options{format, 92, 8, 6, 0, 0, 1, format != 1, 0};
    return oma_doc_write_output_options(path, rgba.data(), icc ? icc->data() : nullptr, icc ? int(icc->size()) : 0, 0, &options);
} catch (const ScratchReadError &failure) {
    refuse(failure.what());
    return 1;
}
#endif

// An untitled (or recovered) document has no file of its own to save to. A document opened from
// another format has one; the interface asks for a PSD beside it.
int oma_docs_needs_save_as(int index);
#if BRIDGE_HERE
int oma_docs_needs_save_as(int index) {
    Document *d = docAt(index);
    // Smart Object contents save into their parent while it is open.
    if (d && !d->smartKey.empty()) return oma_docs_smart_owner(index) < 0;
    return d && (d->untitled || d->recovered);
}
#endif

int oma_doc_psd_depth(void);
#if BRIDGE_HERE
int oma_doc_psd_depth(void) {
    Document *d = doc();
    return d && d->state().psd ? psdDepth(d->state()) : 0;
}
#endif

// Reopens the document's file in its place: decoded first, so a file that no longer opens leaves
// the document as it was. The reloaded file is a new image in the same tab, and the current one: a
// new identity, as its layers are new, so nothing kept for the edits it replaced is taken for it.
int oma_docs_revert(int index);
#if BRIDGE_HERE
int oma_docs_revert(int index) {
    Engine &e = engine();
    Document *d = docAt(index);
    if (!d || d->untitled || !isLayeredPath(d->path)) return 1;
    std::string error;
    auto replacement = loadPsdDocument(e, d->path.c_str(), PsdView::Document, nullptr, error);
    if (!replacement) { refuse("Cannot revert: " + error + "."); return 1; }
    forgetDocumentFilters(*d);
    e.documents[std::size_t(index)] = std::move(replacement);
    // It is the image worked on next, as the one PSD reverts is the active one.
    e.current = index;
    notifyWhole();
    if (e.handlers.resized) e.handlers.resized(e.handlers.resizedData);
    return 0;
}
#endif

// What the interface reads is always linear; the stored encoding is converted on the way out.
int oma_doc_is_float_linear(void);
#if BRIDGE_HERE
int oma_doc_is_float_linear(void) { return doc() != nullptr; }
#endif

int oma_doc_psd_reopen_quantize(float *rgba, int pixels);
#if BRIDGE_HERE
int oma_doc_psd_reopen_quantize(float *rgba, int pixels) {
    Document *d = doc();
    if (!d || !rgba || pixels <= 0) return 1;
    const auto &state = d->state();
    const int depth = psdDepth(state);
    if (depth == 32) return 0;
    const float levels = depth == 16 ? 65535.f : 255.f;
    std::vector<float> working(rgba, rgba + std::size_t(pixels) * 4);
    state.encoding->fromLinear(rgba, std::size_t(pixels));
    if (depth == 16) {
        // A 15+1-bit editing result can land exactly halfway between stored
        // codes in float arithmetic. Restore its exact source code when it
        // decodes to the provided working pixel, avoiding inverse-ICC noise.
        std::vector<float> codes(rgba, rgba + working.size());
        for (float &v : codes) v = std::round(v * 32768.f) / 32768.f;
        auto check = codes;
        state.encoding->toLinear(check.data(), std::size_t(pixels));
        for (std::size_t p = 0; p < working.size(); p += 4)
            if (std::equal(check.data() + p, check.data() + p + 3, working.data() + p))
                std::copy_n(codes.data() + p, 3, rgba + p);
    }
    for (std::size_t i = 0; i < std::size_t(pixels) * 4; ++i)
        rgba[i] = std::round(std::clamp(rgba[i], 0.f, 1.f) * levels) / levels;
    state.encoding->toLinear(rgba, std::size_t(pixels));
    return 0;
}
#endif
int oma_image_get_resolution(double *x, double *y);
#if BRIDGE_HERE
int oma_image_get_resolution(double *x, double *y) {
    Document *d = doc();
    if (!d) return 1;
    if (x) *x = d->state().xResolution;
    if (y) *y = d->state().yResolution;
    return 0;
}
#endif
// The resolution a file was opened with: not an edit.
extern "C" int oma_core_set_resolution(double x, double y);
#if BRIDGE_HERE
extern "C" int oma_core_set_resolution(double x, double y) {
    Document *d = doc();
    if (!d || !std::isfinite(x) || !std::isfinite(y) || x < 1 || y < 1) return 1;
    DocumentState next = d->state();
    next.xResolution = std::min(x, 300000.0);
    next.yResolution = std::min(y, 300000.0);
    d->replaceQuietly(std::move(next));
    return 0;
}
#endif
// Print size only: no pixel changes. One undo step.
int oma_image_set_resolution(double x, double y);
#if BRIDGE_HERE
int oma_image_set_resolution(double x, double y) {
    Document *d = doc();
    if (!d || !std::isfinite(x) || !std::isfinite(y) || x < 1 || y < 1 || x > 300000 || y > 300000) return 1;
    if (d->state().xResolution == x && d->state().yResolution == y) return 0;
    DocumentState next = d->state();
    // Type keeps its pixel sizes: runs sized in points take their size at the old resolution. A
    // change of pixel aspect would change its horizontal layout too: refused while there is type.
    const double oldY = next.yResolution;
    if (std::fabs((next.xResolution / x) / (next.yResolution / y) - 1) > 1e-8) {
        bool type = false;
        const std::function<void(const std::vector<LayerPtr> &)> find = [&](const std::vector<LayerPtr> &layers) {
            for (const auto &layer : layers) {
                type |= bool(layer->text);
                find(layer->children);
            }
        };
        find(next.layers);
        if (type) {
            refuse("Type layers keep their size only at a square resolution. Choose the same horizontal and vertical resolution.");
            return 1;
        }
    }
    const std::function<void(std::vector<LayerPtr> &)> keepType = [&](std::vector<LayerPtr> &layers) {
        for (auto &layer : layers) {
            if (layer->text) {
                const textlayer::Font *face = textlayer::findFont(layer->text->font);
                char size[64];
                std::snprintf(size, sizeof size, " %.6gpx", layer->text->size);
                const std::string base = (face ? face->lookup : textlayer::standardFont().lookup) + size;
                auto copy = std::make_shared<Layer>(*layer);
                auto text = std::make_shared<textlayer::TextContent>(*layer->text);
                text->markup = textlayer::absoluteSizes(layer->text->markup, oldY, base);
                // The type record was written for the old resolution: a save writes it again.
                text->sourceRecord = false;
                copy->text = std::move(text);
                layer = std::move(copy);
            }
            if (!layer->children.empty()) {
                auto copy = std::make_shared<Layer>(*layer);
                keepType(copy->children);
                layer = std::move(copy);
            }
        }
    };
    keepType(next.layers);
    next.xResolution = x;
    next.yResolution = y;
    d->commit("Change Image Resolution", std::move(next));
    notify(false);
    return 0;
}
#endif

int oma_doc_width(void);
#if BRIDGE_HERE
int oma_doc_width(void) { Document *d = doc(); return d ? d->state().width : 0; }
#endif
int oma_doc_height(void);
#if BRIDGE_HERE
int oma_doc_height(void) { Document *d = doc(); return d ? d->state().height : 0; }
#endif
int oma_doc_is_open(void);
#if BRIDGE_HERE
int oma_doc_is_open(void) { return doc() != nullptr; }
#endif
void oma_doc_sync(void);
#if BRIDGE_HERE
void oma_doc_sync(void) { if (Document *d = doc()) d->composite(); }
#endif
void oma_doc_invalidate_all(void);
#if BRIDGE_HERE
void oma_doc_invalidate_all(void) {
    if (Document *d = doc()) {
        d->invalidateAll();
        notify(false);
    }
}
#endif
int oma_doc_undo(void);
#if BRIDGE_HERE
int oma_doc_undo(void) {
    Document *d = doc();
    if (!d || oma_filter_active() || oma_style_active()) return 1;
    settleWarp();   // the warp shown is the step this takes back
    const int w = d->state().width, h = d->state().height;
    if (!d->undo()) return 1;
    notifyWhole();
    if ((w != d->state().width || h != d->state().height) && engine().handlers.resized)
        engine().handlers.resized(engine().handlers.resizedData);
    return 0;
}
#endif
int oma_doc_redo(void);
#if BRIDGE_HERE
int oma_doc_redo(void) {
    Document *d = doc();
    if (!d || oma_filter_active() || oma_style_active()) return 1;
    settleWarp();
    const int w = d->state().width, h = d->state().height;
    if (!d->redo()) return 1;
    notifyWhole();
    if ((w != d->state().width || h != d->state().height) && engine().handlers.resized)
        engine().handlers.resized(engine().handlers.resizedData);
    return 0;
}
#endif
int oma_doc_is_dirty(void);
#if BRIDGE_HERE
int oma_doc_is_dirty(void) { return oma_docs_is_dirty(oma_docs_current()); }
#endif
const char *oma_doc_path(void);
#if BRIDGE_HERE
const char *oma_doc_path(void) { Document *d = doc(); return d ? d->path.c_str() : ""; }
#endif

}  // extern "C"
namespace bridge {
// What the view adds to the composite: hidden colour components and shown channels. Linear RGBA.
void applyView(const Document &d, const Rect &rect, float *linear);
}  // namespace
extern "C" {

int oma_doc_read_linear(int x, int y, int w, int h, float *dest);
#if BRIDGE_HERE
int oma_doc_read_linear(int x, int y, int w, int h, float *dest) try {
    Document *d = doc();
    if (!d || !dest || w < 1 || h < 1) return 1;
    OmaStats &stats = engine().stats;
    stats.read_regions++;
    stats.read_pixels += long(w) * h;
    const auto start = std::chrono::steady_clock::now();
    const Surface &composite = d->composite();
    stats.flush_micros += std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count();
    stats.flushes++;
    composite.read({x, y, w, h}, dest);
    d->state().encoding->toLinear(dest, std::size_t(w) * h);
    applyView(*d, {x, y, w, h}, dest);
    return 0;
} catch (const ScratchReadError &failure) {
    refuse(failure.what());
    return 1;
}
#endif

int oma_doc_read_region(int x, int y, int w, int h, unsigned char *dest);
#if BRIDGE_HERE
int oma_doc_read_region(int x, int y, int w, int h, unsigned char *dest) {
    if (!dest || w < 1 || h < 1) return 1;
    std::vector<float> line(std::size_t(w) * h * 4);
    if (oma_doc_read_linear(x, y, w, h, line.data())) return 1;
    for (std::size_t i = 0; i < std::size_t(w) * h; ++i) {
        const float *p = line.data() + i * 4;
        const float a = std::clamp(p[3], 0.f, 1.f);
        unsigned char *out = dest + i * 4;
        for (int c = 0; c < 3; ++c) out[2 - c] = (unsigned char)std::lround(srgbEncode(p[c]) * a * 255.f);
        out[3] = (unsigned char)std::lround(a * 255.f);
    }
    return 0;
}
#endif

int oma_doc_thumbnail_linear(int maxW, int maxH, float *dest, int *outW, int *outH);
#if BRIDGE_HERE
int oma_doc_thumbnail_linear(int maxW, int maxH, float *dest, int *outW, int *outH) {
    Document *d = doc();
    if (!d || !dest || maxW < 1 || maxH < 1 || maxW > 4096 || maxH > 4096) return 1;
    const Surface &surface = d->composite();
    const auto encoding = d->state().encoding;
    thumbnail([&](const Rect &r, float *o) { surface.read(r, o); encoding->toLinear(o, std::size_t(r.w) * r.h); }, surface.width(), surface.height(), maxW, maxH, dest, outW, outH);
    return 0;
}
#endif

const char *oma_doc_profile_name(void);
#if BRIDGE_HERE
const char *oma_doc_profile_name(void) { return doc() ? "sRGB linear" : "No document"; }
#endif
const char *oma_doc_precision_name(void);
#if BRIDGE_HERE
const char *oma_doc_precision_name(void) { return doc() ? "32-bit float linear" : ""; }
#endif
const char *oma_doc_projection_format(void);
#if BRIDGE_HERE
const char *oma_doc_projection_format(void) { return doc() ? "RGBA float" : ""; }
#endif
// The input profile is separate from the RGB space a working PSD uses for its samples.
void oma_doc_set_colour_metadata(const char *json);
#if BRIDGE_HERE
void oma_doc_set_colour_metadata(const char *json) {
    Document *d = doc();
    if (!d || !json || d->state().colourMetadata == json) return;
    DocumentState next = d->state();
    // This setting lives in image resources; it can accompany the original pixels.
    const bool original = d->originalPsd && d->originalPsd->opened.lock() == d->snapshot();
    next.colourMetadata = json;
    d->replaceQuietly(std::move(next));
    if (original) d->originalPsd->opened = d->snapshot();   // what the interface's colour settings were: not an edit
}
#endif
const char *oma_doc_colour_metadata(void);
#if BRIDGE_HERE
const char *oma_doc_colour_metadata(void) {
    const Document *d = doc();
    return d ? d->state().colourMetadata.c_str() : "";
}
#endif
#if BRIDGE_HERE
void oma_colour_set_assumed_cmyk_profile(const char *path) { nativecolour::setAssumedProfile(path); }
char *oma_colour_assumed_cmyk_profile(void) {
    const auto path = nativecolour::assumedProfilePath();
    return path.empty() ? nullptr : g_strdup(path.c_str());
}
#endif
const unsigned char *oma_doc_source_profile(int *size);
#if BRIDGE_HERE
const unsigned char *oma_doc_source_profile(int *size) {
    if (size) *size = 0;
    const Document *d = doc();
    if (!d) return nullptr;
    if (const auto &icc = d->state().sourceIcc) {
        if (size) *size = int(icc->size());
        return icc->data();
    }
    if (!d->state().psd) return nullptr;
    // The caller needs the RGB working-space profile. Only the PSD writer uses the native ICC.
    if (d->state().psd->mode == oma::psd::kCMYK || d->state().psd->mode == oma::psd::kLab) return nullptr;
    for (const auto &r : d->state().psd->resources)
        if (r.id == 1039 && !r.data.empty()) {
            if (size) *size = int(r.data.size());
            return r.data.data();
        }
    return nullptr;
}
#endif
void oma_core_set_source_icc(const unsigned char *icc, int size);
#if BRIDGE_HERE
void oma_core_set_source_icc(const unsigned char *icc, int size) {
    if (!doc() || !icc || size <= 0) return;
    DocumentState next = doc()->state();
    next.sourceIcc = std::make_shared<const std::vector<uint8_t>>(icc, icc + size);
    doc()->replaceQuietly(std::move(next));
}
#endif
// Whether layers blend in linear light (PSD blends in the profile's encoding instead).
int oma_doc_psd_linear_blending(void);
#if BRIDGE_HERE
int oma_doc_psd_linear_blending(void) {
    const Document *d = doc();
    return d && d->state().encoding && d->state().encoding->linearLight() ? 1 : 0;
}
#endif

double oma_doc_memsize(void);
#if BRIDGE_HERE
double oma_doc_memsize(void) {
    Document *d = doc();
    return d ? double(tileBytes()) : 0.0;
}
#endif

// The composite (source 0) or the selected layer's pixels, in 1024 display-encoded
// bins. Channels follow the engine's order: 0 value, 1 red, 2 green, 3 blue, 4 alpha, 5 luminance.
// Adds a surface's samples, in the document's encoding, to 1024 bins on the sRGB scale. channel:
// 0 RGB (the brightest), 1..3 red/green/blue, 4 alpha, 5 luminosity. Clear pixels count only for alpha.
inline void binSurface(const Surface &surface, const ColourEncoding &encoding, int channel, std::vector<double> &bins, double &total) {
    std::vector<float> line(std::size_t(surface.width()) * 4);
    for (int y = 0; y < surface.height(); ++y) {
        surface.read({0, y, surface.width(), 1}, line.data());
        encoding.toLinear(line.data(), std::size_t(surface.width()));   // perceptual from linear light
        for (int x = 0; x < surface.width(); ++x) {
            const float *p = line.data() + std::size_t(x) * 4;
            if (channel != 4 && p[3] <= 0) continue;
            float v;
            switch (channel) {
            case 1: case 2: case 3: v = srgbEncode(p[channel - 1]); break;
            case 4: v = std::clamp(p[3], 0.f, 1.f); break;
            case 5: v = srgbEncode(0.2126f * p[0] + 0.7152f * p[1] + 0.0722f * p[2]); break;
            default: v = std::max({srgbEncode(p[0]), srgbEncode(p[1]), srgbEncode(p[2])}); break;
            }
            bins[std::min(1023, int(v * 1023.f + 0.5f))] += 1;
            total += 1;
        }
    }
}

inline bool histogramBins(int source, int channel, std::vector<double> &bins, double *count) {
    Document *d = doc();
    if (!d) return false;
    // 0 the selected layer's own pixels, 1 the image as shown.
    Surface surface;
    if (source == 1) {
        surface = d->composite();
    } else {
        const Layer *layer = layerById(oma_layer_selected_id());
        if (!layer || layer->isGroup) return false;
        surface = layer->pixels;
    }
    bins.assign(1024, 0.0);
    double total = 0;
    binSurface(surface, *d->state().encoding, channel, bins, total);
    if (count) *count = total;
    return true;
}

int oma_doc_histogram(int source, int channel, double *out, int n);
#if BRIDGE_HERE
int oma_doc_histogram(int source, int channel, double *out, int n) {
    if (!out || n <= 0) return 1;
    std::vector<double> bins;
    if (!histogramBins(source, channel, bins, nullptr)) return 1;
    std::fill(out, out + n, 0.0);
    for (int i = 0; i < 1024; ++i) out[(long long)i * n / 1024] += bins[i];
    const double top = *std::max_element(out, out + n);
    if (top > 0) for (int i = 0; i < n; ++i) out[i] /= top;
    return 0;
}
#endif

int oma_doc_histogram_stats(int source, int channel, double *mean, double *stdDev, double *median, double *pixels);
#if BRIDGE_HERE
int oma_doc_histogram_stats(int source, int channel, double *mean, double *stdDev, double *median, double *pixels) {
    std::vector<double> bins;
    double total = 0;
    if (!histogramBins(source, channel, bins, &total)) return 1;
    double sum = 0, squares = 0, seen = 0;
    int middle = -1;
    for (int i = 0; i < 1024; ++i) {
        const double v = i / 1023.0;
        sum += v * bins[i];
        squares += v * v * bins[i];
        seen += bins[i];
        if (middle < 0 && total > 0 && seen >= total / 2) middle = i;
    }
    const double m = total > 0 ? sum / total : 0;
    if (mean) *mean = m;
    if (stdDev) *stdDev = total > 0 ? std::sqrt(std::max(0.0, squares / total - m * m)) : 0;
    if (median) *median = middle >= 0 ? middle / 1023.0 : 0;
    if (pixels) *pixels = total;
    return 0;
}
#endif

int oma_doc_undo_depth(void);
#if BRIDGE_HERE
int oma_doc_undo_depth(void) { Document *d = doc(); return d ? d->undoCount() : -1; }
#endif
uint64_t oma_history_token(void);
#if BRIDGE_HERE
uint64_t oma_history_token(void) { Document *d = doc(); return d && d->undoCount() ? d->revision() : 0; }
#endif
int oma_history_undo_count(void);
#if BRIDGE_HERE
int oma_history_undo_count(void) { Document *d = doc(); return d ? d->undoCount() : 0; }
#endif
const char *oma_history_undo_name(int i);
#if BRIDGE_HERE
const char *oma_history_undo_name(int i) { Document *d = doc(); return d && i >= 0 && i < d->undoCount() ? d->undoName(i).c_str() : ""; }
#endif
int oma_history_redo_count(void);
#if BRIDGE_HERE
int oma_history_redo_count(void) { Document *d = doc(); return d ? d->redoCount() : 0; }
#endif
const char *oma_history_redo_name(int i);
#if BRIDGE_HERE
const char *oma_history_redo_name(int i) { Document *d = doc(); return d && i >= 0 && i < d->redoCount() ? d->redoName(i).c_str() : ""; }
#endif

int oma_doc_pick_color(int x, int y, double *r, double *g, double *b, double *a);
#if BRIDGE_HERE
int oma_doc_pick_color(int x, int y, double *r, double *g, double *b, double *a) {
    Document *d = doc();
    if (!d || x < 0 || y < 0 || x >= d->state().width || y >= d->state().height) return 1;
    Colour c = d->composite().pixel(x, y);
    d->state().encoding->toLinear(c.data(), 1);
    applyView(*d, {x, y, 1, 1}, c.data());
    if (r) *r = srgbEncode(c[0]);
    if (g) *g = srgbEncode(c[1]);
    if (b) *b = srgbEncode(c[2]);
    if (a) *a = c[3];
    return 0;
}
#endif

// ---- layers ----

int oma_layer_index_path(int id, int *indexes, int capacity);
#if BRIDGE_HERE
int oma_layer_index_path(int id, int *indexes, int capacity) {
    Document *d = doc();
    if (!d) return -1;
    const std::vector<int> path = layerPath(d->state(), id);
    if (path.empty() || (indexes && int(path.size()) > capacity)) return -1;
    if (indexes) std::copy(path.begin(), path.end(), indexes);
    return int(path.size());
}
#endif
int oma_layer_from_index_path(const int *indexes, int depth);
#if BRIDGE_HERE
int oma_layer_from_index_path(const int *indexes, int depth) {
    Document *d = doc();
    if (!d || !indexes || depth < 1) return -1;
    const std::vector<LayerPtr> *list = &d->state().layers;
    const Layer *layer = nullptr;
    for (int i = 0; i < depth; ++i) {
        if (indexes[i] < 0 || indexes[i] >= int(list->size())) return -1;
        layer = (*list)[indexes[i]].get();
        list = &layer->children;
    }
    return layer ? layer->id : -1;
}
#endif
int oma_layer_thumbnail_linear(int id, int maxW, int maxH, float *dest, int *outW, int *outH);
#if BRIDGE_HERE
int oma_layer_thumbnail_linear(int id, int maxW, int maxH, float *dest, int *outW, int *outH) {
    const Layer *layer = layerById(id);
    if (!layer || !dest || maxW < 1 || maxH < 1) return 1;
    if (layer->isGroup) {
        Document *d = doc();
        auto flat = flattened(d->state(), {std::make_shared<Layer>(*layer)}, "");
        const auto encoding = d->state().encoding;
        thumbnail([&](const Rect &r, float *o) { flat->pixels.read(r, o); encoding->toLinear(o, std::size_t(r.w) * r.h); }, flat->pixels.width(), flat->pixels.height(), maxW, maxH, dest, outW, outH);
        return 0;
    }
    if (layer->pixels.width() < 1 || layer->pixels.height() < 1) return 1;
    const auto encoding = doc()->state().encoding;
    thumbnail([&](const Rect &r, float *o) { layerRead(*layer, r, o); encoding->toLinear(o, std::size_t(r.w) * r.h); }, layer->pixels.width(), layer->pixels.height(), maxW, maxH, dest, outW, outH);
    return 0;
}
#endif
int oma_layer_thumbnail(int id, int maxW, int maxH, unsigned char *dest, int *outW, int *outH);
#if BRIDGE_HERE
int oma_layer_thumbnail(int id, int maxW, int maxH, unsigned char *dest, int *outW, int *outH) {
    if (!dest || maxW < 1 || maxH < 1) return 1;
    std::vector<float> pixels(std::size_t(maxW) * maxH * 4);
    int w = 0, h = 0;
    if (oma_layer_thumbnail_linear(id, maxW, maxH, pixels.data(), &w, &h)) return 1;
    for (std::size_t i = 0; i < std::size_t(w) * h; ++i) {
        const float *p = pixels.data() + i * 4;
        const float a = std::clamp(p[3], 0.f, 1.f);
        unsigned char *out = dest + i * 4;
        for (int c = 0; c < 3; ++c) out[2 - c] = (unsigned char)std::lround(srgbEncode(p[c]) * a * 255.f);
        out[3] = (unsigned char)std::lround(a * 255.f);
    }
    if (outW) *outW = w;
    if (outH) *outH = h;
    return 0;
}
#endif
int oma_layer_get_offset(int id, int *x, int *y);
#if BRIDGE_HERE
int oma_layer_get_offset(int id, int *x, int *y) {
    const Layer *layer = layerById(id);
    if (!layer) return 1;
    if (x) *x = layer->x;
    if (y) *y = layer->y;
    return 0;
}
#endif
namespace bridge {
bool redrawFilters(DocumentState &state, int id);
int fillKindOf(const Layer *l);                          // bridge_fills.inc
bool redrawFill(const DocumentState &state, Layer &l);   // bridge_fills.inc
bool fillNeedsRedrawAfterMove(const Layer &l);
bool containsPositionedGradient(const DocumentState &state, const Layer &l);
bool moveLayerRelative(DocumentState &state, int id, int dx, int dy);
}  // namespace

int oma_layer_set_offset(int id, int x, int y);
#if BRIDGE_HERE
int oma_layer_set_offset(int id, int x, int y) {
    Document *d = doc();
    const Layer *layer = layerById(id);
    if (!layer || (inheritedLocks(d->state(), id) & kLockPosition)) return 1;
    if (layer->x == x && layer->y == y) return 0;
    if (containsPositionedGradient(d->state(), *layer)) return 1;
    DocumentState next = d->state();
    const int dx = x - layer->x, dy = y - layer->y;
    editLayer(next, id, [&](Layer &l) { translateLayer(l, dx, dy); });
    if (!redrawFilters(next, id)) return 1;
    d->commit("Move Layer", std::move(next));
    notify();
    return 0;
}
#endif
unsigned long oma_layer_content_revision(int id);
#if BRIDGE_HERE
unsigned long oma_layer_content_revision(int id) {
    const Layer *layer = layerById(id);
    if (!layer) return 0;
    // Tile identity changes with content, so its hash is a revision that also survives undo.
    std::size_t hash = std::size_t(layer->pixels.width()) * 2654435761u + layer->pixels.height();
    for (int row = 0; row < layer->pixels.rows(); ++row)
        for (int column = 0; column < layer->pixels.columns(); ++column)
            hash = hash * 31 + std::size_t(reinterpret_cast<uintptr_t>(layer->pixels.tile(column, row)));
    for (const auto &child : layer->children) hash = hash * 31 + oma_layer_content_revision(child->id);
    return (unsigned long)hash | 1ul;
}
#endif
int oma_layer_set_composited(int id, int on);
#if BRIDGE_HERE
int oma_layer_set_composited(int id, int on) {
    Document *d = doc();
    const Layer *layer = layerById(id);
    if (!layer) return 1;
    if (!on && !layer->visible) return 3;
    DocumentState next = d->state();
    editLayer(next, id, [&](Layer &l) { l.visible = on != 0; });
    d->replaceQuietly(std::move(next));
    notify(false);
    return 0;
}
#endif
int oma_layer_selected_id(void);
#if BRIDGE_HERE
int oma_layer_selected_id(void) {
    Document *d = doc();
    return d && !d->state().selected.empty() ? d->state().selected.front() : -1;
}
#endif
int oma_layer_get_size(int id, int *w, int *h);
#if BRIDGE_HERE
int oma_layer_get_size(int id, int *w, int *h) {
    const Layer *layer = layerById(id);
    if (!layer) return 1;
    Rect area = layer->bounds();
    for (const auto &child : layer->children) area = area.united(child->bounds());
    if (w) *w = area.w;
    if (h) *h = area.h;
    return 0;
}
#endif
int oma_layer_top_count(void);
#if BRIDGE_HERE
int oma_layer_top_count(void) { Document *d = doc(); return d ? int(d->state().layers.size()) : 0; }
#endif
int oma_layer_top_psd_ids(uint32_t *ids, int count);
#if BRIDGE_HERE
int oma_layer_top_psd_ids(uint32_t *ids, int count) {
    Document *d = doc();
    if (!d || !ids || count != oma_layer_top_count()) return 1;
    const auto map = psdLayerIds(d->state());
    for (int i = 0; i < count; ++i) {
        const auto found = map.find(d->state().layers[i]->id);
        ids[i] = found == map.end() ? 0 : found->second;
    }
    return 0;
}
#endif
int oma_layer_top_at(int i);
#if BRIDGE_HERE
int oma_layer_top_at(int i) {
    Document *d = doc();
    return d && i >= 0 && i < int(d->state().layers.size()) ? d->state().layers[i]->id : -1;
}
#endif
// An artboard's background is drawn from its record, not a layer of its own: lists leave it out.
int oma_layer_child_count(int id);
#if BRIDGE_HERE
int oma_layer_child_count(int id) {
    const Layer *l = layerById(id);
    return l ? int(std::count_if(l->children.begin(), l->children.end(), [](const LayerPtr &c) { return !c->derived; })) : 0;
}
#endif
int oma_layer_child_at(int id, int i);
#if BRIDGE_HERE
int oma_layer_child_at(int id, int i) {
    const Layer *l = layerById(id);
    if (!l || i < 0) return -1;
    for (const auto &child : l->children)
        if (!child->derived && i-- == 0) return child->id;
    return -1;
}
#endif
const char *oma_layer_name(int id);
#if BRIDGE_HERE
const char *oma_layer_name(int id) { const Layer *l = layerById(id); return l ? l->name.c_str() : ""; }
#endif
int oma_layer_is_group(int id);
#if BRIDGE_HERE
int oma_layer_is_group(int id) { const Layer *l = layerById(id); return l && l->isGroup; }
#endif
int oma_layer_group_collapsed(int id);
#if BRIDGE_HERE
int oma_layer_group_collapsed(int id) {
    Document *d = doc();
    return d && d->collapsedGroups.count(id);
}
#endif
void oma_layer_set_group_expanded(int id, int expanded);
#if BRIDGE_HERE
void oma_layer_set_group_expanded(int id, int expanded) {
    Document *d = doc();
    if (!d) return;
    if (id == -1) d->setAllGroupsExpanded(expanded);
    else if (expanded) d->collapsedGroups.erase(id);
    else if (oma_layer_is_group(id)) d->collapsedGroups.insert(id);
}
#endif
void oma_layer_reveal_in_panel(int id);
#if BRIDGE_HERE
void oma_layer_reveal_in_panel(int id) {
    Document *d = doc();
    if (!d) return;
    const auto path = layerPath(d->state(), id);
    const auto *list = &d->state().layers;
    for (std::size_t i = 0; i + 1 < path.size(); ++i) {
        const auto &group = (*list)[path[i]];
        d->collapsedGroups.erase(group->id);
        list = &group->children;
    }
}
#endif
bool hiddenTextVisibility(int id, bool *visible);   // bridge_text.inc: text the canvas draws while it is edited
int oma_layer_get_visible(int id);
#if BRIDGE_HERE
int oma_layer_get_visible(int id) {
    bool visible = false;
    if (hiddenTextVisibility(id, &visible)) return visible;
    const Layer *l = layerById(id);
    return l && l->visible;
}
#endif
int oma_layer_get_color_tag(int id);
#if BRIDGE_HERE
int oma_layer_get_color_tag(int id) { const Layer *l = layerById(id); return l ? l->colorTag : 0; }
#endif
int oma_layer_set_color_tag(int id, int tag);
#if BRIDGE_HERE
int oma_layer_set_color_tag(int id, int tag) {
    Document *d = doc();
    const Layer *l = layerById(id);
    if (!l || tag < 0 || tag > 8) return 1;
    if (l->colorTag == tag) return 0;
    DocumentState next = d->state();
    editLayer(next, id, [&](Layer &layer) { layer.colorTag = tag; });
    d->commit("Layer Color", std::move(next));
    notify();
    return 0;
}
#endif
}  // extern "C"
namespace bridge {
// A layer's own setting changed as one step; while its type (or any) is being edited, a step of
// its own beside that edit, which Escape then leaves alone.
inline void layerStep(Document *d, const char *name, int id, const std::function<void(Layer &)> &edit, const std::string &key = {}) {
    if (d->inAction() && textEditOn(*d)) {
        d->commitBeside(name, [&](DocumentState &s) { editLayer(s, id, edit); }, key);
        return;
    }
    DocumentState next = d->state();
    editLayer(next, id, edit);
    if (key.empty()) d->commit(name, std::move(next));
    else d->commitMerged(name, std::move(next), key);
}
}  // namespace
extern "C" {
void oma_layer_set_visible(int id, int visible);
#if BRIDGE_HERE
void oma_layer_set_visible(int id, int visible) {
    Document *d = doc();
    const Layer *l = layerById(id);
    if (!l || l->visible == (visible != 0)) return;
    layerStep(d, "Layer Visibility", id, [&](Layer &layer) { layer.visible = visible != 0; });
    notify();
}
#endif
// A slider's merge key: the change and the layers it changed.
inline std::string mergeKey(const char *name, const std::vector<int> &ids) {
    std::string key = name;
    for (int id : ids) key += ' ' + std::to_string(id);
    return key;
}
double oma_layer_get_opacity(int id);
#if BRIDGE_HERE
double oma_layer_get_opacity(int id) { const Layer *l = layerById(id); return l ? l->opacity : 0; }
#endif
void oma_layer_set_opacity(int id, double opacity);
#if BRIDGE_HERE
void oma_layer_set_opacity(int id, double opacity) {
    Document *d = doc();
    const Layer *l = layerById(id);
    if (!l) return;
    opacity = std::clamp(opacity, 0.0, 1.0);
    if (l->opacity == opacity) return;
    layerStep(d, "Layer Opacity", id, [&](Layer &layer) { layer.opacity = opacity; }, mergeKey("Layer Opacity", {id}));
    notify();
}
#endif
void oma_layers_set_opacity(double opacity, int extendEntry);
#if BRIDGE_HERE
void oma_layers_set_opacity(double opacity, int extendEntry) {
    Document *d = doc();
    if (!d) return;
    opacity = std::clamp(opacity, 0.0, 1.0);
    DocumentState next = d->state();
    bool changedAny = false;
    for (int id : selectedRoots(next))
        if (findLayer(next, id)->opacity != opacity) {
            editLayer(next, id, [&](Layer &layer) { layer.opacity = opacity; });
            changedAny = true;
        }
    if (!changedAny) return;
    const std::string key = mergeKey("Layer Opacity", selectedRoots(next));
    // The first digit typed starts a step; the next digit of the same entry folds into it.
    if (extendEntry) d->commitMerged("Layer Opacity", std::move(next), key);
    else d->commitOpen("Layer Opacity", std::move(next), key);
    notify();
}
#endif
int oma_layer_is_selected(int id);
#if BRIDGE_HERE
int oma_layer_is_selected(int id) {
    Document *d = doc();
    if (!d) return 0;
    const auto &s = d->state().selected;
    return std::find(s.begin(), s.end(), id) != s.end();
}
#endif
int oma_layer_select(int id);
#if BRIDGE_HERE
int oma_layer_select(int id) {
    Document *d = doc();
    if (!layerById(id)) return 1;
    DocumentState next = d->state();
    next.selected = {id};
    d->replaceQuietly(std::move(next));
    notify();
    return 0;
}
#endif
int oma_layer_has_alpha(int id);
#if BRIDGE_HERE
int oma_layer_has_alpha(int id) { return layerById(id) != nullptr; }
#endif
int oma_layer_add_alpha(int id);
#if BRIDGE_HERE
int oma_layer_add_alpha(int id) { return layerById(id) ? 0 : 1; }
#endif

int oma_layer_new(const char *name);
#if BRIDGE_HERE
int oma_layer_new(const char *name) {
    Document *d = doc();
    if (!d) return -1;
    DocumentState next = d->state();
    auto layer = std::make_shared<Layer>();
    layer->id = engine().nextItemId++;
    layer->name = name && *name ? name : "Layer";
    layer->pixels = Surface(next.width, next.height);
    int parent = -1, index = 0;
    if (!next.selected.empty() && ownerList(next, next.selected.front(), &index))
        parent = parentOf(next, next.selected.front());
    const int id = layer->id;
    insertLayer(next, layer, parent, index);
    next.selected = {id};
    d->commit("New Layer", std::move(next));
    notify();
    return id;
}
#endif

// oma_layer_new_fill: bridge_fills.inc.

// A layer as the composite shows it, less its blend mode: its pixels through its effects, then its
// mask and opacity, drawn alone. Its box reaches as far as its effects do.
namespace bridge {
inline Rect layerExtent(const Layer &layer) {
    Rect box = layer.isGroup ? Rect{} : layer.bounds();
    for (const LayerPtr &child : layer.children) box = box.united(layerExtent(*child));
    if (layer.style)
        for (const EffectImage &e : layer.style->effects) box = box.united({e.x, e.y, e.image.width(), e.image.height()});
    return box;
}
}  // namespace

int oma_layer_render_bounds(int id, int *x, int *y, int *w, int *h);
#if BRIDGE_HERE
int oma_layer_render_bounds(int id, int *x, int *y, int *w, int *h) {
    const Layer *l = layerById(id);
    if (!l) return 1;
    const Rect box = layerExtent(*l);
    if (box.empty()) return 1;
    if (x) *x = box.x;
    if (y) *y = box.y;
    if (w) *w = box.w;
    if (h) *h = box.h;
    return 0;
}
#endif

int oma_layer_render_linear(int id, int x, int y, int w, int h, float *dest);
#if BRIDGE_HERE
int oma_layer_render_linear(int id, int x, int y, int w, int h, float *dest) try {
    const Layer *l = layerById(id);
    if (!l || !dest || w < 1 || h < 1) return 1;
    auto alone = std::make_shared<Layer>(*l);
    alone->blend = Blend::Normal;
    alone->passThrough = false;
    alone->clipped = false;
    alone->visible = true;
    Layer holder;
    holder.isGroup = true;
    holder.children = {alone};
    renderChildren(holder, {x, y, w, h}, dest);
    doc()->state().encoding->toLinear(dest, std::size_t(w) * h);
    return 0;
} catch (const ScratchReadError &failure) {
    refuse(failure.what());
    return 1;
}
#endif

// Whether that preview is the layer as seen: Normal, full Fill, unclipped, in plain groups.
int oma_layer_previews_flat(int id);
#if BRIDGE_HERE
int oma_layer_previews_flat(int id) {
    Document *d = doc();
    const Layer *l = layerById(id);
    if (!d || !l || l->blend != Blend::Normal || l->fill < 1.0 || l->clipped || l->knockout) return 0;
    if (containsPositionedGradient(d->state(), *l)) return 0;
    for (int parent = parentOf(d->state(), id); parent >= 0; parent = parentOf(d->state(), parent)) {
        const Layer *g = findLayer(d->state(), parent);
        if (!g || g->style || g->knockout || g->fill < 1.0 || (!g->passThrough && g->blend != Blend::Normal)) return 0;
    }
    return 1;
}
#endif

void oma_layer_debug_modes(int id, char *out, int size);
#if BRIDGE_HERE
void oma_layer_debug_modes(int id, char *out, int size) {
    if (!out || size < 1) return;
    const Layer *l = layerById(id);
    if (!l) { out[0] = 0; return; }
    std::snprintf(out, std::size_t(size), "blend %s%s fill %.3f opacity %.3f%s%s", keyFromBlend(l->blend), l->passThrough ? " (pass)" : "",
                  l->fill, l->opacity, l->clipped ? " clipped" : "", l->blendClipped ? "" : " clbl-off");
}
#endif

// The previous engine wrapped a clipping stack in a neutral group; the core composites clipping
// directly, so no layer is ever such an adapter.
int oma_layer_psd_clipping_adapter(int);
#if BRIDGE_HERE
int oma_layer_psd_clipping_adapter(int) { return 0; }
#endif

int oma_layer_remove(int id);
#if BRIDGE_HERE
int oma_layer_remove(int id) {
    Document *d = doc();
    if (!layerById(id)) return 1;
    DocumentState next = d->state();
    int index = 0;
    const int parent = parentOf(next, id);
    const std::vector<LayerPtr> *owner = ownerList(next, id, &index);
    const int newBase = owner && index > 0 && !findLayer(next, id)->clipped && (*owner)[std::size_t(index - 1)]->clipped ? (*owner)[std::size_t(index - 1)]->id : -1;
    detachLayer(next, id);
    if (newBase >= 0) editLayer(next, newBase, [](Layer &layer) { layer.clipped = false; });
    std::erase(next.selected, id);
    std::erase_if(next.selected, [&](int s) { return !findLayer(next, s); });
    if (next.selected.empty()) {
        const std::vector<LayerPtr> *list = parent < 0 ? &next.layers : &findLayer(next, parent)->children;
        if (!list->empty()) next.selected = {(*list)[std::min(index, int(list->size()) - 1)]->id};
        else if (parent >= 0) next.selected = {parent};
    }
    d->commit("Remove Layer", std::move(next));
    notify();
    return 0;
}
#endif

int oma_layers_set_selected(const int *ids, int count);
#if BRIDGE_HERE
int oma_layers_set_selected(const int *ids, int count) {
    Document *d = doc();
    if (!d || count < 0 || (count && !ids)) return 1;
    DocumentState next = d->state();
    next.selected.clear();
    for (int i = 0; i < count; ++i) {
        if (!findLayer(next, ids[i])) return 1;
        next.selected.push_back(ids[i]);
    }
    d->replaceQuietly(std::move(next));
    notify();
    return 0;
}
#endif
int oma_layers_selected_count(void);
#if BRIDGE_HERE
int oma_layers_selected_count(void) { Document *d = doc(); return d ? int(d->state().selected.size()) : 0; }
#endif
int oma_layers_selected_at(int i);
#if BRIDGE_HERE
int oma_layers_selected_at(int i) {
    Document *d = doc();
    return d && i >= 0 && i < int(d->state().selected.size()) ? d->state().selected[i] : -1;
}
#endif
int oma_layers_nudge(int dx, int dy);
#if BRIDGE_HERE
int oma_layers_nudge(int dx, int dy) {
    Document *d = doc();
    if (!d || (!dx && !dy)) return 1;
    DocumentState next = d->state();
    bool any = false;
    for (int id : selectedRoots(next))
        if (!(inheritedLocks(next, id) & kLockPosition)) {
            if (!moveLayerRelative(next, id, dx, dy)) return 1;
            any = true;
        }
    if (any) {
        d->commit("Nudge Layers", std::move(next));
        notify();
    }
    return 0;
}
#endif
// the reference editor’s Background: the bottom top-level layer, opaque and protected. It stays at the
// bottom, nothing goes beneath it, and renaming or unlocking makes it an ordinary layer.
inline bool isBackgroundLayer(const DocumentState &state, const Layer &l) {
    return !state.layers.empty() && state.layers.back()->id == l.id && !l.isGroup &&
           (l.isBackground || (l.name == "Background" && (l.locks & kLockAlpha) && (l.locks & kLockPosition)));
}
static const Layer *backgroundOf(const DocumentState &state) {
    return !state.layers.empty() && isBackgroundLayer(state, *state.layers.back()) ? state.layers.back().get() : nullptr;
}
int oma_layer_background_id(void);
#if BRIDGE_HERE
int oma_layer_background_id(void) {
    const Document *d = doc();
    const Layer *background = d ? backgroundOf(d->state()) : nullptr;
    return background ? background->id : -1;
}
#endif
inline void makeOrdinary(Layer &l) {
    l.isBackground = false;
    l.locks &= ~(kLockAlpha | kLockPosition);
}

int oma_layer_rename(int id, const char *name);
#if BRIDGE_HERE
int oma_layer_rename(int id, const char *name) {
    Document *d = doc();
    const Layer *l = layerById(id);
    if (!l || !name || !*name) return 1;
    if (l->name == name) return 0;
    const bool background = isBackgroundLayer(d->state(), *l);
    const std::string to = name;
    layerStep(d, "Rename Layer", id, [&](Layer &layer) {
        layer.name = to;
        if (background) makeOrdinary(layer);
    });
    notify();
    return 0;
}
#endif

inline int stackStep(int id, int step, const char *name) {
    Document *d = doc();
    if (!layerById(id)) return 1;
    DocumentState next = d->state();
    int index = 0;
    const std::vector<LayerPtr> *list = ownerList(next, id, &index);
    const int target = index + step;
    if (target < 0 || target >= int(list->size())) return 1;
    // The Background keeps the bottom.
    if (const Layer *background = backgroundOf(next))
        if (list == &next.layers && (background->id == id || target == int(list->size()) - 1)) return 1;
    const int parent = parentOf(next, id);
    LayerPtr layer = detachLayer(next, id);
    insertLayer(next, layer, parent, target);
    d->commit(name, std::move(next));
    notify();
    return 0;
}
int oma_layer_raise(int id);
#if BRIDGE_HERE
int oma_layer_raise(int id) { return stackStep(id, -1, "Bring Forward"); }
#endif
int oma_layer_lower(int id);
#if BRIDGE_HERE
int oma_layer_lower(int id) { return stackStep(id, 1, "Send Backward"); }
#endif

int oma_layer_reorder(int id, int parent, int index);
#if BRIDGE_HERE
int oma_layer_reorder(int id, int parent, int index) {
    Document *d = doc();
    const Layer *layer = layerById(id);
    if (!layer || layer->derived) return 1;
    if (parent >= 0) {
        const Layer *group = layerById(parent);
        if (!group || !group->isGroup || parent == id || isDescendant(*layer, parent)) return 1;
        // Artboards sit at the top level.
        if (layer->artboard) {
            refuse("Artboards can't be put inside a group or another artboard.");
            return 1;
        }
    }
    DocumentState next = d->state();
    if (const Layer *background = backgroundOf(next)) {
        if (background->id == id) return 1;
        // Top level, at or past the Background's place, would be beneath it.
        if (parent < 0 && index >= int(next.layers.size()) - (parentOf(next, id) < 0 ? 1 : 0)) return 1;
    }
    // Already there: nothing to do, no step.
    int at = -1;
    if (ownerList(next, id, &at) && parentOf(next, id) == parent && at == index) return 0;
    LayerPtr moving = detachLayer(next, id);
    insertLayer(next, moving, parent, index);
    d->commit("Reorder Layers", std::move(next));
    notify();
    return 0;
}
#endif

// Keep the menu and Ctrl+G in agreement, including a selection that spans
// groups, or that includes a group and one of its children.
inline const char *groupRefusal(const DocumentState &state, const std::vector<int> &roots) {
    const int parent = parentOf(state, roots.front());
    for (int id : roots) {
        const Layer *layer = findLayer(state, id);
        if (layer->locks & (kLockPosition | kLockAll)) return "Unlock layer positions before grouping them.";
        if (layer->artboard) return "Artboards can't be put inside a group or another artboard.";
        if (parentOf(state, id) != parent) return "Select layers in the same group to group them.";
    }
    return nullptr;
}

int oma_layer_can_group_selected(void);
#if BRIDGE_HERE
int oma_layer_can_group_selected(void) {
    const Document *d = doc();
    if (!d) return 0;
    const auto roots = selectedRoots(d->state());
    return !roots.empty() && !groupRefusal(d->state(), roots);
}
#endif

int oma_layer_group_selected(void);
#if BRIDGE_HERE
int oma_layer_group_selected(void) {
    Document *d = doc();
    if (!d) return -1;
    DocumentState next = d->state();
    const std::vector<int> roots = selectedRoots(next);
    if (roots.empty()) return -1;
    if (const char *reason = groupRefusal(next, roots)) {
        refuse(reason);
        return -1;
    }
    const int parent = parentOf(next, roots.front());
    int index = 0;
    ownerList(next, roots.front(), &index);
    auto group = std::make_shared<Layer>();
    group->id = engine().nextItemId++;
    group->isGroup = true;
    group->passThrough = true;   // PSD groups pass through until given a mode
    group->name = "Group";
    for (int id : roots) group->children.push_back(detachLayer(next, id));
    const int groupId = group->id;
    insertLayer(next, group, parent, index);
    next.selected = {groupId};
    d->commit("Group Layers", std::move(next));
    notify();
    return groupId;
}
#endif

int oma_layer_ungroup_selected(void);
#if BRIDGE_HERE
int oma_layer_ungroup_selected(void) {
    Document *d = doc();
    if (!d) return -1;
    DocumentState next = d->state();
    std::vector<int> released;
    int count = 0;
    for (int id : selectedRoots(next)) {
        const Layer *layer = findLayer(next, id);
        if (!layer || !layer->isGroup) continue;
        // An artboard's background goes with its record.
        std::vector<LayerPtr> children;
        for (const auto &child : layer->children)
            if (!child->derived) children.push_back(child);
        int index = 0;
        ownerList(next, id, &index);
        const int parent = parentOf(next, id);
        detachLayer(next, id);
        for (std::size_t i = 0; i < children.size(); ++i) {
            insertLayer(next, children[i], parent, index + int(i));
            released.push_back(children[i]->id);
        }
        ++count;
    }
    if (!count) return -1;
    next.selected = released;
    d->commit("Ungroup Layers", std::move(next));
    notify();
    return 0;
}
#endif

inline int mergeInto(std::vector<int> ids, const char *undoName, const std::string &name) {
    Document *d = doc();
    if (!d || ids.empty()) return -1;
    {
        bool locked = false;
        const std::function<void(const Layer &)> look = [&](const Layer &l) {
            locked = locked || (l.locks & (kLockPixels | kLockAll));
            for (const auto &child : l.children) look(*child);
        };
        for (int id : ids)
            if (const Layer *l = findLayer(d->state(), id)) look(*l);
        if (locked) {
            refuse("A layer to merge is locked. Unlock it first.");
            return -1;
        }
    }
    DocumentState next = d->state();
    std::vector<LayerPtr> parts;
    for (int id : ids) parts.push_back(std::make_shared<Layer>(*findLayer(next, id)));
    int index = 0;
    ownerList(next, ids.front(), &index);
    const int parent = parentOf(next, ids.front());
    // Merging down onto the Background gives the Background.
    const Layer *background = backgroundOf(next);
    const bool ontoBackground = background && std::count(ids.begin(), ids.end(), background->id);
    auto merged = flattened(next, parts, ontoBackground ? std::string("Background") : name);
    if (ontoBackground) {
        auto protectedLayer = std::make_shared<Layer>(*merged);
        protectedLayer->isBackground = true;
        protectedLayer->locks |= kLockAlpha | kLockPosition;
        merged = std::move(protectedLayer);
    }
    for (int id : ids) detachLayer(next, id);
    const int mergedId = merged->id;
    insertLayer(next, merged, parent, index);
    next.selected = {mergedId};
    d->commit(undoName, std::move(next));
    notify();
    return mergedId;
}

// Merging and stamping answer 0 when done, 1 when not; the result is the selected layer.
int oma_layer_merge_selected(void);
#if BRIDGE_HERE
int oma_layer_merge_selected(void) {
    Document *d = doc();
    if (!d) return 1;
    const DocumentState &state = d->state();
    std::vector<int> roots = selectedRoots(state);
    if (roots.empty()) return 1;
    if (roots.size() == 1 && findLayer(state, roots[0])->isGroup)
        return mergeInto(roots, "Merge Group", findLayer(state, roots[0])->name) >= 0 ? 0 : 1;
    if (roots.size() == 1) {
        int index = 0;
        const std::vector<LayerPtr> *list = ownerList(state, roots[0], &index);
        if (index + 1 >= int(list->size())) return 1;
        const std::string below = (*list)[index + 1]->name;
        roots.push_back((*list)[index + 1]->id);
        return mergeInto(roots, "Merge Down", below) >= 0 ? 0 : 1;
    }
    return mergeInto(roots, "Merge Layers", findLayer(state, roots.front())->name) >= 0 ? 0 : 1;
}
#endif

int oma_layer_merge_visible(void);
#if BRIDGE_HERE
int oma_layer_merge_visible(void) {
    Document *d = doc();
    if (!d) return 1;
    std::vector<int> ids;
    for (const auto &layer : d->state().layers) if (layer->visible) ids.push_back(layer->id);
    if (ids.empty()) return 1;
    return mergeInto(ids, "Merge Visible", findLayer(d->state(), ids.back())->name) >= 0 ? 0 : 1;
}
#endif

inline int stamp(std::vector<LayerPtr> layers) {
    Document *d = doc();
    if (!d || layers.empty()) return -1;
    DocumentState next = d->state();
    auto merged = flattened(next, std::move(layers), "Layer");
    const int id = merged->id;
    int parent = -1, index = 0;
    if (!next.selected.empty() && ownerList(next, next.selected.front(), &index)) parent = parentOf(next, next.selected.front());
    insertLayer(next, merged, parent, index);
    next.selected = {id};
    d->commit("Stamp Layers", std::move(next));
    notify();
    return id;
}
int oma_layer_stamp_visible(void);
#if BRIDGE_HERE
int oma_layer_stamp_visible(void) { Document *d = doc(); return d && stamp(d->state().layers) >= 0 ? 0 : 1; }
#endif
int oma_layer_stamp_selected(void);
#if BRIDGE_HERE
int oma_layer_stamp_selected(void) {
    Document *d = doc();
    if (!d) return 1;
    std::vector<LayerPtr> layers;
    for (int id : selectedRoots(d->state())) layers.push_back(std::make_shared<Layer>(*findLayer(d->state(), id)));
    return stamp(std::move(layers)) >= 0 ? 0 : 1;
}
#endif
// The interface's order of blend modes. Darker and Lighter Color arrive from files only.
static const Blend kBlendOrder[] = {
    Blend::Normal, Blend::Dissolve, Blend::Darken, Blend::Multiply, Blend::ColorBurn, Blend::LinearBurn, Blend::Lighten,
    Blend::Screen, Blend::ColorDodge, Blend::LinearDodge, Blend::Overlay, Blend::SoftLight, Blend::HardLight,
    Blend::VividLight, Blend::LinearLight, Blend::PinLight, Blend::HardMix, Blend::Difference, Blend::Exclusion,
    Blend::Subtract, Blend::Divide, Blend::Hue, Blend::Saturation, Blend::Color, Blend::Luminosity};
int oma_blend_mode_count(void);
#if BRIDGE_HERE
int oma_blend_mode_count(void) { return int(std::size(kBlendOrder)); }
#endif
const char *oma_blend_mode_name(int i);
#if BRIDGE_HERE
const char *oma_blend_mode_name(int i) {
    static const char *const names[] = {
        "Normal", "Dissolve", "Darken", "Multiply", "Color Burn", "Linear Burn", "Lighten", "Screen", "Color Dodge",
        "Linear Dodge (Add)", "Overlay", "Soft Light", "Hard Light", "Vivid Light", "Linear Light", "Pin Light", "Hard Mix",
        "Difference", "Exclusion", "Subtract", "Divide", "Hue", "Saturation", "Color", "Luminosity"};
    static_assert(std::size(names) == std::size(kBlendOrder));
    return i >= 0 && i < int(std::size(names)) ? names[i] : "";
}
#endif
int oma_layer_get_blend_index(int id);
#if BRIDGE_HERE
int oma_layer_get_blend_index(int id) {
    const Layer *l = layerById(id);
    if (!l) return 0;
    for (int i = 0; i < int(std::size(kBlendOrder)); ++i) if (kBlendOrder[i] == l->blend) return i;
    return 0;
}
#endif
int oma_layer_set_blend_index(int id, int index);
#if BRIDGE_HERE
int oma_layer_set_blend_index(int id, int index) {
    Document *d = doc();
    const Layer *l = layerById(id);
    if (!l || index < 0 || index >= int(std::size(kBlendOrder))) return 1;
    if (l->blend == kBlendOrder[index] && !l->passThrough) return 0;   // Pass Through keeps Normal underneath
    layerStep(d, "Blend Mode", id, [&](Layer &layer) { layer.blend = kBlendOrder[index]; layer.passThrough = false; });
    notify();
    return 0;
}
#endif
int oma_layers_blend(int index);
#if BRIDGE_HERE
int oma_layers_blend(int index) {
    Document *d = doc();
    if (!d || index < 0 || index >= int(std::size(kBlendOrder))) return 1;
    DocumentState next = d->state();
    for (int id : selectedRoots(next)) editLayer(next, id, [&](Layer &layer) { layer.blend = kBlendOrder[index]; layer.passThrough = false; });
    d->commit("Blend Mode", std::move(next));
    notify();
    return 0;
}
#endif
int oma_layer_is_pass_through(int id);
#if BRIDGE_HERE
int oma_layer_is_pass_through(int id) { const Layer *l = layerById(id); return l && l->passThrough; }
#endif
double oma_layer_get_fill(int id);
#if BRIDGE_HERE
double oma_layer_get_fill(int id) { const Layer *l = layerById(id); return l ? l->fill : 1.0; }
#endif
int oma_layer_set_fill(int id, double fill);
#if BRIDGE_HERE
int oma_layer_set_fill(int id, double fill) {
    Document *d = doc();
    const Layer *l = layerById(id);
    if (!l || !std::isfinite(fill) || fill < 0 || fill > 1) return 1;
    if (l->fill == fill) return 0;
    layerStep(d, "Layer Fill", id, [&](Layer &layer) { layer.fill = fill; }, mergeKey("Layer Fill", {id}));
    notify();
    return 0;
}
#endif
int oma_layers_set_fill(double fill);
#if BRIDGE_HERE
int oma_layers_set_fill(double fill) {
    Document *d = doc();
    if (!d || !std::isfinite(fill) || fill < 0 || fill > 1) return 1;
    DocumentState next = d->state();
    const std::vector<int> roots = selectedRoots(next);
    bool changed = false;
    for (int id : roots) {
        const Layer *layer = findLayer(next, id);
        if (layer && layer->fill != fill)
            changed |= editLayer(next, id, [&](Layer &edited) { edited.fill = fill; });
    }
    if (!changed) return 0;
    d->commitMerged("Layer Fill", std::move(next), mergeKey("Layer Fill", roots));
    notify();
    return 0;
}
#endif
int oma_layer_is_clipped(int id);
#if BRIDGE_HERE
int oma_layer_is_clipped(int id) { const Layer *l = layerById(id); return l && l->clipped; }
#endif
int oma_layer_is_clipping_base(int id);
#if BRIDGE_HERE
int oma_layer_is_clipping_base(int id) {
    Document *d = doc();
    if (!d || !layerById(id)) return 0;
    int index = 0;
    const std::vector<LayerPtr> *list = ownerList(d->state(), id, &index);
    return index > 0 && (*list)[std::size_t(index) - 1]->clipped && !(*list)[std::size_t(index)]->clipped;
}
#endif
int oma_layer_toggle_clipping(void);
#if BRIDGE_HERE
int oma_layer_toggle_clipping(void) {
    const int id = oma_layer_selected_id();
    Document *d = doc();
    const Layer *l = layerById(id);
    if (!l) return 1;
    DocumentState next = d->state();
    int index = 0;
    const std::vector<LayerPtr> *list = ownerList(next, id, &index);
    if (!list) return 1;
    if (!l->clipped) {
        if (index + 1 >= int(list->size())) return 1;   // nothing below to clip to
        editLayer(next, id, [&](Layer &layer) { layer.clipped = true; });
        d->commit("Create Clipping Mask", std::move(next));
        notify();
        return 0;
    }
    std::vector<int> released;
    for (int i = index; i >= 0 && (*list)[std::size_t(i)]->clipped; --i) released.push_back((*list)[std::size_t(i)]->id);
    for (int r : released) editLayer(next, r, [&](Layer &layer) { layer.clipped = false; });
    d->commit("Release Clipping Mask", std::move(next));
    notify();
    return 0;
}
#endif
// A layer's pixel (user) mask: not a vector mask's render nor an artboard's bounds.
inline const MaskPtr *pixelMask(const Layer &layer) {
    for (const MaskPtr *slot : {&layer.mask, &layer.secondMask})
        if (*slot && !(*slot)->fromVector && !(*slot)->derived) return slot;
    return nullptr;
}
// The same slot, to put a painted mask back into.
inline MaskPtr *editableMaskSlot(Layer &layer) { return const_cast<MaskPtr *>(pixelMask(layer)); }
int oma_layer_has_mask(int id);
#if BRIDGE_HERE
int oma_layer_has_mask(int id) { const Layer *l = layerById(id); return l && pixelMask(*l); }
#endif

// Reveal all (0), hide all (1), from selection (2) or from the layer's alpha (3). The mask becomes
// the paint target.
int oma_layer_mask_add(int id, int type);
#if BRIDGE_HERE
int oma_layer_mask_add(int id, int type) {
    Document *d = doc();
    const Layer *l = layerById(id);
    if (!d || !l || pixelMask(*l) || (l->mask && l->secondMask) || type < 0 || type > 3) return 1;
    auto mask = std::make_shared<LayerMask>();
    mask->outside = type == 1 || type == 2 || type == 3 ? 0.f : 1.f;
    // Reveal Selection: the selection's own tiles, which hold their value in red as a mask does.
    if (type == 2 && d->state().selection) mask->pixels = *d->state().selection;
    if (type == 3 && !l->isGroup && l->pixels.width() > 0 && l->pixels.height() > 0) {
        const int w = l->pixels.width(), h = l->pixels.height();
        std::vector<float> rgba(std::size_t(w) * h * 4);
        l->pixels.read({0, 0, w, h}, rgba.data());
        for (std::size_t i = 0; i < rgba.size(); i += 4) rgba[i] = rgba[i + 1] = rgba[i + 2] = rgba[i + 3], rgba[i + 3] = 1.f;
        mask->x = l->x;
        mask->y = l->y;
        mask->pixels = Surface(w, h);
        mask->pixels.write({0, 0, w, h}, rgba.data());
    }
    DocumentState next = d->state();
    editLayer(next, id, [&](Layer &layer) { (layer.mask ? layer.secondMask : layer.mask) = mask; });
    d->commit("Add Layer Mask", std::move(next));
    Engine &e = engine();
    if (std::find(e.maskTargets.begin(), e.maskTargets.end(), id) == e.maskTargets.end()) e.maskTargets.push_back(id);
    notify();
    return 0;
}
#endif

// Discards the mask, or applies it first: the layer's alpha multiplied by it.
int oma_layer_mask_remove(int id, int apply);
#if BRIDGE_HERE
int oma_layer_mask_remove(int id, int apply) {
    Document *d = doc();
    const Layer *l = layerById(id);
    if (!d || !l || !pixelMask(*l)) return 1;
    const LayerMask mask = **pixelMask(*l);
    DocumentState next = d->state();
    editLayer(next, id, [&](Layer &layer) {
        if (apply && !layer.isGroup && layer.pixels.width() > 0 && layer.pixels.height() > 0) {
            const int w = layer.pixels.width(), h = layer.pixels.height();
            std::vector<float> rgba(std::size_t(w) * h * 4), m(std::size_t(w) * 4);
            layer.pixels.read({0, 0, w, h}, rgba.data());
            for (int y = 0; y < h; ++y) {
                std::fill(m.begin(), m.end(), 0.f);
                mask.pixels.read({layer.x - mask.x, layer.y + y - mask.y, w, 1}, m.data());
                for (int x = 0; x < w; ++x) {
                    const int ix = layer.x + x, iy = layer.y + y;
                    const bool inside = ix >= mask.x && ix < mask.x + mask.pixels.width() && iy >= mask.y && iy < mask.y + mask.pixels.height();
                    const float v = mask.disabled ? 1.f : inside ? m[std::size_t(x) * 4] : mask.outside;
                    rgba[(std::size_t(y) * w + x) * 4 + 3] *= v;
                }
            }
            layer.pixels = Surface(w, h);
            layer.pixels.write({0, 0, w, h}, rgba.data());
        }
        for (MaskPtr *slot : {&layer.mask, &layer.secondMask})
            if (*slot && !(*slot)->fromVector && !(*slot)->derived) { slot->reset(); break; }
        if (!layer.mask && layer.secondMask) std::swap(layer.mask, layer.secondMask);
        layer.maskShown = false;
    });
    d->commit(apply ? "Apply Layer Mask" : "Delete Layer Mask", std::move(next));
    Engine &e = engine();
    e.maskTargets.erase(std::remove(e.maskTargets.begin(), e.maskTargets.end(), id), e.maskTargets.end());
    notify();
    return 0;
}
#endif

int oma_layer_mask_get_edit(int id);
#if BRIDGE_HERE
int oma_layer_mask_get_edit(int id) {
    const Layer *l = layerById(id);
    const auto &targets = engine().maskTargets;
    return l && pixelMask(*l) && std::find(targets.begin(), targets.end(), id) != targets.end();
}
#endif

int oma_layer_mask_set_edit(int id, int on);
#if BRIDGE_HERE
int oma_layer_mask_set_edit(int id, int on) {
    const Layer *l = layerById(id);
    if (!l || (on && !pixelMask(*l))) return 1;
    auto &targets = engine().maskTargets;
    targets.erase(std::remove(targets.begin(), targets.end(), id), targets.end());
    if (on) targets.push_back(id);
    if (on && engine().filterMaskTarget == id) engine().filterMaskTarget = -1;
    notify();
    return 0;
}
#endif

int oma_layer_mask_get_show(int id);
#if BRIDGE_HERE
int oma_layer_mask_get_show(int id) { const Layer *l = layerById(id); return l && l->maskShown && pixelMask(*l); }
#endif

int oma_layer_mask_set_show(int id, int on);
#if BRIDGE_HERE
int oma_layer_mask_set_show(int id, int on) {
    Document *d = doc();
    const Layer *l = layerById(id);
    if (!d || !l || (on && !pixelMask(*l))) return 1;
    if (l->maskShown == (on != 0)) return 0;
    DocumentState next = d->state();
    // One mask at a time is shown alone.
    if (on) {
        std::vector<int> shown;
        forEachLayer(next, [&](const Layer &other) { if (other.maskShown) shown.push_back(other.id); });
        for (int other : shown) editLayer(next, other, [](Layer &layer) { layer.maskShown = false; });
    }
    editLayer(next, id, [&](Layer &layer) { layer.maskShown = on != 0; });
    d->commit("Show Layer Mask", std::move(next));
    d->invalidateAll();
    notifyWhole();
    return 0;
}
#endif

// The mask in grey, as BGRA bytes like a layer thumbnail.
int oma_layer_mask_thumbnail(int id, int maxW, int maxH, unsigned char *dest, int *outW, int *outH);
#if BRIDGE_HERE
int oma_layer_mask_thumbnail(int id, int maxW, int maxH, unsigned char *dest, int *outW, int *outH) {
    const Layer *l = layerById(id);
    if (!l || !dest || maxW < 1 || maxH < 1 || !pixelMask(*l)) return 1;
    const LayerMask &mask = **pixelMask(*l);
    // The layer's own extent, or the canvas for an empty one.
    Rect extent = l->bounds();
    if (extent.empty()) extent = {0, 0, doc()->state().width, doc()->state().height};
    std::vector<float> grey(std::size_t(maxW) * maxH * 4);
    int w = 0, h = 0;
    thumbnail([&](const Rect &r, float *o) {
        std::vector<float> samples(std::size_t(r.w) * 4);
        for (int y = 0; y < r.h; ++y) {
            std::fill(samples.begin(), samples.end(), 0.f);
            const int iy = extent.y + r.y + y;
            mask.pixels.read({extent.x + r.x - mask.x, iy - mask.y, r.w, 1}, samples.data());
            for (int x = 0; x < r.w; ++x) {
                const int ix = extent.x + r.x + x;
                const bool inside = ix >= mask.x && ix < mask.x + mask.pixels.width() && iy >= mask.y && iy < mask.y + mask.pixels.height();
                const float v = inside ? samples[std::size_t(x) * 4] : mask.outside;
                float *p = o + (std::size_t(y) * r.w + x) * 4;
                p[0] = p[1] = p[2] = v;
                p[3] = 1.f;
            }
        }
    }, extent.w, extent.h, maxW, maxH, grey.data(), &w, &h);
    for (std::size_t i = 0; i < std::size_t(w) * h; ++i) {
        unsigned char *out = dest + i * 4;
        out[0] = out[1] = out[2] = (unsigned char)std::lround(std::clamp(grey[i * 4], 0.f, 1.f) * 255.f);
        out[3] = 255;
    }
    if (outW) *outW = w;
    if (outH) *outH = h;
    return 0;
}
#endif
int oma_layer_mask_get_apply(int id);
#if BRIDGE_HERE
int oma_layer_mask_get_apply(int id) { const Layer *l = layerById(id); return l && pixelMask(*l) && !(*pixelMask(*l))->disabled; }
#endif
int oma_layer_mask_set_apply(int id, int on);
#if BRIDGE_HERE
int oma_layer_mask_set_apply(int id, int on) {
    Document *d = doc();
    const Layer *l = layerById(id);
    if (!l || !pixelMask(*l)) return 1;
    DocumentState next = d->state();
    editLayer(next, id, [&](Layer &layer) {
        for (MaskPtr *slot : {&layer.mask, &layer.secondMask})
            if (*slot && !(*slot)->fromVector && !(*slot)->derived) {
                auto mask = std::make_shared<LayerMask>(**slot);
                mask->disabled = !on;
                *slot = mask;
                break;
            }
    });
    d->commit("Enable Layer Mask", std::move(next));
    notify();
    return 0;
}
#endif
int oma_layer_is_adjustment(int id);
#if BRIDGE_HERE
int oma_layer_is_adjustment(int id) { const Layer *l = layerById(id); return l && l->isAdjustment; }
#endif

int oma_layer_duplicate(int id);
#if BRIDGE_HERE
int oma_layer_duplicate(int id) {
    Document *d = doc();
    const Layer *layer = layerById(id);
    if (!layer) return -1;
    DocumentState next = d->state();
    int index = 0;
    ownerList(next, id, &index);
    const int parent = parentOf(next, id);
    LayerPtr copy = cloneTree(*layer, layer->name + " copy");
    const int copyId = copy->id;
    insertLayer(next, copy, parent, index);
    next.selected = {copyId};
    d->commit("Duplicate Layer", std::move(next));
    notify();
    return copyId;
}
#endif

inline int lockBit(int which) {
    return which == 0 ? kLockAlpha : which == 1 ? kLockPixels : which == 2 ? kLockPosition : 0;
}
int oma_layer_get_lock(int id, int which);
#if BRIDGE_HERE
int oma_layer_get_lock(int id, int which) {
    const Layer *l = layerById(id);
    return l && (l->locks & lockBit(which)) ? 1 : 0;
}
#endif
int oma_layer_set_lock(int id, int which, int on);
#if BRIDGE_HERE
int oma_layer_set_lock(int id, int which, int on) {
    Document *d = doc();
    const Layer *l = layerById(id);
    const int bit = lockBit(which);
    if (!l || !bit) return 1;
    if (((l->locks & bit) != 0) == (on != 0)) return 0;
    DocumentState next = d->state();
    // Unlocking the Background's transparency or position makes it Layer 0.
    if (!on && (bit & (kLockAlpha | kLockPosition)) && isBackgroundLayer(next, *l)) {
        editLayer(next, id, [&](Layer &layer) {
            layer.name = "Layer 0";
            makeOrdinary(layer);
        });
        d->commit("Layer From Background", std::move(next));
        notify();
        return 0;
    }
    editLayer(next, id, [&](Layer &layer) { layer.locks = on ? layer.locks | bit : layer.locks & ~bit; });
    d->commit("Lock Layer", std::move(next));
    notify();
    return 0;
}
#endif

// ---- the colours a new document can fill with, 0..1 sRGB ----

void oma_brush_set_color(double r, double g, double b);
#if BRIDGE_HERE
void oma_brush_set_color(double r, double g, double b) { double *c = engine().foreground; c[0] = r; c[1] = g; c[2] = b; }
#endif
void oma_brush_get_color(double *r, double *g, double *b);
#if BRIDGE_HERE
void oma_brush_get_color(double *r, double *g, double *b) {
    const double *c = engine().foreground;
    if (r) *r = c[0];
    if (g) *g = c[1];
    if (b) *b = c[2];
}
#endif
void oma_bg_set_color(double r, double g, double b);
#if BRIDGE_HERE
void oma_bg_set_color(double r, double g, double b) { double *c = engine().background; c[0] = r; c[1] = g; c[2] = b; }
#endif
void oma_bg_get_color(double *r, double *g, double *b);
#if BRIDGE_HERE
void oma_bg_get_color(double *r, double *g, double *b) {
    const double *c = engine().background;
    if (r) *r = c[0];
    if (g) *g = c[1];
    if (b) *b = c[2];
}
#endif

}  // extern "C"

// ---- selection ----
// The selection is part of each document state, so every change is one undo step and undo brings
// the old one back. Changing it draws nothing: the composite is untouched.

namespace bridge {

inline int selectionStep(const char *name, SelectionPtr selection, std::shared_ptr<const ObjectClear> objectClear = {}) {
    Document *d = doc();
    if (!d) return 1;
    if (selection == d->state().selection) return 0;
    DocumentState next = d->state();
    next.selection = std::move(selection);
    next.objectClear = std::move(objectClear);
    next.clearedSelection.reset();
    next.beforeClear.reset();
    d->commit(name, std::move(next));
    notify(false);
    return 0;
}

// The current selection when there is one to modify; null otherwise.
inline SelectionPtr modifiable() {
    Document *d = doc();
    return d ? d->state().selection : nullptr;
}

inline bool hasBlock(const Layer &layer, std::initializer_list<const char *> keys) {
    if (!layer.psd) return false;
    for (const auto &block : layer.psd->blocks)
        for (const char *key : keys)
            if (block.key == key) return true;
    return false;
}

// Live type, Smart Objects and fill layers draw their own pixels: painting needs them rasterized first.
inline bool needsRasterize(const Layer &layer) {
    return layer.text || hasBlock(layer, {"TySh", "SoLd", "SoLE", "PlLd", "SoCo", "GdFl", "PtFl"});
}

// Live type as plain pixels from now on: its text and the reference editor’s type record go.
inline void rasterizeText(Layer &layer) {
    if (!layer.text && !hasBlock(layer, {"TySh"})) return;
    layer.text.reset();
    if (layer.psd) {
        auto source = std::make_shared<PsdLayerSource>(*layer.psd);
        source->blocks.erase(std::remove_if(source->blocks.begin(), source->blocks.end(),
                                            [](const auto &b) { return b.key == "TySh" || b.key == "omTx"; }),
                             source->blocks.end());
        layer.psd = std::move(source);
    }
}

// Live type through an affine change of the document (x' = a0 x + a1 y + a2, y' = a3 x + a4 y +
// a5) at its resolution afterwards: its own transform and anchor follow and it draws again, as
// PSD keeps type live through Image Size, flips and rotation. False when it cannot.
inline bool transformTextLayer(Layer &layer, const double a[6], double xres, double yres) {
    if (!layer.text || layer.isGroup) return false;
    textlayer::TextContent t = *layer.text;
    int x = layer.x, y = layer.y;
    if (!textlayer::transformType(t, a, xres, yres, &x, &y)) return false;
    t.sourceRecord = false;
    textlayer::TextRaster raster;
    if (!textlayer::renderText(t, xres, yres, &raster, nullptr)) return false;
    layer.text = std::make_shared<const textlayer::TextContent>(std::move(t));
    layer.pixels = std::move(raster.pixels);
    layer.x = x;
    layer.y = y;
    layer.textGamma = layer.text->compositionVersion == 1;
    layer.effectShape.reset();
    return true;
}

// A Smart Object through an affine change of the document (as transformTextLayer): its placement
// moves and it draws again from its source at the document's resolution afterwards. When the
// source cannot be drawn its pixels stay as the caller transformed them, under the new placement.
inline bool transformSmartLayer(Layer &layer, const double a[6], const DocumentState &state, bool imageSize) {
    if (!layer.smart || layer.isGroup) return false;
    auto placement = std::make_shared<SmartPlacement>(smart::transformed(*layer.smart, a));
    if (imageSize) *placement = smart::snapped(*placement);
    layer.smart = placement;
    // Warp and Smart Filters are not drawn here yet: such an object keeps the pixels the caller
    // transformed, under its moved placement, rather than lose its look.
    if ((placement->warped && !placement->drawableWarp()) || placement->filtered) return false;
    std::shared_ptr<const SmartSource> source;
    if (state.smartSources)
        for (const auto &s : *state.smartSources)
            if (s && s->id == placement->sourceId) source = s;
    std::string error;
    const auto decoded = source ? smart::decode(*source, &error) : nullptr;
    Surface pixels;
    int x = 0, y = 0;
    if (!decoded || !smart::render(*decoded, *placement, *state.encoding, state.compositeLevels, &pixels, &x, &y)) return false;
    layer.pixels = std::move(pixels);
    layer.x = x;
    layer.y = y;
    layer.effectShape.reset();
    return true;
}

// A surface at (x, y) grown to hold rect, new area in colour. Returns false when it already did.
inline bool extendSurface(Surface &pixels, int &x, int &y, const Rect &rect, const Colour &colour) {
    const Rect have{x, y, pixels.width(), pixels.height()};
    const Rect want = have.empty() ? rect : have.united(rect);
    if (want == have) return false;
    Surface grown(want.w, want.h);
    if (colour != Colour{0, 0, 0, 0}) grown.fill({0, 0, want.w, want.h}, colour);
    if (!have.empty()) {
        std::vector<float> row(std::size_t(have.w) * 4);
        for (int line = 0; line < have.h; ++line) {
            pixels.read({0, line, have.w, 1}, row.data());
            grown.write({have.x - want.x, have.y - want.y + line, have.w, 1}, row.data());
        }
    }
    pixels = std::move(grown);
    x = want.x;
    y = want.y;
    return true;
}

// Where an edit through the selection reaches: the selection's box, or the whole canvas.
inline Rect editArea(const DocumentState &state) {
    const Rect canvas{0, 0, state.width, state.height};
    return state.selection ? selectionBounds(state.selection).intersected(canvas) : canvas;
}

// Delete and the two methods of AI Fill must cover the same image pixels.
// Leave the selection itself intact for Copy, Cut, masks and colour fills.
inline const ObjectClear *objectMargin(const DocumentState &state) {
    const auto *extra = state.objectClear.get();
    return state.selection && extra && extra->selection.lock() == state.selection ? extra : nullptr;
}

inline Rect removalBounds(const DocumentState &state, const ObjectClear *extra) {
    Rect area = editArea(state);
    if (extra) area = area.united(extra->bounds.intersected({0, 0, state.width, state.height}));
    return area;
}

inline Coverage removalCoverage(const DocumentState &state, Rect area, const ObjectClear *extra) {
    auto coverage = readSelection(state.selection, area);
    if (!extra) return coverage;
    const Rect r = extra->bounds.intersected(area);
    if (r.empty()) return coverage;
    for (int y = r.y; y < r.y + r.h; ++y) {
        const auto *src = extra->pixels.data() + std::size_t(y - extra->bounds.y) * extra->bounds.w + (r.x - extra->bounds.x);
        auto *dst = &coverage.ref(r.x, y);
        for (int x = 0; x < r.w; ++x) dst[x] = std::max(dst[x], src[x] / 255.f);
    }
    return coverage;
}

// The engine's colour (0..1 sRGB) as the document stores it.
inline Colour documentColour(const DocumentState &state, const double *srgb) {
    float c[4] = {srgbDecode(float(srgb[0])), srgbDecode(float(srgb[1])), srgbDecode(float(srgb[2])), 1.f};
    state.encoding->fromLinear(c, 1);
    return {c[0], c[1], c[2], 1.f};
}

inline double grey(const double *srgb) { return 0.299 * srgb[0] + 0.587 * srgb[1] + 0.114 * srgb[2]; }

bool filterMaskTargeted(const DocumentState &state, int id);
LayerMask filterMaskProxy(const DocumentState &state, int id);
bool putFilterMask(DocumentState &state, int id, const LayerMask &mask, std::string *why);

// Paints colour through the selection on every selected layer (or its mask, when the mask is the
// paint target). clear: Delete, which takes pixels away instead (layers with locked transparency
// take the background colour, as the reference editor’s Background does).
// Paints the selection (or shape, Fill and Stroke Path's coverage, when given) in the colour.
inline int paintSelection(const char *name, bool clear, const double *srgb, const Coverage *shape = nullptr,
                          bool useObjectMargin = false) {
    Document *d = doc();
    if (!d) return 1;
    const DocumentState &state = d->state();
    const bool clearPixels = useObjectMargin && clear && !shape && !state.quickMask && state.selection &&
        std::none_of(state.selected.begin(), state.selected.end(), [&](int id) {
            return oma_layer_mask_get_edit(id) || filterMaskTargeted(state, id);
        });
    const auto *extra = clearPixels ? objectMargin(state) : nullptr;
    const Rect canvas{0, 0, state.width, state.height};
    const Rect area = shape ? shape->rect.intersected(canvas) : removalBounds(state, extra);
    if (area.empty()) return 1;
    const Coverage coverage = shape ? *shape : state.selection ? removalCoverage(state, area, extra) : [&] {
        Coverage all(area);
        std::fill(all.values.begin(), all.values.end(), 1.f);
        return all;
    }();
    // In Quick Mask the mask is painted: white selects, black masks (the other way round when its
    // colour marks the selected areas).
    if (state.quickMask && !state.channels.empty()) {
        const SavedChannel &mask = *state.channels.front();
        const float level = float(grey(srgb));
        const float value = mask.kind == SavedChannel::SelectedAreas ? 1 - level : level;
        Coverage values = readSelection(mask.pixels, {0, 0, state.width, state.height});
        for (int y = area.y; y < area.y + area.h; ++y)
            for (int x = area.x; x < area.x + area.w; ++x) {
                float &v = values.ref(x, y);
                v += (value - v) * coverage.at(x, y);
            }
        DocumentState next = state;
        auto painted = std::make_shared<SavedChannel>(mask);
        painted->pixels = makeSelection(state.width, state.height, values);
        next.channels.front() = std::move(painted);
        d->commit(name, std::move(next));
        notify(false);
        return 0;
    }
    std::vector<int> targets;
    for (int id : state.selected) {
        const Layer *layer = findLayer(state, id);
        if (!layer) continue;
        const bool maskTarget = (std::count(engine().maskTargets.begin(), engine().maskTargets.end(), id) && pixelMask(*layer)) ||
                                filterMaskTargeted(state, id);
        // Groups and adjustments have no pixels of their own; their masks are painted.
        if (!maskTarget && (layer->isGroup || layer->isAdjustment)) continue;
        if (!maskTarget && (layer->locks & (kLockPixels | kLockAll))) {
            refuse("The layer is locked.");
            return 1;
        }
        if (!maskTarget && needsRasterize(*layer)) {
            refuse("Rasterize the layer before painting on it.");
            return 1;
        }
        targets.push_back(id);
    }
    if (targets.empty()) return 1;
    DocumentState next = state;
    if (clearPixels) {
        next.clearedSelection = state.selection;
        next.beforeClear = d->snapshot();
    } else {
        next.clearedSelection.reset();
        next.beforeClear.reset();
    }
    // Paints a mask's values through the selection's coverage.
    auto paintMask = [&](LayerMask &mask) {
        const float outside = mask.outside;
        extendSurface(mask.pixels, mask.x, mask.y, area, {outside, outside, outside, 1.f});
        const float value = float(grey(srgb));
        std::vector<float> rgba(std::size_t(area.w) * 4);
        for (int y = area.y; y < area.y + area.h; ++y) {
            const Rect line{area.x - mask.x, y - mask.y, area.w, 1};
            mask.pixels.read(line, rgba.data());
            for (int x = 0; x < area.w; ++x) {
                const float c = coverage.at(area.x + x, y);
                float &v = rgba[std::size_t(x) * 4];
                v = v + (value - v) * c;
            }
            mask.pixels.write(line, rgba.data());
        }
    };
    for (int id : targets) {
        if (filterMaskTargeted(next, id)) {
            // The Smart Filters' shared mask, painted as a layer mask is.
            LayerMask mask = filterMaskProxy(next, id);
            paintMask(mask);
            std::string why;
            if (!putFilterMask(next, id, mask, &why)) {
                if (!why.empty()) refuse(why);
                return 1;
            }
            continue;
        }
        const bool maskTarget = std::count(engine().maskTargets.begin(), engine().maskTargets.end(), id) != 0;
        editLayer(next, id, [&](Layer &layer) {
            // The pixel mask, which is the second slot when a vector mask's render holds the first.
            if (MaskPtr *slot = maskTarget ? editableMaskSlot(layer) : nullptr) {
                LayerMask mask = **slot;
                paintMask(mask);
                *slot = std::make_shared<LayerMask>(std::move(mask));
                return;
            }
            const bool keepAlpha = (layer.locks & kLockAlpha) != 0;
            const bool erase = clear && !keepAlpha;
            const Colour colour = documentColour(next, srgb);
            if (!erase) extendSurface(layer.pixels, layer.x, layer.y, area, {0, 0, 0, 0});
            std::vector<float> rgba(std::size_t(area.w) * 4);
            for (int y = area.y; y < area.y + area.h; ++y) {
                const Rect line{area.x - layer.x, y - layer.y, area.w, 1};
                layer.pixels.read(line, rgba.data());
                for (int x = 0; x < area.w; ++x) {
                    const float c = coverage.at(area.x + x, y);
                    if (c <= 0) continue;
                    float *p = &rgba[std::size_t(x) * 4];
                    if (erase) {
                        p[3] *= 1 - c;
                    } else if (keepAlpha) {
                        for (int k = 0; k < 3; ++k) p[k] += (colour[k] - p[k]) * c;
                    } else {
                        const float a = c + p[3] * (1 - c);
                        for (int k = 0; k < 3; ++k) p[k] = a > 0 ? (colour[k] * c + p[k] * p[3] * (1 - c)) / a : colour[k];
                        p[3] = a;
                    }
                }
                layer.pixels.write(line, rgba.data());
            }
        });
    }
    d->commit(name, std::move(next));
    notify();
    return 0;
}

}  // namespace

extern "C" {

int oma_sel_bounds(int *x, int *y, int *w, int *h);
#if BRIDGE_HERE
int oma_sel_bounds(int *x, int *y, int *w, int *h) {
    if (x) *x = 0;
    if (y) *y = 0;
    if (w) *w = 0;
    if (h) *h = 0;
    Document *d = doc();
    if (!d) return 0;
    const Rect box = selectionBounds(d->state().selection);
    if (box.empty()) return 0;
    if (x) *x = box.x;
    if (y) *y = box.y;
    if (w) *w = box.w;
    if (h) *h = box.h;
    return 1;
}
#endif
double oma_sel_value(int x, int y);
#if BRIDGE_HERE
double oma_sel_value(int x, int y) {
    Document *d = doc();
    if (!d || x < 0 || y < 0 || x >= d->state().width || y >= d->state().height) return -1.0;
    return selectionValue(d->state().selection, x, y);
}
#endif
const char *oma_sel_mask_format(void);
#if BRIDGE_HERE
const char *oma_sel_mask_format(void) { return doc() ? "Y float" : ""; }
#endif
int oma_sel_none(void);
#if BRIDGE_HERE
int oma_sel_none(void) {
    Document *d = doc();
    if (!d) return 1;
    if (d->state().selection) d->lastSelection = d->state().selection;
    return selectionStep("Deselect", nullptr);
}
#endif
int oma_sel_can_reselect(void);
#if BRIDGE_HERE
int oma_sel_can_reselect(void) {
    Document *d = doc();
    return d && d->lastSelection && d->lastSelection->width() == d->state().width &&
           d->lastSelection->height() == d->state().height;
}
#endif
int oma_sel_reselect(void);
#if BRIDGE_HERE
int oma_sel_reselect(void) {
    if (!oma_sel_can_reselect()) return 1;
    return selectionStep("Reselect", doc()->lastSelection);
}
#endif
int oma_sel_all(void);
#if BRIDGE_HERE
int oma_sel_all(void) {
    Document *d = doc();
    if (!d) return 1;
    return selectionStep("Select All", selectAll(d->state().width, d->state().height));
}
#endif
int oma_sel_invert(void);
#if BRIDGE_HERE
int oma_sel_invert(void) {
    Document *d = doc();
    if (!d) return 1;
    const DocumentState &s = d->state();
    return selectionStep("Inverse", invertSelection(s.selection, s.width, s.height));
}
#endif
int oma_sel_rect(int x, int y, int w, int h);
#if BRIDGE_HERE
int oma_sel_rect(int x, int y, int w, int h) {
    Document *d = doc();
    if (!d || w <= 0 || h <= 0) return 1;
    const DocumentState &s = d->state();
    return selectionStep("Rectangular Marquee", makeSelection(s.width, s.height, rectangleShape(x, y, w, h, s.width, s.height)));
}
#endif
int oma_sel_grow(int radius);
#if BRIDGE_HERE
int oma_sel_grow(int radius) {
    const SelectionPtr sel = modifiable();
    if (!sel || radius < 1) return 1;
    const DocumentState &s = doc()->state();
    return selectionStep("Expand", growSelection(sel, s.width, s.height, radius));
}
#endif
int oma_sel_shrink(int radius);
#if BRIDGE_HERE
int oma_sel_shrink(int radius) {
    const SelectionPtr sel = modifiable();
    if (!sel || radius < 1) return 1;
    const DocumentState &s = doc()->state();
    return selectionStep("Contract", shrinkSelection(sel, s.width, s.height, radius));
}
#endif
int oma_sel_border(int radius, int style);
#if BRIDGE_HERE
int oma_sel_border(int radius, int style) {
    const SelectionPtr sel = modifiable();
    if (!sel || radius < 1 || style < 0 || style > 2) return 1;
    const DocumentState &s = doc()->state();
    return selectionStep("Border", borderSelection(sel, s.width, s.height, radius, style));
}
#endif
int oma_sel_feather(double radius);
#if BRIDGE_HERE
int oma_sel_feather(double radius) {
    const SelectionPtr sel = modifiable();
    if (!sel || !(radius >= 0.01)) return 1;
    const DocumentState &s = doc()->state();
    return selectionStep("Feather", featherSelection(sel, s.width, s.height, radius));
}
#endif
int oma_sel_sharpen(void);
#if BRIDGE_HERE
int oma_sel_sharpen(void) {
    const SelectionPtr sel = modifiable();
    if (!sel) return 1;
    const DocumentState &s = doc()->state();
    return selectionStep("Sharpen Selection", sharpenSelection(sel, s.width, s.height));
}
#endif
int oma_sel_smooth(int radius);
#if BRIDGE_HERE
int oma_sel_smooth(int radius) {
    const SelectionPtr sel = modifiable();
    if (!sel || radius < 1 || radius > 100) return 1;
    Document *d = doc();
    const DocumentState &s = d->state();
    const uint64_t revision = d->revision();
    SelectionPtr out;
    {
        const unsigned progress = oma_core_progress_begin("Smooth Selection", 1);
        struct End { unsigned t; ~End() { oma_core_progress_end(t); } } end{progress};
        oma_core_progress_step(.3);
        if (oma_progress_cancelled()) return 2;
        if (!smoothSelection(sel, s.width, s.height, radius, &out, [] { return oma_progress_cancelled() != 0; })) return 2;
        oma_core_progress_step(.95);
        if (oma_progress_cancelled()) return 2;
    }
    if (doc() != d || d->revision() != revision) return 1;
    return selectionStep("Smooth", out);
}
#endif

}  // extern "C"

// ---- selecting by colour ----

namespace bridge {

inline OmaWandOptions g_wand = {32, 0, 1, 0, 1, 1, 0};

// sRGB's curve carried past 0 and 1, so brighter-than-white colours stay apart.
inline float perceptual(float v) {
    if (v < 0) return -perceptual(-v);
    return v <= 0.0031308f ? v * 12.92f : 1.055f * std::pow(v, 1.f / 2.4f) - 0.055f;
}

// The colours the Magic Wand and Grow/Similar look at, row by row over the canvas: the one
// selected layer, or with merged everything visible. In the document's own values, or with
// perceptual in sRGB-curved values. False (with a message) when there is nothing to look at.
inline bool colourSource(Document *d, bool merged, bool perceptualValues, RowSource *source) {
    const auto state = d->snapshot();
    const int width = state->width;
    std::function<void(int, float *)> rows;
    if (merged) {
        const Surface *composite = &d->composite();
        rows = [composite, width](int y, float *rgba) { composite->read({0, y, width, 1}, rgba); };
    } else {
        const Layer *layer = state->selected.size() == 1 ? findLayer(*state, state->selected.front()) : nullptr;
        if (!layer) {
            refuse("Select one layer, or turn on Sample All Layers.");
            return false;
        }
        if (layer->isAdjustment) {
            refuse("An adjustment layer has no colours of its own. Turn on Sample All Layers.");
            return false;
        }
        if (layer->isGroup) {
            auto canvas = std::make_shared<std::vector<float>>(std::size_t(width) * state->height * 4);
            renderChildren(*layer, {0, 0, width, state->height}, canvas->data());
            rows = [canvas, width](int y, float *rgba) {
                std::memcpy(rgba, canvas->data() + std::size_t(y) * width * 4, std::size_t(width) * 4 * sizeof(float));
            };
        } else {
            const int x = layer->x, y0 = layer->y;
            const Surface *pixels = &layer->pixels;
            rows = [state, pixels, x, y0, width](int y, float *rgba) { pixels->read({-x, y - y0, width, 1}, rgba); };
        }
    }
    if (perceptualValues && state->encoding->linearLight()) {
        const auto encoding = state->encoding;
        rows = [rows, encoding, width](int y, float *rgba) {
            rows(y, rgba);
            encoding->toLinear(rgba, std::size_t(width));
            for (int i = 0; i < width; ++i)
                for (int c = 0; c < 3; ++c) rgba[i * 4 + c] = perceptual(rgba[i * 4 + c]);
        };
    }
    *source = std::move(rows);
    return true;
}

}  // namespace

extern "C" {

void oma_wand_get_options(OmaWandOptions *options);
#if BRIDGE_HERE
void oma_wand_get_options(OmaWandOptions *options) {
    if (options) *options = g_wand;
}
#endif
int oma_wand_set_options(const OmaWandOptions *options);
#if BRIDGE_HERE
int oma_wand_set_options(const OmaWandOptions *options) {
    if (!options || !std::isfinite(options->tolerance) || !std::isfinite(options->feather)) return 1;
    g_wand.tolerance = std::clamp(options->tolerance, 0.0, 255.0);
    g_wand.feather = std::clamp(options->feather, 0.0, 100.0);
    g_wand.contiguous = options->contiguous != 0;
    g_wand.sample_merged = options->sample_merged != 0;
    g_wand.antialias = options->antialias != 0;
    g_wand.transparent = options->transparent != 0;
    g_wand.diagonal = options->diagonal != 0;
    return 0;
}
#endif

// The Magic Wand at an image pixel. operation: 0 replace, 1 add, 2 subtract, 3 intersect.
int oma_sel_color(int x, int y, int operation);
#if BRIDGE_HERE
int oma_sel_color(int x, int y, int operation) {
    Document *d = doc();
    if (!d || operation < 0 || operation > 3 || d->state().quickMask) return 1;
    const DocumentState &s = d->state();
    if (x < 0 || y < 0 || x >= s.width || y >= s.height) return 1;
    RowSource source;
    // The 0..255 slider measures encoded colour differences, as in Grow/Similar.
    // At zero, compare the original floats so conversion cannot merge close values.
    if (!colourSource(d, g_wand.sample_merged != 0, g_wand.tolerance > 0, &source)) return 1;
    WandSettings settings;
    settings.tolerance = g_wand.tolerance / 255.0;
    // Keep the inclusive boundary after an sRGB -> linear -> sRGB round trip.
    if (g_wand.tolerance > 0) settings.tolerance += 2 * FLT_EPSILON;
    settings.antialias = g_wand.antialias != 0;
    settings.transparent = g_wand.transparent != 0;
    settings.diagonal = g_wand.diagonal != 0;
    settings.contiguous = g_wand.contiguous != 0;
    Coverage region = wandRegion(source, s.width, s.height, x, y, settings);
    if (g_wand.feather > 0) featherCoverage(region, g_wand.feather);
    return selectionStep("Magic Wand", combine(s.selection, s.width, s.height, region, SelectOp(operation)));
}
#endif

// Select > Grow (contiguous) and Select > Similar.
int oma_sel_extend_color(int contiguous, double tolerance, int sampleMerged, int diagonal);
#if BRIDGE_HERE
int oma_sel_extend_color(int contiguous, double tolerance, int sampleMerged, int diagonal) {
    Document *d = doc();
    if (!d || !std::isfinite(tolerance) || tolerance < 0 || tolerance > 255 || d->state().quickMask) return 1;
    const SelectionPtr sel = d->state().selection;
    if (!sel) return 1;
    RowSource source;
    if (!colourSource(d, sampleMerged != 0, true, &source)) return 1;
    const uint64_t revision = d->revision();
    const int width = d->state().width, height = d->state().height;
    SelectionPtr out;
    {
        // Three stages, each a place to cancel: the seed colours, the matching, the output.
        const unsigned progress = oma_core_progress_begin(contiguous ? "Grow" : "Similar", 1);
        struct End { unsigned t; ~End() { oma_core_progress_end(t); } } end{progress};
        oma_core_progress_step(.25);
        if (oma_progress_cancelled()) return 2;
        const int result = extendByColour(sel, source, width, height, contiguous != 0, tolerance / 255.0, diagonal != 0, &out,
                                          [] { return oma_progress_cancelled() != 0; });
        if (result) return result;
        oma_core_progress_step(.6);
        if (oma_progress_cancelled()) return 2;
        oma_core_progress_step(.95);
        if (oma_progress_cancelled()) return 2;
    }
    if (doc() != d || d->revision() != revision) return 1;
    return selectionStep(contiguous ? "Grow" : "Similar", out);
}
#endif

}  // extern "C"

// ---- channels ----
// The Channels panel: the colour components, then the saved channels (the reference editor’s alpha channels
// and spot colours), each held like the selection.

namespace bridge {

// A channel's PSD colour record as sRGB 0..1, for drawing it.
inline void channelColour(const SavedChannel &c, double rgb[3]) {
    const double v[4] = {c.colour[0] / 65535.0, c.colour[1] / 65535.0, c.colour[2] / 65535.0, c.colour[3] / 65535.0};
    switch (c.colourSpace) {
    case 1: {   // HSB
        const double h = v[0] * 6, sat = v[1], b = v[2];
        const int i = int(h) % 6;
        const double f = h - std::floor(h), p = b * (1 - sat), q = b * (1 - sat * f), t = b * (1 - sat * (1 - f));
        const double table[6][3] = {{b, t, p}, {q, b, p}, {p, b, t}, {p, q, b}, {t, p, b}, {b, p, q}};
        for (int k = 0; k < 3; ++k) rgb[k] = table[i][k];
        return;
    }
    case 2:     // CMYK, 65535 meaning no ink
        for (int k = 0; k < 3; ++k) rgb[k] = v[k] * v[3];
        return;
    case 7: {   // Lab: L 0..10000, a and b signed hundredths
        const double L = c.colour[0] / 100.0, a = int16_t(c.colour[1]) / 100.0, b = int16_t(c.colour[2]) / 100.0;
        const double fy = (L + 16) / 116, fx = fy + a / 500, fz = fy - b / 200;
        auto finv = [](double t) { return t > 6.0 / 29 ? t * t * t : 3 * (6.0 / 29) * (6.0 / 29) * (t - 4.0 / 29); };
        const double X = 0.9642 * finv(fx), Y = finv(fy), Z = 0.8249 * finv(fz);   // D50
        const double lin[3] = {3.1339 * X - 1.6169 * Y - 0.4906 * Z, -0.9788 * X + 1.9161 * Y + 0.0335 * Z,
                               0.0719 * X - 0.2290 * Y + 1.4052 * Z};
        for (int k = 0; k < 3; ++k) rgb[k] = srgbEncode(float(std::clamp(lin[k], 0.0, 1.0)));
        return;
    }
    case 8:     // grey: 0..10000 of black
        rgb[0] = rgb[1] = rgb[2] = std::clamp(1 - c.colour[0] / 10000.0, 0.0, 1.0);
        return;
    default:
        for (int k = 0; k < 3; ++k) rgb[k] = v[k];
    }
}

inline void applyView(const Document &d, const Rect &rect, float *linear) {
    const DocumentState &s = d.state();
    const std::size_t count = std::size_t(std::max(rect.w, 0)) * std::max(rect.h, 0);
    if (const unsigned hidden = d.hiddenComponents & 7)
        for (std::size_t i = 0; i < count; ++i)
            for (int k = 0; k < 3; ++k)
                if (hidden & (1u << k)) linear[i * 4 + k] = 0;
    // Bottom first, so the panel's top channel lies over the rest.
    for (auto it = s.channels.rbegin(); it != s.channels.rend(); ++it) {
        const SavedChannel &c = **it;
        if (!c.visible) continue;
        double rgb[3];
        channelColour(c, rgb);
        float colour[3];
        for (int k = 0; k < 3; ++k) colour[k] = srgbDecode(float(rgb[k]));
        const float opacity = std::clamp(c.opacity, 0, 100) / 100.f;
        const Coverage values = readSelection(c.pixels, rect);
        for (int y = 0; y < rect.h; ++y)
            for (int x = 0; x < rect.w; ++x) {
                float *p = linear + (std::size_t(y) * rect.w + x) * 4;
                const float v = values.at(rect.x + x, rect.y + y);
                if (c.kind == SavedChannel::Spot) {
                    // Ink over the image: each channel takes the ink's share of light.
                    // PSD spot channels are white on paper, black
                    // at full coverage. Solidity affects this overlay only.
                    const float t = opacity * (1.f - v);
                    for (int k = 0; k < 3; ++k) p[k] *= 1 - t + t * colour[k];
                    continue;
                }
                const float t = opacity * (c.kind == SavedChannel::SelectedAreas ? v : 1 - v);
                if (t <= 0) continue;
                const float a = t + p[3] * (1 - t);
                for (int k = 0; k < 3; ++k) p[k] = (colour[k] * t + p[k] * p[3] * (1 - t)) / a;
                p[3] = a;
            }
    }
}

inline const SavedChannel *channelById(const Document *d, int id) {
    if (!d) return nullptr;
    for (const auto &c : d->state().channels)
        if (c->id == id) return c.get();
    return nullptr;
}

const char *const kComponentNames[] = {"Red", "Green", "Blue"};

}  // namespace

extern "C" {

int oma_component_count(void);
#if BRIDGE_HERE
int oma_component_count(void) { return doc() ? 3 : 0; }
#endif
int oma_component_type(int i);
#if BRIDGE_HERE
int oma_component_type(int i) { return doc() && i >= 0 && i < 3 ? i : -1; }
#endif
const char *oma_component_name(int i);
#if BRIDGE_HERE
const char *oma_component_name(int i) { return doc() && i >= 0 && i < 3 ? kComponentNames[i] : ""; }
#endif
int oma_component_get_visible(int i);
#if BRIDGE_HERE
int oma_component_get_visible(int i) {
    Document *d = doc();
    return d && i >= 0 && i < 3 && !(d->hiddenComponents & (1u << i));
}
#endif
int oma_component_set_visible(int i, int on);
#if BRIDGE_HERE
int oma_component_set_visible(int i, int on) {
    Document *d = doc();
    if (!d || i < 0 || i > 2) return 1;
    const unsigned before = d->hiddenComponents;
    d->hiddenComponents = on ? before & ~(1u << i) : before | (1u << i);
    if (d->hiddenComponents != before) notifyWhole();
    return 0;
}
#endif
int oma_component_get_active(int i);
#if BRIDGE_HERE
int oma_component_get_active(int i) {
    Document *d = doc();
    return d && i >= 0 && i < 3 && !(d->inactiveComponents & (1u << i));
}
#endif
int oma_component_set_active(int i, int on);
#if BRIDGE_HERE
int oma_component_set_active(int i, int on) {
    Document *d = doc();
    if (!d || i < 0 || i > 2) return 1;
    d->inactiveComponents = on ? d->inactiveComponents & ~(1u << i) : d->inactiveComponents | (1u << i);
    return 0;
}
#endif

int oma_channel_count(void);
#if BRIDGE_HERE
int oma_channel_count(void) {
    Document *d = doc();
    return d ? int(d->state().channels.size()) : 0;
}
#endif
int oma_channel_at(int i);
#if BRIDGE_HERE
int oma_channel_at(int i) {
    Document *d = doc();
    return d && i >= 0 && i < int(d->state().channels.size()) ? d->state().channels[std::size_t(i)]->id : -1;
}
#endif
const char *oma_channel_name(int id);
#if BRIDGE_HERE
const char *oma_channel_name(int id) {
    const SavedChannel *c = channelById(doc(), id);
    return c ? c->name.c_str() : "";
}
#endif
int oma_channel_get_visible(int id);
#if BRIDGE_HERE
int oma_channel_get_visible(int id) {
    const SavedChannel *c = channelById(doc(), id);
    return c && c->visible;
}
#endif
int oma_channel_color(int id, double *r, double *g, double *b, double *a);
#if BRIDGE_HERE
int oma_channel_color(int id, double *r, double *g, double *b, double *a) {
    const SavedChannel *c = channelById(doc(), id);
    if (!c) return 1;
    double rgb[3];
    channelColour(*c, rgb);
    if (r) *r = rgb[0];
    if (g) *g = rgb[1];
    if (b) *b = rgb[2];
    if (a) *a = std::clamp(c->opacity, 0, 100) / 100.0;
    return 0;
}
#endif
int oma_channel_set_visible(int id, int on);
#if BRIDGE_HERE
int oma_channel_set_visible(int id, int on) {
    Document *d = doc();
    const SavedChannel *c = channelById(d, id);
    if (!c) return 1;
    if (c->visible == (on != 0)) return 0;
    DocumentState next = d->state();
    for (auto &entry : next.channels)
        if (entry->id == id) {
            auto changed = std::make_shared<SavedChannel>(*entry);
            changed->visible = on != 0;
            entry = std::move(changed);
        }
    d->commit(on ? "Show Channel" : "Hide Channel", std::move(next));
    notify(false);
    return 0;
}
#endif
int oma_channel_to_selection_op(int id, int op);
#if BRIDGE_HERE
int oma_channel_to_selection_op(int id, int op) {
    Document *d = doc();
    const SavedChannel *c = channelById(d, id);
    if (!c || op < 0 || op > 3) return 1;
    const DocumentState &s = d->state();
    return selectionStep("Load Selection",
                         combine(s.selection, s.width, s.height, readSelection(c->pixels, {0, 0, s.width, s.height}), SelectOp(op)));
}
#endif
int oma_channel_to_selection(int id);
#if BRIDGE_HERE
int oma_channel_to_selection(int id) { return oma_channel_to_selection_op(id, 0); }
#endif
// Select > Save Selection: a new channel at the bottom of the panel, hidden, as PSD makes it.
int oma_channel_save_selection(void);
#if BRIDGE_HERE
int oma_channel_save_selection(void) {
    Document *d = doc();
    if (!d || !d->state().selection) return -1;
    DocumentState next = d->state();
    auto channel = std::make_shared<SavedChannel>();
    channel->id = engine().nextItemId++;
    channel->pixels = next.selection;
    for (int n = 1;; ++n) {
        const std::string name = "Alpha " + std::to_string(n);
        if (std::none_of(next.channels.begin(), next.channels.end(), [&](const SavedChannelPtr &c) { return c->name == name; })) {
            channel->name = name;
            break;
        }
    }
    const int id = channel->id;
    next.channels.push_back(std::move(channel));
    d->commit("Save Selection", std::move(next));
    notify();
    return id;
}
#endif
int oma_channel_remove(int id);
#if BRIDGE_HERE
int oma_channel_remove(int id) {
    Document *d = doc();
    if (!channelById(d, id) || (d->state().quickMask && d->state().channels.front()->id == id)) return 1;
    DocumentState next = d->state();
    next.channels.erase(std::remove_if(next.channels.begin(), next.channels.end(), [&](const SavedChannelPtr &c) { return c->id == id; }),
                        next.channels.end());
    d->commit("Delete Channel", std::move(next));
    notify();
    return 0;
}
#endif

// Quick Mask: the selection becomes a shown "Qmask" channel at the top of the list, and leaving
// makes that channel the selection again. Each switch is one undo step, so undo moves in and out.
int oma_quick_mask_get(void);
#if BRIDGE_HERE
int oma_quick_mask_get(void) {
    Document *d = doc();
    return d && d->state().quickMask;
}
#endif
int oma_quick_mask_set(int on);
#if BRIDGE_HERE
int oma_quick_mask_set(int on) {
    Document *d = doc();
    if (!d || d->state().quickMask == (on != 0) || d->inAction()) return 1;
    DocumentState next = d->state();
    if (on) {
        auto mask = std::make_shared<SavedChannel>();
        mask->id = engine().nextItemId++;
        mask->name = "Qmask";
        mask->pixels = next.selection;
        mask->visible = true;
        mask->kind = d->quickMaskInverted ? SavedChannel::SelectedAreas : SavedChannel::MaskedAreas;
        for (int k = 0; k < 3; ++k) mask->colour[k] = uint16_t(std::lround(std::clamp(d->quickMaskColour[k], 0.0, 1.0) * 65535));
        mask->opacity = int(std::lround(std::clamp(d->quickMaskColour[3], 0.0, 1.0) * 100));
        next.channels.insert(next.channels.begin(), std::move(mask));
        next.selection = nullptr;
    } else {
        const bool held = !next.channels.empty() && next.channels.front()->name == "Qmask";
        next.selection = held && next.channels.front()->pixels ? makeSelection(next.width, next.height,
            readSelection(next.channels.front()->pixels, {0, 0, next.width, next.height})) : nullptr;
        if (held) next.channels.erase(next.channels.begin());
    }
    next.quickMask = on != 0;
    d->commit("Quick Mask", std::move(next));
    notify();
    return 0;
}
#endif
int oma_quick_mask_get_color(double *r, double *g, double *b, double *a);
#if BRIDGE_HERE
int oma_quick_mask_get_color(double *r, double *g, double *b, double *a) {
    Document *d = doc();
    if (!d) return 1;
    if (r) *r = d->quickMaskColour[0];
    if (g) *g = d->quickMaskColour[1];
    if (b) *b = d->quickMaskColour[2];
    if (a) *a = d->quickMaskColour[3];
    return 0;
}
#endif
// Quick Mask Options changed while it is on restyle the mask in one undo step.
inline int restyleQuickMask(Document *d) {
    if (!d->state().quickMask) return 0;
    DocumentState next = d->state();
    auto mask = std::make_shared<SavedChannel>(*next.channels.front());
    for (int k = 0; k < 3; ++k) mask->colour[k] = uint16_t(std::lround(d->quickMaskColour[k] * 65535));
    mask->opacity = int(std::lround(d->quickMaskColour[3] * 100));
    mask->kind = d->quickMaskInverted ? SavedChannel::SelectedAreas : SavedChannel::MaskedAreas;
    next.channels.front() = std::move(mask);
    d->commit("Quick Mask Options", std::move(next));
    notifyWhole();
    return 0;
}
int oma_quick_mask_set_color(double r, double g, double b, double a);
#if BRIDGE_HERE
int oma_quick_mask_set_color(double r, double g, double b, double a) {
    Document *d = doc();
    for (double v : {r, g, b, a})
        if (!std::isfinite(v) || v < 0 || v > 1) return 1;
    if (!d) return 1;
    d->quickMaskColour[0] = r;
    d->quickMaskColour[1] = g;
    d->quickMaskColour[2] = b;
    d->quickMaskColour[3] = a;
    return restyleQuickMask(d);
}
#endif
int oma_quick_mask_get_inverted(void);
#if BRIDGE_HERE
int oma_quick_mask_get_inverted(void) {
    Document *d = doc();
    return d && d->quickMaskInverted;
}
#endif
int oma_quick_mask_set_inverted(int on);
#if BRIDGE_HERE
int oma_quick_mask_set_inverted(int on) {
    Document *d = doc();
    if (!d) return 1;
    if (d->quickMaskInverted == (on != 0)) return 0;
    d->quickMaskInverted = on != 0;
    return restyleQuickMask(d);
}
#endif

}  // extern "C"

// ---- the clipboard ----
// The engine's own: linear RGBA, with where it came from in the image it was copied out of. The
// interface mirrors it to the system clipboard and brings other applications' images in.

namespace bridge {

// bridge_smart.inc's: a placement's source, and a source table with one more.
std::shared_ptr<const SmartSource> sourceOf(const DocumentState &state, const SmartPlacement &placement);
std::shared_ptr<SmartSources> withSource(const DocumentState &state, std::shared_ptr<const SmartSource> source, const std::string &replacing);

struct Clip {
    Surface pixels;              // linear RGBA, unassociated
    int x = 0, y = 0;            // where its top left was in the image
    bool placed = false;         // false for an image from elsewhere: it has no place
    // A whole Smart Object copied with nothing selected: Paste gives the Smart Object again, with
    // its source; the pixels are what the system clipboard gets.
    LayerPtr layer;
    std::shared_ptr<const SmartSource> source;
    std::shared_ptr<const ColourEncoding> encoding;   // what the copied layer's pixels are drawn in
};
inline std::shared_ptr<const Clip> g_clip;

// The selection's coverage over rect, or full coverage when nothing is selected.
inline Coverage editCoverage(const DocumentState &state, const Rect &rect) {
    if (state.selection) return readSelection(state.selection, rect);
    Coverage all(rect);
    std::fill(all.values.begin(), all.values.end(), 1.f);
    return all;
}

// What Copy takes: the selected area of the selected layer (its own pixels, as PSD copies
// them), of several layers together, or of the composite with merged. Null with a message when
// there is nothing there.
inline std::shared_ptr<Clip> copyArea(Document *d, bool merged) {
    const DocumentState &state = d->state();
    const Layer *whole = nullptr;
    Rect area = editArea(state);
    std::vector<float> rgba;
    if (merged) {
        if (area.empty()) return nullptr;
        rgba.resize(std::size_t(area.w) * area.h * 4);
        d->composite().read(area, rgba.data());
    } else {
        const std::vector<int> roots = selectedRoots(state);
        if (roots.empty()) {
            refuse("Select a layer to copy from.");
            return nullptr;
        }
        const Layer *only = roots.size() == 1 ? findLayer(state, roots.front()) : nullptr;
        if (only && only->smart && !state.selection) whole = only;
        if (only && only->isAdjustment) {
            refuse("An adjustment layer has no pixels to copy.");
            return nullptr;
        }
        if (only && !only->isGroup) {
            area = area.intersected({only->x, only->y, only->pixels.width(), only->pixels.height()});
            if (area.empty()) {
                refuse("The selected area is empty.");
                return nullptr;
            }
            rgba.resize(std::size_t(area.w) * area.h * 4);
            only->pixels.read({area.x - only->x, area.y - only->y, area.w, area.h}, rgba.data());
        } else {
            if (area.empty()) return nullptr;
            Layer holder;
            holder.isGroup = true;
            for (int id : roots)
                if (const Layer *layer = findLayer(state, id)) {
                    auto alone = std::make_shared<Layer>(*layer);
                    alone->visible = true;
                    holder.children.push_back(alone);
                }
            rgba.resize(std::size_t(area.w) * area.h * 4);
            renderChildren(holder, area, rgba.data());
        }
    }
    const Coverage coverage = editCoverage(state, area);
    bool any = false;
    for (int y = 0; y < area.h; ++y)
        for (int x = 0; x < area.w; ++x) {
            float &alpha = rgba[(std::size_t(y) * area.w + x) * 4 + 3];
            alpha *= coverage.at(area.x + x, area.y + y);
            any = any || alpha > 0;
        }
    if (!any) {
        refuse("The selected area is empty.");
        return nullptr;
    }
    state.encoding->toLinear(rgba.data(), rgba.size() / 4);
    auto clip = std::make_shared<Clip>();
    clip->pixels = Surface(area.w, area.h);
    clip->pixels.write({0, 0, area.w, area.h}, rgba.data());
    clip->x = area.x;
    clip->y = area.y;
    clip->placed = true;
    if (whole && (clip->source = sourceOf(state, *whole->smart))) {
        clip->layer = std::make_shared<Layer>(*whole);
        clip->encoding = state.encoding;
    }
    return clip;
}

// Paste: a new layer above the selected one, holding the clipboard. In place, where it was
// copied from; otherwise over the selection, or where it was copied from when that lies on the
// canvas, else in the middle.
inline int pasteClip(bool inPlace) {
    Document *d = doc();
    const std::shared_ptr<const Clip> clip = g_clip;
    if (!d || !clip) return 1;
    DocumentState next = d->state();
    const int w = clip->pixels.width(), h = clip->pixels.height();
    int x = (next.width - w) / 2, y = (next.height - h) / 2;
    const bool onCanvas = clip->placed && Rect{clip->x, clip->y, w, h}.intersected({0, 0, next.width, next.height}) == Rect{clip->x, clip->y, w, h};
    if (inPlace && clip->placed) {
        x = clip->x;
        y = clip->y;
    } else if (!inPlace && next.selection) {
        const Rect box = selectionBounds(next.selection);
        x = box.x + (box.w - w) / 2;
        y = box.y + (box.h - h) / 2;
    } else if (onCanvas) {
        x = clip->x;
        y = clip->y;
    }
    if (clip->layer && clip->source) {   // a Smart Object comes back as one, with its source
        auto layer = std::make_shared<Layer>(*clip->layer);
        layer->id = engine().nextItemId++;
        translateLayer(*layer, x - clip->x, y - clip->y);
        next.smartSources = withSource(next, clip->source, clip->source->id);
        int parent = -1, index = 0;
        const std::vector<int> roots = selectedRoots(next);
        if (!roots.empty() && ownerList(next, roots.front(), &index)) parent = parentOf(next, roots.front());
        const int id = layer->id;
        insertLayer(next, layer, parent, index);
        next.selected = {id};
        // Its pixels were drawn in the document it was copied from: another encoding draws it again
        // from the source (one that cannot be drawn here keeps the copied picture).
        const ColourEncoding *from = clip->encoding.get(), *to = next.encoding.get();
        const bool same = from == to || (from && to && !from->isDuotone() && !to->isDuotone() && from->isLinear() == to->isLinear() &&
                                         from->isSrgb() == to->isSrgb() && from->profile() == to->profile());
        if (!same) redrawPlacements(next, *clip->source, nullptr);
        d->commit("Paste", std::move(next));
        notify();
        return 0;
    }
    std::vector<float> rgba(std::size_t(w) * h * 4);
    clip->pixels.read({0, 0, w, h}, rgba.data());
    next.encoding->fromLinear(rgba.data(), rgba.size() / 4);
    auto layer = std::make_shared<Layer>();
    layer->id = engine().nextItemId++;
    int highest = 0;
    forEachLayer(next, [&](const Layer &l) {
        if (l.name.rfind("Layer ", 0) == 0) highest = std::max(highest, std::atoi(l.name.c_str() + 6));
    });
    layer->name = "Layer " + std::to_string(highest + 1);
    layer->x = x;
    layer->y = y;
    layer->pixels = Surface(w, h);
    layer->pixels.write({0, 0, w, h}, rgba.data());
    int parent = -1, index = 0;
    const std::vector<int> roots = selectedRoots(next);
    if (!roots.empty() && ownerList(next, roots.front(), &index)) parent = parentOf(next, roots.front());
    const int id = layer->id;
    insertLayer(next, layer, parent, index);
    next.selected = {id};
    d->commit("Paste", std::move(next));
    notify();
    return 0;
}

}  // namespace

// The disk cache may be cleared only while nothing can be using it: no image open and no copied
// Smart Object. The interface deletes on this thread between the two.
extern "C" int oma_cache_cleanup_begin(void);
#if BRIDGE_HERE
extern "C" int oma_cache_cleanup_begin(void) {
    if (!engine().documents.empty() || (g_clip && g_clip->layer)) return 0;   // a copied Smart Object keeps its source
    if (g_cacheLease < 0) return 1;
    if (flock(g_cacheLease, LOCK_EX | LOCK_NB) == 0) return 1;
    flock(g_cacheLease, LOCK_SH);   // a refused upgrade may have let the shared lock go
    return 0;
}
#endif
extern "C" void oma_cache_cleanup_end(void);
#if BRIDGE_HERE
extern "C" void oma_cache_cleanup_end(void) {
    if (g_cacheLease >= 0) flock(g_cacheLease, LOCK_SH);
}
#endif

extern "C" {

int oma_edit_copy(void);
#if BRIDGE_HERE
int oma_edit_copy(void) {
    Document *d = doc();
    if (!d) return 1;
    auto clip = copyArea(d, false);
    if (!clip) return 1;
    g_clip = std::move(clip);
    return 0;
}
#endif
int oma_edit_copy_merged(void);
#if BRIDGE_HERE
int oma_edit_copy_merged(void) {
    Document *d = doc();
    if (!d) return 1;
    auto clip = copyArea(d, true);
    if (!clip) return 1;
    g_clip = std::move(clip);
    return 0;
}
#endif
// Copy, then Delete through the same area: the clearing is the one undo step.
int oma_edit_cut(void);
#if BRIDGE_HERE
int oma_edit_cut(void) {
    Document *d = doc();
    if (!d) return 1;
    auto clip = copyArea(d, false);
    if (!clip || paintSelection("Cut", true, engine().background)) return 1;
    g_clip = std::move(clip);
    return 0;
}
#endif
// the reference editor’s Ctrl+J. With nothing selected, Duplicate Layers. With a selection, each selected
// layer's selected area becomes a new layer above it at the same place, keeping its opacity, blend
// and fill; via cut also clears it from the original. One undo step; the clipboard is untouched.
int oma_layer_via_selection(int cut);
#if BRIDGE_HERE
int oma_layer_via_selection(int cut) {
    Document *d = doc();
    if (!d) return 1;
    const DocumentState &state = d->state();
    const std::vector<int> roots = selectedRoots(state);
    if (roots.empty()) return 1;
    if (!state.selection) {
        if (cut) {
            refuse("Make a pixel selection before using Layer via Cut.");
            return 1;
        }
        DocumentState next = state;
        std::vector<int> copies;
        for (int id : roots) {
            const Layer *layer = findLayer(next, id);
            int index = 0;
            ownerList(next, id, &index);
            LayerPtr copy = cloneTree(*layer, layer->name + " copy");
            copies.push_back(copy->id);
            insertLayer(next, copy, parentOf(next, id), index);
        }
        next.selected = copies;
        d->commit(roots.size() == 1 ? "Duplicate Layer" : "Duplicate Layers", std::move(next));
        notify();
        return 0;
    }
    if (cut)
        for (int id : roots) {
            const Layer *layer = findLayer(state, id);
            if (layer->isGroup || layer->isAdjustment || (layer->locks & (kLockPixels | kLockAll))) {
                refuse("Layer via Cut needs unlocked pixel layers.");
                return 1;
            }
        }
    const Rect area = editArea(state);
    const Coverage coverage = readSelection(state.selection, area);
    DocumentState next = state;
    std::vector<int> made;
    for (int id : roots) {
        const Layer *layer = findLayer(state, id);
        if (layer->isAdjustment) continue;
        Rect part = area;
        std::vector<float> rgba;
        if (layer->isGroup) {
            rgba.resize(std::size_t(part.w) * part.h * 4);
            renderChildren(*layer, part, rgba.data());
        } else {
            part = part.intersected({layer->x, layer->y, layer->pixels.width(), layer->pixels.height()});
            if (part.empty()) continue;
            rgba.resize(std::size_t(part.w) * part.h * 4);
            layer->pixels.read({part.x - layer->x, part.y - layer->y, part.w, part.h}, rgba.data());
        }
        for (int y = 0; y < part.h; ++y)
            for (int x = 0; x < part.w; ++x) rgba[(std::size_t(y) * part.w + x) * 4 + 3] *= coverage.at(part.x + x, part.y + y);
        auto piece = std::make_shared<Layer>();
        piece->id = engine().nextItemId++;
        int highest = 0;
        forEachLayer(next, [&](const Layer &l) {
            if (l.name.rfind("Layer ", 0) == 0) highest = std::max(highest, std::atoi(l.name.c_str() + 6));
        });
        piece->name = "Layer " + std::to_string(highest + 1);
        piece->x = part.x;
        piece->y = part.y;
        piece->opacity = layer->opacity;
        piece->fill = layer->fill;
        piece->blend = layer->isGroup ? Blend::Normal : layer->blend;
        piece->pixels = Surface(part.w, part.h);
        piece->pixels.write({0, 0, part.w, part.h}, rgba.data());
        // What is cut leaves a hole, or the background colour where transparency is locked.
        if (cut) {
            const Colour colour = documentColour(next, engine().background);
            editLayer(next, id, [&](Layer &original) {
                const bool keepAlpha = (original.locks & kLockAlpha) != 0;
                std::vector<float> row(std::size_t(part.w) * 4);
                for (int y = part.y; y < part.y + part.h; ++y) {
                    const Rect line{part.x - original.x, y - original.y, part.w, 1};
                    original.pixels.read(line, row.data());
                    for (int x = 0; x < part.w; ++x) {
                        const float c = coverage.at(part.x + x, y);
                        float *p = &row[std::size_t(x) * 4];
                        if (keepAlpha)
                            for (int k = 0; k < 3; ++k) p[k] += (colour[k] - p[k]) * c;
                        else
                            p[3] *= 1 - c;
                    }
                    original.pixels.write(line, row.data());
                }
            });
        }
        int index = 0;
        ownerList(next, id, &index);
        made.push_back(piece->id);
        insertLayer(next, piece, parentOf(next, id), index);
    }
    if (made.empty()) {
        refuse("The selected area is empty.");
        return 1;
    }
    next.selected = made;
    d->commit(cut ? "Layer via Cut" : "Layer via Copy", std::move(next));
    notify();
    return 0;
}
#endif
int oma_edit_can_paste(void);
#if BRIDGE_HERE
int oma_edit_can_paste(void) { return g_clip != nullptr; }
#endif
int oma_edit_paste(void);
#if BRIDGE_HERE
int oma_edit_paste(void) { return pasteClip(false); }
#endif
int oma_edit_paste_in_place(void);
#if BRIDGE_HERE
int oma_edit_paste_in_place(void) { return pasteClip(true); }
#endif

// The system clipboard's side: sRGB-curved bytes, or linear floats, unassociated RGBA.
float *oma_clip_export_linear(int *w, int *h);
#if BRIDGE_HERE
float *oma_clip_export_linear(int *w, int *h) {
    const std::shared_ptr<const Clip> clip = g_clip;
    if (!clip) return nullptr;
    const int cw = clip->pixels.width(), ch = clip->pixels.height();
    auto *out = static_cast<float *>(std::malloc(std::size_t(cw) * ch * 4 * sizeof(float)));
    if (!out) return nullptr;
    clip->pixels.read({0, 0, cw, ch}, out);
    if (w) *w = cw;
    if (h) *h = ch;
    return out;
}
#endif
unsigned char *oma_clip_export(int *w, int *h);
#if BRIDGE_HERE
unsigned char *oma_clip_export(int *w, int *h) {
    int cw = 0, ch = 0;
    float *linear = oma_clip_export_linear(&cw, &ch);
    if (!linear) return nullptr;
    const std::size_t count = std::size_t(cw) * ch;
    auto *out = static_cast<unsigned char *>(std::malloc(count * 4));
    if (out)
        for (std::size_t i = 0; i < count; ++i) {
            for (int c = 0; c < 3; ++c) out[i * 4 + c] = (unsigned char)std::lround(srgbEncode(linear[i * 4 + c]) * 255.f);
            out[i * 4 + 3] = (unsigned char)std::lround(std::clamp(linear[i * 4 + 3], 0.f, 1.f) * 255.f);
        }
    std::free(linear);
    if (out && w) *w = cw;
    if (out && h) *h = ch;
    return out;
}
#endif
int oma_clip_import_linear(const float *rgba, int w, int h);
#if BRIDGE_HERE
int oma_clip_import_linear(const float *rgba, int w, int h) {
    if (!rgba || w < 1 || h < 1 || w > 100000 || h > 100000 || uint64_t(w) * h > 268435456) return 1;
    auto clip = std::make_shared<Clip>();
    clip->pixels = Surface(w, h);
    clip->pixels.write({0, 0, w, h}, rgba);
    g_clip = std::move(clip);
    return 0;
}
#endif
int oma_clip_import(const unsigned char *rgba, int w, int h);
#if BRIDGE_HERE
int oma_clip_import(const unsigned char *rgba, int w, int h) {
    if (!rgba || w < 1 || h < 1 || w > 100000 || h > 100000 || uint64_t(w) * h > 268435456) return 1;
    std::vector<float> linear(std::size_t(w) * h * 4);
    for (std::size_t i = 0; i < std::size_t(w) * h; ++i) {
        for (int c = 0; c < 3; ++c) linear[i * 4 + c] = srgbDecode(rgba[i * 4 + c] / 255.f);
        linear[i * 4 + 3] = rgba[i * 4 + 3] / 255.f;
    }
    return oma_clip_import_linear(linear.data(), w, h);
}
#endif

int oma_edit_fill(int fillType);
#if BRIDGE_HERE
int oma_edit_fill(int fillType) {
    if (fillType == 2) {
        refuse("Pattern fills arrive with the pattern library.");
        return 1;
    }
    if (fillType != 0 && fillType != 1) return 1;
    return paintSelection("Fill", false, fillType ? engine().background : engine().foreground);
}
#endif
int oma_edit_clear(void);
#if BRIDGE_HERE
int oma_edit_clear(void) { return paintSelection("Clear", true, engine().background, nullptr, true); }
#endif

// ---- canvas ----

void oma_gpu_set_blur_hook(OmaGpuBlurHook, void *);
#if BRIDGE_HERE
void oma_gpu_set_blur_hook(OmaGpuBlurHook hook, void *user) {
    engine().blurHook = hook;
    engine().blurUser = user;
    engine().blurCosts = {};
}
#endif
void oma_gpu_set_blur_plan_hook(OmaGpuBlurPlanHook, void *);
#if BRIDGE_HERE
void oma_gpu_set_blur_plan_hook(OmaGpuBlurPlanHook hook, void *user) {
    engine().blurPlanHook = hook;
    engine().blurPlanUser = user;
    engine().adaptiveBlurPlan = false;
    engine().blurCosts = {};
}
#endif
void oma_gpu_set_blur_admission_hook(OmaGpuBlurPlanHook, void *);
#if BRIDGE_HERE
void oma_gpu_set_blur_admission_hook(OmaGpuBlurPlanHook hook, void *user) {
    oma_gpu_set_blur_plan_hook(hook, user);
    engine().adaptiveBlurPlan = hook != nullptr;
}
#endif
int oma_gpu_blur_enable(int on);
#if BRIDGE_HERE
int oma_gpu_blur_enable(int on) {
    const int previous = engine().blurEnabled;
    engine().blurEnabled = on;
    return previous;
}
#endif
int oma_gpu_blur_enabled(void);
#if BRIDGE_HERE
int oma_gpu_blur_enabled(void) { return engine().blurEnabled && engine().blurHook; }
#endif
void oma_gpu_blur_last_band(int *width, int *height, int *accepted);
#if BRIDGE_HERE
void oma_gpu_blur_last_band(int *width, int *height, int *accepted) {
    if (width) *width = engine().blurWidth;
    if (height) *height = engine().blurHeight;
    if (accepted) *accepted = engine().blurAccepted;
}
#endif
void oma_pointer_axes_set(double direction, double velocity, double xtilt, double ytilt);
#if BRIDGE_HERE
void oma_pointer_axes_set(double direction, double velocity, double xtilt, double ytilt) {
    double *a = engine().axes;
    a[0] = direction; a[1] = velocity; a[2] = xtilt; a[3] = ytilt;
}
#endif
void oma_pointer_axes_get(double *direction, double *velocity, double *xtilt, double *ytilt);
#if BRIDGE_HERE
void oma_pointer_axes_get(double *direction, double *velocity, double *xtilt, double *ytilt) {
    const double *a = engine().axes;
    if (direction) *direction = a[0];
    if (velocity) *velocity = a[1];
    if (xtilt) *xtilt = a[2];
    if (ytilt) *ytilt = a[3];
}
#endif
void oma_pointer_pressure_gamma_set(double gamma);
#if BRIDGE_HERE
void oma_pointer_pressure_gamma_set(double gamma) { engine().pressureGamma = gamma; }
#endif
double oma_pointer_pressure_gamma_get(void);
#if BRIDGE_HERE
double oma_pointer_pressure_gamma_get(void) { return engine().pressureGamma; }
#endif
double oma_pointer_pressure_shape(double pressure);
#if BRIDGE_HERE
double oma_pointer_pressure_shape(double pressure) {
    return std::pow(std::clamp(pressure, 0.0, 1.0), engine().pressureGamma);
}
#endif
int oma_workspace_ready(void);
#if BRIDGE_HERE
int oma_workspace_ready(void) { return doc() != nullptr; }
#endif
int oma_workspace_layer_locked(int id, int position);
#if BRIDGE_HERE
int oma_workspace_layer_locked(int id, int position) {
    const Layer *l = layerById(id);
    if (!l) return 1;
    return (inheritedLocks(doc()->state(), id) & (position ? kLockPosition : kLockPixels)) != 0;
}
#endif
unsigned long long oma_doc_device_document(void);
#if BRIDGE_HERE
unsigned long long oma_doc_device_document(void) {
    Document *d = doc();
    if (!d || d->hiddenComponents || !d->state().encoding->isLinear()) return 0;
    for (const auto &channel : d->state().channels) if (channel->visible) return 0;
    return d->deviceId();
}
#endif
int oma_doc_device_sync(void);
#if BRIDGE_HERE
int oma_doc_device_sync(void) { return oma_doc_device_document() && doc()->syncDevice(); }
#endif

}  // extern "C"

// ---- layer styles ----
// A layer's style is the reference editor’s effects descriptor (Layer::effects); the dialog edits a working
// copy, and every change redraws the layer's effects inside one "Layer Style" action.

namespace bridge {

namespace se = oma::core::styleedit;
namespace psd = oma::psd;

// The document redraws a style whose layer changed under it.
inline StylePtr redrawStyle(const DocumentState &state, const Layer &layer) {
    return layer.effects ? renderLayerEffects(state, layer, *layer.effects) : nullptr;
}
const bool kStyleRedrawSet = (setStyleRedraw(&redrawStyle), true);

struct StyleSession {
    se::Instance selected;
    int instance(int kind) const { return selected.kind == kind ? selected.index : 0; }
    Document *document = nullptr;
    int layer = -1;
    std::shared_ptr<psd::Descriptor> style;
    // As the session found them: the style and the document's light.
    std::shared_ptr<const psd::Descriptor> start;
    double startGlobal = 120;
    double altitude = NAN;   // a shared altitude an edit has just set, for sessionEdit to keep
    // A fill session (oma_fill_begin): the fill's kind (1 solid, 2 gradient, 3 pattern), its
    // record as the session found it, and the record's version word. style is then the fill as
    // the matching overlay.
    int fill = 0;
    std::shared_ptr<const psd::Descriptor> fillRecord;
    std::vector<uint8_t> fillVersion;
};
inline StyleSession &styleSession() {
    static StyleSession s;
    return s;
}
struct StyleClipboard {
    bool full = false;
    std::shared_ptr<const std::vector<uint8_t>> effects;
    std::vector<uint8_t> blendRanges;
};
inline StyleClipboard &styleClipboard() {
    static StyleClipboard c;
    return c;
}

inline bool sessionLive() {
    StyleSession &s = styleSession();
    return s.layer >= 0 && s.document && s.document == doc() && layerById(s.layer);
}

inline bool styleable(const Layer *l) { return l && !l->isAdjustment; }

// Puts the descriptor (null: no style) on the layer and draws it. True when the layer exists.
inline bool putEffects(DocumentState &state, int id, const psd::Descriptor *style) {
    return editLayer(state, id, [&](Layer &l) {
        if (!style || se::instances(*style).empty()) {
            l.effects = nullptr;
            l.style = nullptr;
            return;
        }
        psd::Descriptor stored = *style;
        se::syncGlobalLight(stored, state.globalAngle, state.globalAltitude);
        l.effects = std::make_shared<const std::vector<uint8_t>>(se::write(stored));
        l.style = renderLayerEffects(state, l, *l.effects);
    });
}

// A value of one effect of a layer's style (an effect row of the Layers panel), outside the dialog.
inline bool styleRowGet(int id, int kind, int instance, const char *prop, double *value) {
    const Layer *l = layerById(id);
    if (!l || !l->effects) return false;
    auto style = se::read(l->effects.get());
    return style && se::get(*style, kind, prop, doc()->state().globalAngle, value, instance);
}
// The same value changed: one step named step.
inline int styleRowSet(int id, int kind, int instance, const char *prop, double value, const char *step) {
    Document *d = doc();
    const Layer *l = layerById(id);
    if (!d || !l || !l->effects || !std::isfinite(value)) return 1;
    auto style = se::read(l->effects.get());
    double angle = d->state().globalAngle;
    if (!style || !se::set(*style, kind, prop, value, &angle, instance)) return 1;
    DocumentState next = d->state();
    if (!putEffects(next, id, style.get())) return 1;
    d->commit(step, std::move(next));
    notifyWhole();
    return 0;
}

// Redraws every style that follows the document's light, children before their groups.
inline void redrawGlobalLight(DocumentState &state, int skip) {
    std::vector<int> ids;
    const std::function<void(const std::vector<LayerPtr> &)> walk = [&](const std::vector<LayerPtr> &list) {
        for (const auto &l : list) {
            walk(l->children);
            if (l->effects && l->id != skip) ids.push_back(l->id);
        }
    };
    walk(state.layers);
    for (int id : ids)
        editLayer(state, id, [&](Layer &l) {
            auto style = se::read(l.effects.get());
            if (style && se::syncGlobalLight(*style, state.globalAngle, state.globalAltitude))
                l.effects = std::make_shared<const std::vector<uint8_t>>(se::write(*style));
            l.style = renderLayerEffects(state, l, *l.effects);
        });
}

// Applies the session's working style to the document, one change inside its action.
// The working style onto the layer; with the shared light moved, every other style on it redrawn.
bool applyFill(DocumentState &next);   // bridge_fills.inc
inline void defaultOverlayPattern(DocumentState &state, psd::Descriptor &style);
inline bool setPresetPattern(DocumentState &state, psd::Descriptor &style, int index);

inline int sessionApply(bool lightMoved) {
    StyleSession &s = styleSession();
    DocumentState next = s.document->state();
    if (s.fill) {
        // A fill session: the record changes and the layer is drawn again from it.
        if (!applyFill(next)) return 1;
        s.document->commit("Layer Style", std::move(next));
        notifyWhole();
        return 0;
    }
    defaultOverlayPattern(next, *s.style);
    if (!putEffects(next, s.layer, s.style.get())) return 1;
    if (lightMoved) redrawGlobalLight(next, s.layer);
    s.document->commit("Layer Style", std::move(next));
    notifyWhole();
    return 0;
}

// The session's edit to the working style, then the redraw.
inline int sessionEdit(const std::function<bool(psd::Descriptor &, double *globalAngle)> &edit) {
    if (!sessionLive()) return 1;
    StyleSession &s = styleSession();
    const double before = s.document->state().globalAngle;
    double angle = before;
    auto working = std::make_shared<psd::Descriptor>(*s.style);
    s.altitude = NAN;
    if (!edit(*working, &angle)) return 1;
    s.style = working;
    const double altitude = s.altitude;
    s.altitude = NAN;
    if (angle != before || !std::isnan(altitude)) {
        // The global light moved with this effect: the document's light, every style using it.
        DocumentState next = s.document->state();
        next.globalAngle = angle;
        if (!std::isnan(altitude)) next.globalAltitude = altitude;
        s.document->commit("Layer Style", std::move(next));
    }
    return sessionApply(angle != before || !std::isnan(altitude));
}

inline std::vector<se::Instance> styleRows(int id) {
    const Layer *layer = layerById(id);
    return layer && layer->effects ? se::instances(*se::read(layer->effects.get())) : std::vector<se::Instance>{};
}

const std::vector<uint8_t> kOpenRanges = {0, 0, 255, 255, 0, 0, 255, 255};

}  // namespace

const char *oma_style_name(int kind);
#if BRIDGE_HERE
const char *oma_style_name(int kind) { return kind >= 0 && kind < se::kCount ? se::name(kind) : nullptr; }
#endif
int oma_style_count(int id);
#if BRIDGE_HERE
int oma_style_count(int id) { return int(styleRows(id).size()); }
#endif
int oma_style_kind(int id, int i);
#if BRIDGE_HERE
int oma_style_kind(int id, int i) {
    const auto rows = styleRows(id);
    return i >= 0 && i < int(rows.size()) ? rows[std::size_t(i)].kind : -1;
}
#endif
int oma_style_index(int id, int kind);
#if BRIDGE_HERE
int oma_style_index(int id, int kind) {
    const auto rows = styleRows(id);
    const auto it = std::find_if(rows.begin(), rows.end(), [kind](se::Instance row) { return row.kind == kind; });
    return it == rows.end() ? -1 : int(it - rows.begin());
}
#endif

int oma_style_begin(int id);
#if BRIDGE_HERE
int oma_style_begin(int id) {
    Document *d = doc();
    if (!d || !styleable(layerById(id))) return 1;
    StyleSession &s = styleSession();
    // A session left open (its layer gone, or its document behind another) still holds its
    // document's history step: it ends before another begins.
    if (s.layer >= 0) oma_style_end(1);
    const Layer *l = layerById(id);
    if (d != doc() || !styleable(l)) return 1;
    s = StyleSession{};
    d->beginAction("Layer Style");
    s.document = d;
    s.layer = id;
    s.style = se::read(l->effects.get());
    s.start = std::make_shared<psd::Descriptor>(*s.style);
    s.startGlobal = d->state().globalAngle;
    return 0;
}
#endif
int oma_style_begin_at(int id, int index);
#if BRIDGE_HERE
int oma_style_begin_at(int id, int index) {
    const auto rows = styleRows(id);
    if (index < 0 || index >= int(rows.size()) || oma_style_begin(id)) return 1;
    styleSession().selected = rows[index];
    return 0;
}
#endif
int oma_style_active(void);
#if BRIDGE_HERE
int oma_style_active(void) { return sessionLive() ? 1 : 0; }
#endif
int oma_style_layer(void);
#if BRIDGE_HERE
int oma_style_layer(void) { return sessionLive() ? styleSession().layer : -1; }
#endif

int oma_style_end(int commit);
#if BRIDGE_HERE
int oma_style_end(int commit) {
    StyleSession &s = styleSession();
    if (s.layer < 0) return 1;
    Document *d = s.document;
    s = StyleSession{};
    // The document may have closed under the dialog.
    if (!documentOpen(d) || !d->inAction()) return 1;
    d->endAction(commit == 0);
    notifyWhole();
    return 0;
}
#endif

int oma_style_get_visible(void);
#if BRIDGE_HERE
int oma_style_get_visible(void) {
    if (!sessionLive()) return 1;
    return se::visible(*styleSession().style) ? 1 : 0;
}
#endif
int oma_style_set_visible(int visible);
#if BRIDGE_HERE
int oma_style_set_visible(int visible) {
    return sessionEdit([&](psd::Descriptor &style, double *) {
        se::setVisible(style, visible != 0);
        return true;
    });
}
#endif
int oma_style_get_enabled(int kind);
#if BRIDGE_HERE
int oma_style_get_enabled(int kind) {
    if (!sessionLive() || kind < 0 || kind >= se::kCount) return 0;
    return se::enabled(*styleSession().style, kind, styleSession().instance(kind)) ? 1 : 0;
}
#endif
int oma_style_set_enabled(int kind, int on);
#if BRIDGE_HERE
int oma_style_set_enabled(int kind, int on) {
    if (kind < 0 || kind >= se::kCount) return 1;
    return sessionEdit([&](psd::Descriptor &style, double *) {
        se::setEnabled(style, kind, on != 0, styleSession().instance(kind));
        return true;
    });
}
#endif
int oma_style_get(int kind, const char *prop, double *value);
#if BRIDGE_HERE
int oma_style_get(int kind, const char *prop, double *value) {
    if (!prop || !value) return 1;
    const Document *d = doc();
    const double angle = d ? d->state().globalAngle : 120;
    const auto none = se::read(nullptr);
    const psd::Descriptor &style = sessionLive() ? *styleSession().style : *none;
    return se::get(style, kind, prop, angle, value, styleSession().instance(kind)) ? 0 : 1;
}
#endif
int oma_style_set(int kind, const char *prop, double value);
#if BRIDGE_HERE
int oma_style_set(int kind, const char *prop, double value) {
    if (!prop || !std::isfinite(value)) return 1;
    const bool offset = (kind == se::kDropShadow || kind == se::kInnerShadow) && (!std::strcmp(prop, "x") || !std::strcmp(prop, "y"));
    return sessionEdit([&](psd::Descriptor &style, double *angle) {
        if (!se::set(style, kind, prop, value, angle, styleSession().instance(kind))) return false;
        // A bevel on the shared light turns the document's altitude with its own.
        double shared = 0;
        if (kind == se::kBevel && !std::strcmp(prop, "altitude") && se::get(style, kind, "use-global-light", *angle, &shared) && shared != 0)
            styleSession().altitude = std::clamp(value, 0.0, 90.0);
        // x and y arrive one at a time, so the offset between them points somewhere nobody chose.
        // An offset that ends at nothing has no direction: the light keeps the one it had.
        double x = 0, y = 0;
        if (offset && se::get(style, kind, "x", *angle, &x, styleSession().instance(kind)) && se::get(style, kind, "y", *angle, &y, styleSession().instance(kind)) && std::hypot(x, y) < 1e-9) {
            const StyleSession &s = styleSession();
            double before = s.startGlobal;
            if (!se::get(*s.start, kind, "use-global-light", s.startGlobal, &x, s.instance(kind)) || x == 0)
                se::get(*s.start, kind, "light-angle", s.startGlobal, &before, s.instance(kind));
            return se::set(style, kind, "light-angle", before, angle, s.instance(kind));
        }
        return true;
    });
}
#endif
int oma_style_set_offset(int kind, double angle, double distance);
#if BRIDGE_HERE
int oma_style_set_offset(int kind, double angle, double distance) {
    if (!std::isfinite(angle) || !std::isfinite(distance)) return 1;
    return sessionEdit([&](psd::Descriptor &style, double *global) { return se::setOffset(style, kind, angle, distance, global, styleSession().instance(kind)); });
}
#endif
const char *oma_style_choice(int kind, const char *prop, int k);
#if BRIDGE_HERE
const char *oma_style_choice(int kind, const char *prop, int k) {
    if (!prop || kind < 0 || kind >= se::kCount || k < 0) return nullptr;
    struct List { const char *prop; std::vector<const char *> names; };
    static const List lists[] = {
        {"technique", {"Softer", "Precise"}},
        {"source", {"Edge", "Center"}},
        {"position", {"Outside", "Inside", "Center"}},
        {"style", {"Linear", "Radial", "Angle", "Reflected", "Diamond"}},
        {"grow-shape", {"Circle", "Square", "Diamond"}}};
    for (const List &l : lists)
        if (!std::strcmp(prop, l.prop)) return k < int(l.names.size()) ? l.names[std::size_t(k)] : nullptr;
    return nullptr;
}
#endif
inline int styleColour(int kind, int which, double *r, double *g, double *b) {
    if (!r || !g || !b) return 1;
    const auto none = se::read(nullptr);
    const psd::Descriptor &style = sessionLive() ? *styleSession().style : *none;
    double rgb[3];
    if (!se::colour(style, kind, which, rgb, styleSession().instance(kind))) return 1;
    if (doc()) doc()->state().encoding->convertSrgbSwatch(rgb, false);
    *r = rgb[0];
    *g = rgb[1];
    *b = rgb[2];
    return 0;
}
int oma_style_get_color(int kind, double *r, double *g, double *b);
#if BRIDGE_HERE
int oma_style_get_color(int kind, double *r, double *g, double *b) { return styleColour(kind, 0, r, g, b); }
#endif
int oma_style_get_color2(int kind, double *r, double *g, double *b);
#if BRIDGE_HERE
int oma_style_get_color2(int kind, double *r, double *g, double *b) { return styleColour(kind, 1, r, g, b); }
#endif
inline bool setStyleSwatch(psd::Descriptor &style, int kind, int which, const double swatch[3], int instance = 0) {
    double rgb[3] = {swatch[0], swatch[1], swatch[2]};
    if (doc()) doc()->state().encoding->convertSrgbSwatch(rgb, true);
    return se::setColour(style, kind, which, rgb, instance);
}

int oma_style_set_color(int kind, double r, double g, double b);
#if BRIDGE_HERE
int oma_style_set_color(int kind, double r, double g, double b) {
    const double rgb[3] = {r, g, b};
    return sessionEdit([&](psd::Descriptor &style, double *) { return setStyleSwatch(style, kind, 0, rgb, styleSession().instance(kind)); });
}
#endif
int oma_style_set_color2(int kind, double r, double g, double b);
#if BRIDGE_HERE
int oma_style_set_color2(int kind, double r, double g, double b) {
    const double rgb[3] = {r, g, b};
    return sessionEdit([&](psd::Descriptor &style, double *) { return setStyleSwatch(style, kind, 1, rgb, styleSession().instance(kind)); });
}
#endif
int oma_style_reset(int kind);
#if BRIDGE_HERE
int oma_style_reset(int kind) {
    if (kind < 0 || kind >= se::kCount) return 1;
    return sessionEdit([&](psd::Descriptor &style, double *) {
        se::reset(style, kind, styleSession().instance(kind));
        return true;
    });
}
#endif

// Blend If: the layer's ranges, edited live in the session.
int oma_style_blend_if_get(int channel, int underlying, int values[4]);
#if BRIDGE_HERE
int oma_style_blend_if_get(int channel, int underlying, int values[4]) {
    if (!values || channel < 0 || channel > 3) return 1;
    const Layer *l = sessionLive() ? layerById(styleSession().layer) : nullptr;
    if (!l) return 1;
    const std::size_t at = std::size_t(channel) * 8 + (underlying ? 4 : 0);
    for (int i = 0; i < 4; ++i) values[i] = at + 4 <= l->blendRanges.size() ? l->blendRanges[at + std::size_t(i)] : kOpenRanges[std::size_t(i)];
    return 0;
}
#endif
int oma_style_blend_if_set(int channel, int underlying, const int values[4]);
#if BRIDGE_HERE
int oma_style_blend_if_set(int channel, int underlying, const int values[4]) {
    if (!values || channel < 0 || channel > 3 || !sessionLive()) return 1;
    StyleSession &s = styleSession();
    DocumentState next = s.document->state();
    editLayer(next, s.layer, [&](Layer &l) {
        while (l.blendRanges.size() < 32) l.blendRanges.insert(l.blendRanges.end(), kOpenRanges.begin(), kOpenRanges.end());
        const std::size_t at = std::size_t(channel) * 8 + (underlying ? 4 : 0);
        for (int i = 0; i < 4; ++i) l.blendRanges[at + std::size_t(i)] = uint8_t(std::clamp(values[i], 0, 255));
        // Open ranges everywhere draw like none at all.
        bool open = true;
        for (std::size_t i = 0; i < l.blendRanges.size(); ++i) open = open && l.blendRanges[i] == kOpenRanges[i % 8];
        if (open) l.blendRanges.clear();
    });
    s.document->commit("Layer Style", std::move(next));
    notifyWhole();
    return 0;
}
#endif
int oma_style_blend_if_reset(void);
#if BRIDGE_HERE
int oma_style_blend_if_reset(void) {
    if (!sessionLive()) return 1;
    StyleSession &s = styleSession();
    DocumentState next = s.document->state();
    editLayer(next, s.layer, [](Layer &l) { l.blendRanges.clear(); });
    s.document->commit("Layer Style", std::move(next));
    notifyWhole();
    return 0;
}
#endif

int oma_style_clear(int id);
#if BRIDGE_HERE
int oma_style_clear(int id) {
    Document *d = doc();
    const Layer *l = layerById(id);
    if (!d || !l || sessionLive()) return -1;
    const int count = oma_style_count(id);
    if (!count && !l->style) return 0;
    DocumentState next = d->state();
    putEffects(next, id, nullptr);
    d->commit("Clear Layer Style", std::move(next));
    notifyWhole();
    return count;
}
#endif
int oma_style_copy(int id);
#if BRIDGE_HERE
int oma_style_copy(int id) {
    const Layer *l = layerById(id);
    const int count = oma_style_count(id);
    if (!l || !count) return 0;
    StyleClipboard &c = styleClipboard();
    c.full = true;
    c.effects = l->effects;
    c.blendRanges = l->blendRanges;
    return count;
}
#endif
int oma_style_can_paste(void);
#if BRIDGE_HERE
int oma_style_can_paste(void) { return styleClipboard().full ? 1 : 0; }
#endif
int oma_style_paste(int id);
#if BRIDGE_HERE
int oma_style_paste(int id) {
    Document *d = doc();
    const Layer *l = layerById(id);
    const StyleClipboard &c = styleClipboard();
    if (!d || !styleable(l) || !c.full || sessionLive()) return -1;
    auto style = se::read(c.effects.get());
    DocumentState next = d->state();
    putEffects(next, id, style.get());
    editLayer(next, id, [&](Layer &layer) { layer.blendRanges = c.blendRanges; });
    d->commit("Paste Layer Style", std::move(next));
    notifyWhole();
    return oma_style_count(id);
}
#endif

int oma_style_global_light_get(double *angle, double *altitude);
#if BRIDGE_HERE
int oma_style_global_light_get(double *angle, double *altitude) {
    const Document *d = doc();
    if (angle) *angle = d ? d->state().globalAngle : 120;
    if (altitude) *altitude = d ? d->state().globalAltitude : 30;
    return 0;
}
#endif
int oma_style_global_light_set(double angle, double altitude);
#if BRIDGE_HERE
int oma_style_global_light_set(double angle, double altitude) {
    Document *d = doc();
    if (!d || !std::isfinite(angle) || !std::isfinite(altitude)) return -1;
    DocumentState next = d->state();
    next.globalAngle = std::fmod(angle, 360.0);   // as given, less whole turns: a file keeps 217 as 217
    next.globalAltitude = std::clamp(altitude, 0.0, 90.0);
    // The shadows and bevels that follow the shared light turn with it.
    int count = 0;
    forEachLayer(next, [&](const Layer &l) {
        if (!l.effects) return;
        const auto style = se::read(l.effects.get());
        for (const auto row : se::instances(*style)) {
            if (row.kind != se::kDropShadow && row.kind != se::kInnerShadow && row.kind != se::kBevel) continue;
            double shared = 0;
            if (se::enabled(*style,row.kind,row.index) && se::get(*style,row.kind,"use-global-light",next.globalAngle,&shared,row.index) && shared != 0) ++count;
        }
    });
    redrawGlobalLight(next, -1);
    d->commit("Global Light", std::move(next));
    notifyWhole();
    return std::max(count, 1);
}
#endif

#include "bridge_stylepresets.inc"

// ---- layer comps ----

namespace bridge {

inline int compResult(bool ok, const std::string &why, char **error) {
    if (error) *error = ok ? nullptr : strdup(why.c_str());
    return ok ? 0 : 1;
}

// Runs one comp action on the current document as one undo step.
inline int compAction(const char *name, char **error, const std::function<bool(DocumentState &, std::string *)> &action) {
    if (error) *error = nullptr;
    Document *d = doc();
    if (!d) return compResult(false, "No document is open.", error);
    DocumentState next = d->state();
    std::string why;
    if (!action(next, &why)) return compResult(false, why, error);
    d->commit(name, std::move(next));
    notifyWhole();
    return 0;
}

}  // namespace

char *oma_layer_comps_json(void);
#if BRIDGE_HERE
char *oma_layer_comps_json(void) {
    const Document *d = doc();
    if (!d) return strdup("{\"comps\":[],\"lastApplied\":-1,\"hasLastState\":false}");
    return strdup(compsJson(d->state()).c_str());
}
#endif
int oma_layer_comp_apply(unsigned int id, char **error);
#if BRIDGE_HERE
int oma_layer_comp_apply(unsigned int id, char **error) {
    return compAction("Apply Layer Comp", error, [&](DocumentState &s, std::string *why) { return applyComp(s, id, false, why); });
}
#endif
int oma_layer_comp_restore_last(char **error);
#if BRIDGE_HERE
int oma_layer_comp_restore_last(char **error) {
    return compAction("Restore Last Document State", error, [&](DocumentState &s, std::string *why) { return applyComp(s, 0, true, why); });
}
#endif
int oma_layer_comp_edit(unsigned int id, const char *name, const char *comment, char **error);
#if BRIDGE_HERE
int oma_layer_comp_edit(unsigned int id, const char *name, const char *comment, char **error) {
    return compAction("Layer Comp Options", error, [&](DocumentState &s, std::string *why) {
        return editComp(s, id, name ? name : "", comment ? comment : "", why);
    });
}
#endif
int oma_layer_comp_remove(unsigned int id, char **error);
#if BRIDGE_HERE
int oma_layer_comp_remove(unsigned int id, char **error) {
    return compAction("Delete Layer Comp", error, [&](DocumentState &s, std::string *why) { return removeComp(s, id, why); });
}
#endif
int oma_layer_comp_create(const char *name, const char *comment, unsigned int captured, unsigned int *id, char **error);
#if BRIDGE_HERE
int oma_layer_comp_create(const char *name, const char *comment, unsigned int captured, unsigned int *id, char **error) {
    return compAction("New Layer Comp", error, [&](DocumentState &s, std::string *why) {
        uint32_t made = 0;
        if (!createComp(s, name ? name : "", comment ? comment : "", captured, &made, why)) return false;
        if (id) *id = made;
        return true;
    });
}
#endif
int oma_layer_comp_update(unsigned int id, char **error);
#if BRIDGE_HERE
int oma_layer_comp_update(unsigned int id, char **error) {
    return compAction("Update Layer Comp", error, [&](DocumentState &s, std::string *why) { return updateComp(s, id, why); });
}
#endif

// ---- the layer's effect rows: its style's effects, in the dialog's order, then a Smart
// Object's Smart Filters: the shared mask's row ("Smart Filters"), then the filters top down (the
// last applied first, as the reference editor’s panel lists them) ----

namespace bridge {

inline const SmartFilterStack *filterStack(const Layer *l) { return l && l->smart ? l->smart->filters.get() : nullptr; }

// A row: a style effect (kind >= 0), the shared mask's row, a filter's index in the stack, or an
// adjustment layer's own adjustment (its one row).
struct FilterRow {
    int instance = 0;
    int kind = -1;
    bool maskRow = false;
    int filter = -1;
    bool adjustment = false;
};

// An adjustment layer's record: its key and data, and Brightness/Contrast's CgEd. False when it
// has none (an operation it cannot name).
inline bool adjustmentRecord(const Layer &l, filters::AdjustmentRecord *record) {
    if (!l.isAdjustment || !l.psd) return false;
    bool found = false;
    for (const auto &b : l.psd->blocks) {
        if (!found && isAdjustmentKey(b.key.c_str())) {
            record->key = b.key;
            record->data = b.data;
            found = true;
        }
        if (b.key == "CgEd") record->generator = b.data;
    }
    return found;
}

// A new Smart Filter's session open on the layer: the document from before its preview, which the
// Layers panel shows until OK, as the reference editor’s does (bridge_filters.inc). Null otherwise.
std::shared_ptr<const DocumentState> newFilterPreviewStart(int id);
// The layer as its effect rows show it.
inline const Layer *rowLayer(int id) {
    if (const auto start = newFilterPreviewStart(id)) return findLayer(*start, id);
    return layerById(id);
}
inline FilterRow filterRow(int id, int i) {
    FilterRow row;
    const Layer *l = rowLayer(id);
    if (!l || i < 0) return row;
    if (l->isAdjustment) {
        row.adjustment = i == 0;
        return row;
    }
    const auto rows = styleRows(id);
    const int styles = int(rows.size());
    if (i < styles) {
        row.kind = rows[i].kind;
        row.instance = rows[i].index;
        return row;
    }
    const SmartFilterStack *stack = filterStack(l);
    if (!stack) return row;
    const int n = int(smartfilters::entries(*stack).size()), k = i - styles;
    if (k == 0) row.maskRow = true;
    else if (k <= n) row.filter = n - k;
    return row;
}

// Redraws the Smart Object from its new stack in state. False, with a reason, when it cannot be
// drawn here.
inline bool restack(DocumentState &state, int id, SmartFilterStackPtr next, std::string *why) {
    const Layer *l = findLayer(state, id);
    if (!l || !l->smart || !next) return false;
    Surface pixels, unmasked;
    int x = 0, y = 0;
    AdjustmentContext document;
    document.depth = state.psd ? psdDepth(state) : 32;
    const std::vector<uint8_t> &icc = state.encoding ? state.encoding->profile() : std::vector<uint8_t>();
    document.icc = icc.empty() ? nullptr : icc.data();
    document.iccSize = icc.size();
    if (!smartfilters::render(*next, {0, 0, state.width, state.height}, document, &pixels, &x, &y, &unmasked, why)) return false;
    auto stack = std::make_shared<SmartFilterStack>(*next);
    stack->filtered = unmasked;
    stack->filteredX = x;
    stack->filteredY = y;
    stack->shown = pixels;
    auto placement = std::make_shared<SmartPlacement>(*l->smart);
    placement->filters = std::move(stack);
    placement->filtered = true;
    return editLayer(state, id, [&](Layer &layer) {
        layer.pixels = pixels;
        layer.x = x;
        layer.y = y;
        layer.smart = std::move(placement);
    });
}

// One undoable change to a Smart Object's filters, redrawn. 0 done, 1 refused.
inline int changeStack(int id, const char *undo, const std::function<SmartFilterStackPtr(const SmartFilterStack &)> &change) {
    Document *d = doc();
    const SmartFilterStack *stack = filterStack(layerById(id));
    if (!d || !stack || sessionLive()) return 1;
    SmartFilterStackPtr next = change(*stack);
    if (!next) return 1;
    DocumentState state = d->state();
    std::string why;
    if (!restack(state, id, next, &why)) {
        if (!why.empty()) refuse(why);
        return 1;
    }
    d->commit(undo, std::move(state));
    notifyWhole();
    return 0;
}

// A stack this engine can draw: its unfiltered render is here and every filter it applies runs.
inline bool drawable(const SmartFilterStack &stack) {
    if (!smartfilters::stackEnabled(stack)) return true;
    if (!stack.unfiltered) return false;
    for (const auto &entry : smartfilters::entries(stack))
        if (entry.enabled && !entry.renderable) return false;
    return true;
}
// Moving a stack that cannot be drawn keeps its result only while the result moves unchanged: a
// mask that stays behind, or a filter drawn from where it is (Radial Blur's centre, Displace's
// map), needs the filters drawn again.
inline bool movesUnchanged(const SmartFilterStack &stack) {
    if (stack.mask && smartfilters::maskEnabled(stack) && !smartfilters::maskLinked(stack)) return false;
    for (const auto &entry : smartfilters::entries(stack))
        if (entry.enabled && !entry.renderable && (entry.classId == "RdlB" || entry.classId == "Dspl")) return false;
    return true;
}

// After a move: each moved Smart Object's filters drawn again where it now is (what they reach
// at the canvas edge, and an unlinked mask's place, change). One that cannot be drawn here keeps
// its translated result where that is unchanged by the move; otherwise the move is refused (false).
// Canvas fills that follow a moved mask or path are drawn again. A gradient moved
// as finite pixels must retain those pixels and its new physical position.
inline bool redrawFilters(DocumentState &state, int id) {
    const Layer *layer = findLayer(state, id);
    if (!layer) return true;
    std::vector<int> ids, fills;
    std::function<void(const Layer &)> walk = [&](const Layer &l) {
        if (filterStack(&l)) ids.push_back(l.id);
        if (fillNeedsRedrawAfterMove(l)) fills.push_back(l.id);
        for (const auto &child : l.children) walk(*child);
    };
    walk(*layer);
    const DocumentState drawnIn = state;   // what the fills draw for: the canvas, encoding, patterns
    for (int fill : fills) {
        bool drawn = true;
        editLayer(state, fill, [&](Layer &l) { drawn = redrawFill(drawnIn, l); });
        if (!drawn) return false;
    }
    for (int smart : ids) {
        const SmartFilterStackPtr stack = findLayer(state, smart)->smart->filters;
        if (drawable(*stack) ? restack(state, smart, stack, nullptr) : movesUnchanged(*stack)) continue;
        refuse("This Smart Object's filters cannot be drawn here, and moving it would change them.");
        return false;
    }
    return true;
}

// The shared Smart Filter mask as the paint tools' target: while armed, painting on the Smart
// Object paints that mask, as a layer mask is painted, and the filters re-mix through it.
inline bool filterMaskTargeted(const DocumentState &state, int id) {
    return id >= 0 && engine().filterMaskTarget == id && filterStack(findLayer(state, id));
}
// The mask as a layer mask: its values in the red samples, over its rect; outside it, what the
// stack extends with. No mask is white everywhere (the filters everywhere).
inline LayerMask filterMaskProxy(const DocumentState &state, int id) {
    const SmartFilterStack &stack = *filterStack(findLayer(state, id));
    LayerMask mask;
    mask.outside = !stack.mask || smartfilters::maskExtendsWhite(stack) ? 1.f : 0.f;
    const Rect &r = stack.maskRect;
    if (stack.mask && !r.empty() && stack.mask->size() == std::size_t(r.w) * std::size_t(r.h)) {
        mask.x = r.x;
        mask.y = r.y;
        mask.pixels = Surface(r.w, r.h);
        std::vector<float> rgba(std::size_t(r.w) * 4);
        for (int y = 0; y < r.h; ++y) {
            for (int x = 0; x < r.w; ++x) {
                const float v = (*stack.mask)[std::size_t(y) * std::size_t(r.w) + std::size_t(x)];
                rgba[std::size_t(x) * 4] = rgba[std::size_t(x) * 4 + 1] = rgba[std::size_t(x) * 4 + 2] = v;
                rgba[std::size_t(x) * 4 + 3] = 1;
            }
            mask.pixels.write({0, y, r.w, 1}, rgba.data());
        }
    }
    return mask;
}
// The painted mask back into the stack, which re-mixes the filters through it.
inline bool putFilterMask(DocumentState &state, int id, const LayerMask &mask, std::string *why) {
    const SmartFilterStack *stack = filterStack(findLayer(state, id));
    if (!stack) return false;
    const Rect rect{mask.x, mask.y, mask.pixels.width(), mask.pixels.height()};
    auto values = std::make_shared<std::vector<float>>(std::size_t(rect.w) * std::size_t(rect.h));
    std::vector<float> rgba(std::size_t(rect.w) * 4);
    for (int y = 0; y < rect.h; ++y) {
        mask.pixels.read({0, y, rect.w, 1}, rgba.data());
        for (int x = 0; x < rect.w; ++x) (*values)[std::size_t(y) * std::size_t(rect.w) + std::size_t(x)] = rgba[std::size_t(x) * 4];
    }
    return restack(state, id, smartfilters::withMask(*stack, std::move(values), rect), why);
}

}  // namespace

// Arming the shared mask from its own row or any filter row; the layer's own mask stops being
// the target. Arming is not an edit.
int oma_layer_filter_mask_edit_set(int id, int i);
#if BRIDGE_HERE
int oma_layer_filter_mask_edit_set(int id, int i) {
    const FilterRow row = filterRow(id, i);
    if (!row.maskRow && row.filter < 0) return 1;
    Engine &e = engine();
    e.maskTargets.erase(std::remove(e.maskTargets.begin(), e.maskTargets.end(), id), e.maskTargets.end());
    e.filterMaskTarget = id;
    notify();
    return 0;
}
#endif
void oma_layer_filter_mask_edit_clear(void);
#if BRIDGE_HERE
void oma_layer_filter_mask_edit_clear(void) {
    if (engine().filterMaskTarget < 0) return;
    engine().filterMaskTarget = -1;
    notify();
}
#endif
int oma_layer_filter_mask_edit_active(void);
#if BRIDGE_HERE
int oma_layer_filter_mask_edit_active(void) {
    Document *d = doc();
    return d && filterMaskTargeted(d->state(), engine().filterMaskTarget) ? 1 : 0;
}
#endif

int oma_layer_filter_count(int id);
#if BRIDGE_HERE
int oma_layer_filter_count(int id) {
    if (const Layer *l = layerById(id); l && l->isAdjustment) return 1;
    const SmartFilterStack *stack = filterStack(rowLayer(id));
    return oma_style_count(id) + (stack ? 1 + int(smartfilters::entries(*stack).size()) : 0);
}
#endif
const char *oma_layer_filter_name(int id, int i);
#if BRIDGE_HERE
const char *oma_layer_filter_name(int id, int i) {
    const FilterRow row = filterRow(id, i);
    if (row.kind >= 0) return se::name(row.kind);
    if (row.maskRow) return "Smart Filters";
    if (row.adjustment) {
        filters::AdjustmentRecord record;
        return adjustmentRecord(*layerById(id), &record) ? filters::adjustmentTitle(record.key) : "Adjustment";
    }
    if (row.filter < 0) return nullptr;
    static thread_local std::string name;
    name = smartfilters::entries(*filterStack(rowLayer(id)))[std::size_t(row.filter)].name;
    return name.c_str();
}
#endif
int oma_layer_filter_is_preserved(int id, int i);
#if BRIDGE_HERE
int oma_layer_filter_is_preserved(int id, int i) {
    const FilterRow row = filterRow(id, i);
    if (row.filter < 0) return 0;
    return smartfilters::entries(*filterStack(rowLayer(id)))[std::size_t(row.filter)].renderable ? 0 : 1;
}
#endif
int oma_layer_filter_get_visible(int id, int i);
#if BRIDGE_HERE
int oma_layer_filter_get_visible(int id, int i) {
    const Layer *l = layerById(id);
    const FilterRow row = filterRow(id, i);
    if (row.adjustment) return 1;
    if (row.maskRow) return smartfilters::stackEnabled(*filterStack(l)) ? 1 : 0;
    if (row.filter >= 0) return smartfilters::entries(*filterStack(l))[std::size_t(row.filter)].enabled ? 1 : 0;
    if (!l || row.kind < 0) return 0;
    auto style = se::read(l->effects.get());
    return se::visible(*style) && se::enabled(*style, row.kind, row.instance) ? 1 : 0;
}
#endif
// A style effect's eye is not an undo step; a Smart Filter's is (the reference editor’s).
int oma_layer_filter_set_visible(int id, int i, int visible);
#if BRIDGE_HERE
int oma_layer_filter_set_visible(int id, int i, int visible) {
    const FilterRow row = filterRow(id, i);
    if (row.maskRow)
        return changeStack(id, "Smart Filter visibility", [&](const SmartFilterStack &s) { return smartfilters::withStackEnabled(s, visible != 0); });
    if (row.filter >= 0) {
        // A filter this engine cannot draw keeps the state PSD saved it in, either way.
        if (!smartfilters::entries(*filterStack(layerById(id)))[std::size_t(row.filter)].renderable) {
            refuse("OmaImage cannot render this filter. Use an editor that supports it to switch it on or off.");
            return 1;
        }
        return changeStack(id, "Smart Filter visibility",
                           [&](const SmartFilterStack &s) { return smartfilters::withFilterEnabled(s, row.filter, visible != 0); });
    }
    Document *d = doc();
    const Layer *l = layerById(id);
    if (!d || !l || row.kind < 0 || sessionLive()) return 1;
    auto style = se::read(l->effects.get());
    se::setEnabled(*style, row.kind, visible != 0, row.instance);
    DocumentState next = d->state();
    putEffects(next, id, style.get());
    // Saved with the document, so a step like a layer's own eye: it can be undone and counts as unsaved.
    d->commit("Effect Visibility", std::move(next));
    notifyWhole();
    return 0;
}
#endif
int oma_layer_filter_remove(int id, int i);
#if BRIDGE_HERE
int oma_layer_filter_remove(int id, int i) {
    const FilterRow row = filterRow(id, i);
    if (row.maskRow) return 1;
    if (row.filter >= 0)
        return changeStack(id, "Remove filter", [&](const SmartFilterStack &s) { return smartfilters::withFilterRemoved(s, row.filter); });
    Document *d = doc();
    const Layer *l = layerById(id);
    if (!d || !l || row.kind < 0 || sessionLive()) return 1;
    auto style = se::read(l->effects.get());
    se::remove(*style, row.kind, row.instance);
    DocumentState next = d->state();
    putEffects(next, id, style.get());
    d->commit("Delete Effect", std::move(next));
    notifyWhole();
    return 0;
}
#endif
int oma_layer_filter_has_mask(int id, int i);
#if BRIDGE_HERE
int oma_layer_filter_has_mask(int id, int i) {
    const FilterRow row = filterRow(id, i);
    return row.maskRow && filterStack(layerById(id))->mask ? 1 : 0;
}
#endif
// The shared mask's switches, from any of the object's filter rows.
int oma_layer_filter_mask_get_enabled(int id, int i);
#if BRIDGE_HERE
int oma_layer_filter_mask_get_enabled(int id, int i) {
    const FilterRow row = filterRow(id, i);
    if (!row.maskRow && row.filter < 0) return -1;
    return smartfilters::maskEnabled(*filterStack(layerById(id))) ? 1 : 0;
}
#endif
int oma_layer_filter_mask_set_enabled(int id, int i, int enabled);
#if BRIDGE_HERE
int oma_layer_filter_mask_set_enabled(int id, int i, int enabled) {
    const FilterRow row = filterRow(id, i);
    if (!row.maskRow && row.filter < 0) return 1;
    return changeStack(id, "Enable Smart Filter mask", [&](const SmartFilterStack &s) { return smartfilters::withMaskEnabled(s, enabled != 0); });
}
#endif
int oma_layer_filter_mask_get_linked(int id, int i);
#if BRIDGE_HERE
int oma_layer_filter_mask_get_linked(int id, int i) {
    const FilterRow row = filterRow(id, i);
    if (!row.maskRow && row.filter < 0) return -1;
    return smartfilters::maskLinked(*filterStack(layerById(id))) ? 1 : 0;
}
#endif
int oma_layer_filter_mask_set_linked(int id, int i, int linked);
#if BRIDGE_HERE
int oma_layer_filter_mask_set_linked(int id, int i, int linked) {
    const FilterRow row = filterRow(id, i);
    if (!row.maskRow && row.filter < 0) return 1;
    // Only whether the mask follows the object changes: nothing is drawn again.
    Document *d = doc();
    const Layer *l = layerById(id);
    if (!d || sessionLive()) return 1;
    auto stack = smartfilters::withMaskLinked(*filterStack(l), linked != 0);
    if (!stack) return 1;
    DocumentState next = d->state();
    editLayer(next, id, [&](Layer &layer) {
        auto placement = std::make_shared<SmartPlacement>(*layer.smart);
        placement->filters = std::move(stack);
        layer.smart = std::move(placement);
    });
    d->commit("Link Smart Filter mask", std::move(next));
    notifyWhole();
    return 0;
}
#endif
double oma_layer_filter_get_opacity(int id, int i);
#if BRIDGE_HERE
double oma_layer_filter_get_opacity(int id, int i) {
    const FilterRow row = filterRow(id, i);
    double value = 1;
    if (row.kind >= 0 && doc() && styleRowGet(id, row.kind, row.instance, "fx-opacity", &value)) return value;   // an effect of the layer's style
    if (row.filter < 0) return 1;
    return smartfilters::entries(*filterStack(layerById(id)))[std::size_t(row.filter)].opacity;
}
#endif
int oma_layer_filter_set_opacity(int id, int i, double opacity);
#if BRIDGE_HERE
int oma_layer_filter_set_opacity(int id, int i, double opacity) {
    const FilterRow row = filterRow(id, i);
    if (row.kind >= 0) return styleRowSet(id, row.kind, row.instance, "fx-opacity", opacity, "Effect opacity");
    if (row.filter < 0) return 1;
    return changeStack(id, "Effect opacity", [&](const SmartFilterStack &s) { return smartfilters::withFilterOpacity(s, row.filter, opacity); });
}
#endif
int oma_layer_filter_get_blend_index(int id, int i);
#if BRIDGE_HERE
int oma_layer_filter_get_blend_index(int id, int i) {
    const FilterRow row = filterRow(id, i);
    double value = 0;
    if (row.kind >= 0 && doc() && styleRowGet(id, row.kind, row.instance, "fx-blend", &value)) return int(value);
    if (row.filter < 0) return 0;
    return se::blendIndexOf(smartfilters::entries(*filterStack(layerById(id)))[std::size_t(row.filter)].blend);
}
#endif
int oma_layer_filter_set_blend_index(int id, int i, int blend);
#if BRIDGE_HERE
int oma_layer_filter_set_blend_index(int id, int i, int blend) {
    const FilterRow row = filterRow(id, i);
    if (row.kind >= 0) return styleRowSet(id, row.kind, row.instance, "fx-blend", blend, "Effect blend mode");
    const char *mode = se::blendIdAt(blend);
    if (row.filter < 0 || !mode) return 1;
    return changeStack(id, "Effect blend mode", [&](const SmartFilterStack &s) { return smartfilters::withFilterBlend(s, row.filter, mode); });
}
#endif
// The shared mask: cleared (the filters everywhere), or made from the selection.
int oma_layer_filter_mask_clear(int id, int i);
#if BRIDGE_HERE
int oma_layer_filter_mask_clear(int id, int i) {
    const FilterRow row = filterRow(id, i);
    if (!row.maskRow) return 1;
    return changeStack(id, "Delete filter mask", [](const SmartFilterStack &s) { return smartfilters::withMask(s, nullptr, {}); });
}
#endif
int oma_layer_filter_mask_from_selection(int id, int i);
#if BRIDGE_HERE
int oma_layer_filter_mask_from_selection(int id, int i) {
    const FilterRow row = filterRow(id, i);
    Document *d = doc();
    if (!row.maskRow || !d || !d->state().selection) return 1;
    const DocumentState &state = d->state();
    const Rect canvas{0, 0, state.width, state.height};
    const Coverage coverage = readSelection(state.selection, canvas);
    auto mask = std::make_shared<std::vector<float>>(coverage.values);
    return changeStack(id, "Set filter mask", [&](const SmartFilterStack &s) { return smartfilters::withMask(s, mask, canvas); });
}
#endif
// Raise: up the panel, which is later in the reference editor’s list.
int oma_layer_filter_raise(int id, int i);
#if BRIDGE_HERE
int oma_layer_filter_raise(int id, int i) {
    const FilterRow row = filterRow(id, i);
    if (row.filter < 0) return 1;
    const int n = int(smartfilters::entries(*filterStack(layerById(id))).size());
    if (row.filter + 1 >= n) return 1;
    return changeStack(id, "Reorder filter", [&](const SmartFilterStack &s) { return smartfilters::withFilterMoved(s, row.filter, row.filter + 1); });
}
#endif
int oma_layer_filter_lower(int id, int i);
#if BRIDGE_HERE
int oma_layer_filter_lower(int id, int i) {
    const FilterRow row = filterRow(id, i);
    if (row.filter <= 0) return 1;
    return changeStack(id, "Reorder filter", [&](const SmartFilterStack &s) { return smartfilters::withFilterMoved(s, row.filter, row.filter - 1); });
}
#endif

#undef BRIDGE_HERE
#define BRIDGE_HERE (BRIDGE_PART == 4)
#include "bridge_snap.inc"
#undef BRIDGE_HERE
#define BRIDGE_HERE (BRIDGE_PART == 3)
#include "bridge_tools.inc"
#undef BRIDGE_HERE
#define BRIDGE_HERE (BRIDGE_PART == 7)
#include "bridge_paths.inc"
#undef BRIDGE_HERE
#define BRIDGE_HERE (BRIDGE_PART == 6)
#include "bridge_colorrange.inc"
#undef BRIDGE_HERE
#define BRIDGE_HERE (BRIDGE_PART == 4)
#include "bridge_segment.inc"
#undef BRIDGE_HERE
#define BRIDGE_HERE (BRIDGE_PART == 6)
#include "bridge_selectmask.inc"
#undef BRIDGE_HERE
#define BRIDGE_HERE (BRIDGE_PART == 3)
#include "bridge_fgselect.inc"
#undef BRIDGE_HERE
#define BRIDGE_HERE (BRIDGE_PART == 3)
#include "bridge_warp.inc"
#undef BRIDGE_HERE
#define BRIDGE_HERE (BRIDGE_PART == 7)
#include "bridge_pclone.inc"
#undef BRIDGE_HERE
#define BRIDGE_HERE (BRIDGE_PART == 7)
#include "bridge_texturefill.inc"
#include "bridge_retouch.inc"
#undef BRIDGE_HERE
#define BRIDGE_HERE (BRIDGE_PART == 6)
#include "bridge_pen.inc"
#undef BRIDGE_HERE
#define BRIDGE_HERE (BRIDGE_PART == 5)
#include "bridge_library.inc"
#undef BRIDGE_HERE
#define BRIDGE_HERE (BRIDGE_PART == 3)
#include "bridge_brushes.inc"
#undef BRIDGE_HERE
#define BRIDGE_HERE (BRIDGE_PART == 6)
#include "bridge_patterns.inc"
#undef BRIDGE_HERE
#define BRIDGE_HERE (BRIDGE_PART == 2)
#include "bridge_gradients.inc"
#undef BRIDGE_HERE
#define BRIDGE_HERE (BRIDGE_PART == 2)
#include "bridge_palettes.inc"
#undef BRIDGE_HERE
#define BRIDGE_HERE (BRIDGE_PART == 5)
#include "bridge_resources.inc"
#undef BRIDGE_HERE
#define BRIDGE_HERE (BRIDGE_PART == 7)
#include "bridge_paint.inc"
#undef BRIDGE_HERE
#define BRIDGE_HERE (BRIDGE_PART == 5)
#include "bridge_fill.inc"
#undef BRIDGE_HERE
#define BRIDGE_HERE (BRIDGE_PART == 5)
#include "bridge_guides.inc"
#undef BRIDGE_HERE
#define BRIDGE_HERE (BRIDGE_PART == 5)
#include "bridge_image.inc"
#include "bridge_photos.inc"
#include "bridge_print.inc"
#include "bridge_assist.inc"
#undef BRIDGE_HERE
#define BRIDGE_HERE (BRIDGE_PART == 4)
#include "bridge_crop.inc"
#undef BRIDGE_HERE
#define BRIDGE_HERE (BRIDGE_PART == 4)
#include "bridge_transform.inc"
#undef BRIDGE_HERE
#define BRIDGE_HERE (BRIDGE_PART == 4)
#include "bridge_fills.inc"
#undef BRIDGE_HERE
#define BRIDGE_HERE (BRIDGE_PART == 2)
#include "bridge_shapes.inc"
#undef BRIDGE_HERE
#define BRIDGE_HERE (BRIDGE_PART == 7)
#include "bridge_arrange.inc"
#undef BRIDGE_HERE
#define BRIDGE_HERE (BRIDGE_PART == 5)
#include "bridge_text.inc"
#undef BRIDGE_HERE
#define BRIDGE_HERE (BRIDGE_PART == 3)
#include "bridge_recovery.inc"
#undef BRIDGE_HERE
#define BRIDGE_HERE (BRIDGE_PART == 6)
#include "bridge_smart.inc"
#undef BRIDGE_HERE
#define BRIDGE_HERE (BRIDGE_PART == 7)
#include "bridge_raw.inc"
#undef BRIDGE_HERE
#define BRIDGE_HERE (BRIDGE_PART == 2)
#include "bridge_filters.inc"
#undef BRIDGE_HERE
#define BRIDGE_HERE (BRIDGE_PART == 4)
#include "bridge_artboards.inc"
#undef BRIDGE_HERE
#define BRIDGE_HERE (BRIDGE_PART == 2)
#include "bridge_import.inc"
#undef BRIDGE_HERE
namespace bridge {
// A stroke or drag keeps what it did so far and closes its history step; a warp shown is applied,
// as another tool applies it; Foreground Select's marks were for the other picture. A pending
// transform and a crop box drop themselves when they next look (transformActive, cropActive).
inline void leaveDocument() {
    finishStroke();
    ToolStack &s = stack();
    Document *d = doc();
    if (d && s.document == d && s.down) {
        PerspectiveClone &p = pclone();
        if (p.painting) {
            if (d->inAction()) d->endAction(false);
            p.painting = false;
            p.before.clear();
        } else if ((!s.moving.empty() || s.movingSelection) && d->inAction()) {
            d->endAction(false);
        }
        s.down = false;
        s.moving.clear();
        s.movingSelection = false;
    }
    settleWarp();
    if (foreground().document) foregroundReset();
}
}  // namespace
#define BRIDGE_HERE (BRIDGE_PART == 1)
extern "C" {
int oma_action_ready(void);
#if BRIDGE_HERE
int oma_action_ready(void) {
    Document *d = doc();
    return d && !d->inAction() && !oma_progress_active() && !strokeActive() &&
           !sessionLive() && !filterOwner() && oma_text_edit_current() < 0 && !oma_ts_edit_pending();
}
#endif
}
