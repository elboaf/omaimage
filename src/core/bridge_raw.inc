// RAW Smart Objects. The interface decodes and develops (oma_raw_set_developer); the engine
// keeps each RAW layer as an embedded Smart Object whose contents are its develop, written as a
// PSD so PSD opens it as it is, with a private layer block (omRw: "OR01", the RAW's path, its
// fingerprint and the develop settings, NUL ended, padded) so OmaImage reopens it as that RAW.
// Included after bridge_smart.inc.

namespace bridge {

struct RawDeveloper {
    OmaRawAcceptsFunc accepts = nullptr;
    OmaRawOpenFunc open = nullptr;
    OmaRawReadFunc read = nullptr;
    OmaRawCloseFunc close = nullptr;
    void *user = nullptr;
};
inline RawDeveloper &rawDeveloper() {
    static RawDeveloper d;
    return d;
}

struct RawLink { std::string path, print, settings; };

// The layer's RAW link, from its omRw block. False when it has none (or a damaged one).
inline bool rawLinkOf(const Layer &l, RawLink *out) {
    if (!l.psd || !l.smart) return false;
    for (const auto &b : l.psd->blocks) {
        if (b.key != "omRw" || b.data.size() < 7 || std::memcmp(b.data.data(), "OR01", 4)) continue;
        std::vector<std::string> fields;
        std::size_t at = 4;
        while (fields.size() < 3 && at < b.data.size()) {
            const auto end = std::find(b.data.begin() + long(at), b.data.end(), uint8_t(0));
            if (end == b.data.end()) return false;
            fields.emplace_back(b.data.begin() + long(at), end);
            at = std::size_t(end - b.data.begin()) + 1;
        }
        // Tagged blocks are padded to four bytes.
        if (fields.size() != 3 || std::any_of(b.data.begin() + long(at), b.data.end(), [](uint8_t c) { return c != 0; })) return false;
        if (fields[0].empty() || fields[0][0] != '/' || fields[1].size() != 64) return false;
        if (out) *out = {fields[0], fields[1], fields[2]};
        return true;
    }
    return false;
}
inline std::string rawPathOf(const Layer &l) {
    RawLink link;
    return rawLinkOf(l, &link) ? link.path : std::string();
}
inline std::string rawPrintOf(const Layer &l) {
    RawLink link;
    return rawLinkOf(l, &link) ? link.print : std::string();
}

inline std::vector<uint8_t> rawBlock(const RawLink &link) {
    std::vector<uint8_t> data{'O', 'R', '0', '1'};
    for (const std::string *f : {&link.path, &link.print, &link.settings}) {
        data.insert(data.end(), f->begin(), f->end());
        data.push_back(0);
    }
    while (data.size() % 4) data.push_back(0);
    return data;
}

// The RAW developed with these settings: linear Rec.709 RGBA rows from the interface.
inline bool developRaw(const std::string &path, const std::string &settings, std::vector<float> &rgba, int &width, int &height, std::string &error) {
    const RawDeveloper &dev = rawDeveloper();
    if (!dev.accepts || !dev.open || !dev.read || !dev.close) {
        error = "RAW files cannot be developed here.";
        return false;
    }
    if (!dev.accepts(path.c_str(), dev.user)) {
        error = "This is not a camera RAW file this can develop.";
        return false;
    }
    char message[512] = "";
    width = height = 0;
    void *source = dev.open(path.c_str(), settings.c_str(), &width, &height, message, int(sizeof message), dev.user);
    if (!source || width < 1 || height < 1 || width > 100000 || height > 100000 || uint64_t(width) * height > 268435456) {
        if (source) dev.close(source, dev.user);
        error = *message ? message : "The camera RAW file cannot be developed.";
        return false;
    }
    rgba.assign(std::size_t(width) * std::size_t(height) * 4, 0.f);
    const int band = 64;
    bool ok = true;
    for (int y = 0; y < height && ok; y += band)
        ok = dev.read(source, y, std::min(band, height - y), rgba.data() + std::size_t(y) * std::size_t(width) * 4, dev.user) == 0;
    dev.close(source, dev.user);
    if (!ok) error = "The camera RAW file could not be read to the end.";
    return ok;
}

// The develop as the Smart Object's contents: a one-layer PSD (16-bit, 32-bit for a 32-bit image),
// in linear light with its profile, as PSD opens it.
inline bool developedContents(const std::vector<float> &rgba, int width, int height, double resolution, int depth, std::vector<uint8_t> &bytes) {
    DocumentState st;
    st.width = width;
    st.height = height;
    st.xResolution = st.yResolution = resolution;
    auto layer = std::make_shared<Layer>();
    layer->id = 1;
    layer->name = "Layer 0";
    layer->pixels = Surface(width, height);
    layer->pixels.write({0, 0, width, height}, rgba.data());
    st.layers.push_back(std::move(layer));
#if defined(_WIN32)
    // A writable temp directory without a hard-coded path.
    const char *temp = getenv("TEMP");
    std::string nameBuffer = std::string(temp && *temp ? temp : ".") + "/oma-raw-XXXXXX";
    char *name = nameBuffer.data();
#else
    char name[] = "/tmp/oma-raw-XXXXXX";
#endif
    const int fd = mkstemp(name);
    if (fd < 0) return false;
    close(fd);
    PsdWriteOptions options;
    options.depth = depth == 32 ? 32 : 16;
    std::string error;
    const bool ok = writePsd(st, name, options, &error) && readFile(name, &bytes);
    unlink(name);
    return ok && !bytes.empty();
}

// A public integer PSD embeds a 16-bit, full-resolution develop. Resample that develop
// through each placement so the saved layer and the reference editor’s later redraw agree.
inline bool prepareRawExport(DocumentState &state, const std::shared_ptr<const ColourEncoding> &target, int bits, std::string &error) {
    if (bits == 32 || !state.smartSources) return true;
    std::map<std::string, std::shared_ptr<const SmartSource>> raws;
    forEachLayer(state, [&](const Layer &layer) {
        if (rawLinkOf(layer, nullptr))
            if (auto source = sourceOf(state, *layer.smart)) raws.emplace(source->id, std::move(source));
    });
    if (raws.empty()) return true;
    DocumentState output = state;
    output.encoding = target;
    output.compositeLevels = bits == 8 ? 255 : 32768;
    for (const auto &[id, original] : raws) {
        const auto pixels = smart::decode(*original, &error);
        if (!pixels) return false;
        std::vector<uint8_t> contents;
        if (!developedContents(pixels->rgba, pixels->width, pixels->height, pixels->resolution, 16, contents)) {
            error = "Cannot embed the 16-bit RAW develop.";
            return false;
        }
        const auto source = psd::embeddedSource(id, original->name, "8BPS", contents);
        if (!source || !redrawPlacements(output, *source, &error)) return false;
        output.smartSources = withSource(output, source, id);
    }
    state.smartSources = std::move(output.smartSources);
    state.layers = std::move(output.layers);
    return true;
}

// A Smart Object layer of a RAW's develop, with its link. Null, with a reason, when it cannot be made.
inline LayerPtr makeRawLayer(int id, const DocumentState &st, const std::string &path, const std::string &settings,
                             std::shared_ptr<SmartSource> *made, std::string &error, std::vector<float> *developed) {
    std::vector<uint8_t> file;
    if (!readFile(path, &file)) {
        error = "The camera RAW file cannot be read.";
        return nullptr;
    }
    std::vector<float> rgba;
    int w = st.width, h = st.height;
    if (developed) rgba.swap(*developed);
    else if (!developRaw(path, settings, rgba, w, h, error)) return nullptr;
    std::vector<uint8_t> contents;
    if (!developedContents(rgba, w, h, st.xResolution, psdDepth(st), contents)) {
        error = "The developed RAW could not be kept.";
        return nullptr;
    }
    auto source = psd::embeddedSource(psd::newSmartId(), stemOf(path) + ".psd", "8BPS", contents);
    const auto decoded = source ? smart::decode(*source, &error) : nullptr;
    LayerPtr layer = decoded ? smartLayer(st, *source, *decoded, stemOf(path), id) : nullptr;
    if (!layer) {
        if (error.empty()) error = "The developed RAW is too big to draw.";
        return nullptr;
    }
    auto withLink = std::make_shared<Layer>(*layer);
    auto blocks = std::make_shared<PsdLayerSource>(withLink->psd ? *withLink->psd : PsdLayerSource{});
    blocks->blocks.push_back({"omRw", rawBlock({path, fingerprint(file), settings.empty() ? "{}" : settings})});
    withLink->psd = std::move(blocks);
    if (made) *made = source;
    return withLink;
}
inline LayerPtr rawLayer(const DocumentState &st, const std::string &path, const std::string &settings,
                         std::shared_ptr<SmartSource> *made, std::string &error, std::vector<float> *developed = nullptr) {
    const int id = engine().nextItemId++;
    LayerPtr layer;
    OpenWork::run(developed ? OpenWork::Preparing : OpenWork::Developing, [&] {
        layer = makeRawLayer(id, st, path, settings, made, error, developed);
    });
    return layer;
}

// The Smart Object l shows, developed again from the RAW at path with settings: every placement of
// its source redrawn and linked to that RAW, one step named step. Also Replace Contents with a RAW.
inline int redevelop(Document *d, const Layer *l, const std::string &path, const char *settings, const char *step, const std::string &rename) {
    if (!d || !l || !l->smart || !settings) return 1;
    const RawLink link{path, std::string(), settings};
    std::vector<float> rgba;
    int w = 0, h = 0;
    std::string error;
    bool ok = false;
    OpenWork::run(OpenWork::Developing, [&] { ok = developRaw(link.path, settings, rgba, w, h, error); });
    if (!ok) {
        refuse(error);
        return 1;
    }
    std::vector<uint8_t> contents, file;
    DocumentState next = d->state();
    OpenWork::run(OpenWork::Preparing, [&] {
        ok = developedContents(rgba, w, h, next.xResolution, psdDepth(next), contents) && readFile(link.path, &file);
    });
    if (!ok) {
        refuse("The developed RAW could not be kept.");
        return 1;
    }
    const SmartSource *old = nullptr;
    if (next.smartSources)
        for (const auto &s : *next.smartSources)
            if (s->id == l->smart->sourceId) old = s.get();
    if (!old) return 1;
    auto updated = psd::embeddedSource(old->id, rename.empty() ? old->name : rename, "8BPS", contents);
    OpenWork::run(OpenWork::Preparing, [&] {
        ok = updated && redrawPlacements(next, *updated, &error, rename.empty() ? SourceRedraw::Edited : SourceRedraw::Replaced);
    });
    if (!ok) {
        refuse(error.empty() ? "The developed RAW cannot be drawn." : error);
        return 1;
    }
    next.smartSources = withSource(next, updated, old->id);
    const RawLink now{link.path, fingerprint(file), settings};
    std::vector<int> sharing;
    forEachLayer(next, [&](const Layer &layer) {
        if (layer.smart && layer.smart->sourceId == old->id) sharing.push_back(layer.id);
    });
    for (int other : sharing)
        editLayer(next, other, [&](Layer &layer) {
            auto blocks = std::make_shared<PsdLayerSource>(layer.psd ? *layer.psd : PsdLayerSource{});
            blocks->blocks.erase(std::remove_if(blocks->blocks.begin(), blocks->blocks.end(), [](const auto &b) { return b.key == "omRw"; }),
                                 blocks->blocks.end());
            blocks->blocks.push_back({"omRw", rawBlock(now)});
            layer.psd = std::move(blocks);
        });
    d->commit(step, std::move(next));
    notify();
    return 0;
}

// Replace Contents with a camera RAW: developed with the defaults into the layer's source, linked
// to it. -1 when path is not a RAW (an ordinary replace then), else 0 done, 1 refused.
inline int rawReplace(int id, const std::string &path) {
    const RawDeveloper &dev = rawDeveloper();
    if (!dev.accepts || !dev.accepts(path.c_str(), dev.user)) return -1;
    Document *d = doc();
    return redevelop(d, d ? layerById(id) : nullptr, path, "{}", "Replace Contents", stemOf(path) + ".psd");
}

}  // namespace

extern "C" {

void oma_raw_set_developer(OmaRawAcceptsFunc accepts, OmaRawOpenFunc open, OmaRawReadFunc read, OmaRawCloseFunc close, void *user);
#if BRIDGE_HERE
void oma_raw_set_developer(OmaRawAcceptsFunc accepts, OmaRawOpenFunc open, OmaRawReadFunc read, OmaRawCloseFunc close, void *user) {
    rawDeveloper() = {accepts, open, read, close, user};
}
#endif

int oma_layer_is_raw(int id);
#if BRIDGE_HERE
int oma_layer_is_raw(int id) {
    const Layer *l = layerById(id);
    return l && rawLinkOf(*l, nullptr) ? 1 : 0;
}
#endif

const char *oma_raw_settings(int id);
#if BRIDGE_HERE
const char *oma_raw_settings(int id) {
    static thread_local std::string settings;
    RawLink link;
    const Layer *l = layerById(id);
    settings = l && rawLinkOf(*l, &link) ? link.settings : std::string();
    return settings.c_str();
}
#endif

// File > Open of a RAW as a Smart Object: a new image of the develop's size, the RAW its one layer.
int oma_raw_open(const char *path, const char *settings);
#if BRIDGE_HERE
int oma_raw_open(const char *path, const char *settings) {
    Engine &e = engine();
    if (!e.started || !path || !*path) return 1;
    std::vector<float> probe;
    int w = 0, h = 0;
    std::string error;
    bool ok = false;
    OpenWork::run(OpenWork::Developing, [&] {
        ok = developRaw(path, settings ? settings : "{}", probe, w, h, error);
    });
    if (!ok) {
        refuse(error);
        return 1;
    }
    // Reuse the pixels that determined the new document dimensions.
    DocumentState st;
    st.width = w;
    st.height = h;
    std::shared_ptr<SmartSource> source;
    LayerPtr layer = rawLayer(st, path, settings ? settings : "{}", &source, error, &probe);
    if (!layer) {
        refuse(error);
        return 1;
    }
    st.smartSources = withSource(st, source, source->id);
    st.selected = {layer->id};
    st.layers.push_back(std::move(layer));
    auto document = std::make_unique<Document>(e.nextDocumentId++, w, h, 72);
    document->limitHistory(e.historyStates);
    // Named after the RAW, but a fresh develop is unsaved work with no file of its own: Save asks
    // where after RAW opens a file.
    document->path = path;
    document->untitled = true;
    document->replaceQuietly(std::move(st));
    document->markNeverSaved();
    document->invalidateAll();
    if (OpenWork::active()) OpenWork::run(OpenWork::Composing, [&] { document->composite(); });
    e.documents.push_back(std::move(document));
    e.current = int(e.documents.size()) - 1;
    notifyWhole();
    if (e.handlers.resized) e.handlers.resized(e.handlers.resizedData);
    return 0;
}
#endif

// File > Place of a RAW: a Smart Object above the selected layer, one step.
int oma_raw_place(const char *path, const char *settings);
#if BRIDGE_HERE
int oma_raw_place(const char *path, const char *settings) {
    Document *d = doc();
    if (!d || !path || !*path || strokeActive()) return -1;
    DocumentState next = d->state();
    std::shared_ptr<SmartSource> source;
    std::string error;
    LayerPtr layer = rawLayer(next, path, settings ? settings : "{}", &source, error);
    if (!layer) {
        refuse(error);
        return -1;
    }
    next.smartSources = withSource(next, source, source->id);
    int parent = -1, index = 0;
    if (!next.selected.empty() && ownerList(next, next.selected.front(), &index)) parent = parentOf(next, next.selected.front());
    const int created = layer->id;
    insertLayer(next, std::move(layer), parent, index);
    next.selected = {created};
    d->commit("Place Embedded", std::move(next));
    notify();
    return created;
}
#endif

// New develop settings for a RAW layer: every placement of its contents developed again, one step.
int oma_raw_update(int id, const char *settings);
#if BRIDGE_HERE
int oma_raw_update(int id, const char *settings) {
    Document *d = doc();
    const Layer *l = d ? layerById(id) : nullptr;
    RawLink link;
    if (!l || !rawLinkOf(*l, &link) || !settings) return 1;
    return redevelop(d, l, link.path, settings, "RAW", std::string());
}
#endif

}  // extern "C"
