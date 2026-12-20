// Smart Objects: layers that show a source (an embedded or linked file) through a placement.
// Included by bridge_core.cpp after bridge_recovery.inc.

#pragma weak oma_doc_open

// oma_mtime_seconds arrives from bridge_core.cpp (port/stattime.h).
namespace bridge {

std::string rawPathOf(const Layer &l);    // bridge_raw.inc
std::string rawPrintOf(const Layer &l);   // bridge_raw.inc: the fingerprint it was developed from
int rawReplace(int id, const std::string &path);   // bridge_raw.inc: Replace Contents with a camera RAW

// The source a placement shows, in the document's table; null when it is not there.
inline std::shared_ptr<const SmartSource> sourceOf(const DocumentState &state, const SmartPlacement &placement) {
    if (!state.smartSources) return nullptr;
    for (const auto &s : *state.smartSources)
        if (s && s->id == placement.sourceId) return s;
    return nullptr;
}

// The placement's affine map from source pixels to the document, from three of its corners.
inline void placementMatrix(const SmartPlacement &p, double m[6]) {
    const double *q = p.quad;
    m[0] = (q[2] - q[0]) / p.width;
    m[1] = (q[6] - q[0]) / p.height;
    m[2] = q[0];
    m[3] = (q[3] - q[1]) / p.width;
    m[4] = (q[7] - q[1]) / p.height;
    m[5] = q[1];
}

// A file's four-character Smart Object type from its signature.
inline std::string fileType(const std::vector<uint8_t> &b) {
    const auto starts = [&](const char *magic, std::size_t n) { return b.size() >= n && !std::memcmp(b.data(), magic, n); };
    if (starts("8BPS", 4)) return "8BPS";
    if (starts("\x89PNG", 4)) return "png ";
    if (starts("\xff\xd8", 2)) return "JPEG";
    if (starts("II*\0", 4) || starts("MM\0*", 4)) return "TIFF";
    if (starts("\x76\x2f\x31\x01", 4)) return "EXR ";
    return "    ";
}
inline std::string fingerprint(const std::vector<uint8_t> &bytes) { return sha256Hex(bytes.data(), bytes.size()); }

// Every placement of source id in state drawn again from source. False when one cannot be.
inline bool redrawPlacements(DocumentState &state, const SmartSource &source, std::string *error, SourceRedraw why) {
    const auto decoded = smart::decode(source, error, false, nativecolour::assumption(state));
    if (!decoded) return false;
    std::vector<int> ids;
    forEachLayer(state, [&](const Layer &layer) {
        if (layer.smart && layer.smart->sourceId == source.id) ids.push_back(layer.id);
    });
    bool drawn = true;
    for (int id : ids) {
        const Layer *l = findLayer(state, id);
        if (why == SourceRedraw::Edited && (l->smart->width != decoded->width || l->smart->height != decoded->height)) {
            auto placement = std::make_shared<SmartPlacement>(*l->smart);
            if (!smart::resizeContents(*placement, decoded->width, decoded->height)) {
                if (error) *error = "The resized contents would extend beyond the placement's perspective.";
                return false;
            }
            editLayer(state, id, [&](Layer &layer) { layer.smart = placement; });
            l = findLayer(state, id);
        }
        // A filtered object: its unfiltered render is the new contents drawn, its filters run again.
        if (l && l->smart && l->smart->filters && !(l->smart->warped && !l->smart->drawableWarp())) {
            Surface pixels;
            int x = 0, y = 0;
            if (!smart::render(*decoded, *l->smart, *state.encoding, state.compositeLevels, &pixels, &x, &y)) {
                drawn = false;
                continue;
            }
            auto stack = std::make_shared<SmartFilterStack>(*l->smart->filters);
            auto rgba = std::make_shared<std::vector<float>>(std::size_t(pixels.width()) * pixels.height() * 4);
            if (!rgba->empty()) pixels.read({0, 0, pixels.width(), pixels.height()}, rgba->data());
            stack->unfiltered = std::move(rgba);
            stack->unfilteredRect = {x, y, pixels.width(), pixels.height()};
            stack->cacheEdited = true;
            if (!restack(state, id, stack, error)) drawn = false;
            continue;
        }
        editLayer(state, id, [&](Layer &layer) {
            Surface pixels;
            int x = 0, y = 0;
            // A warp or Smart Filters not drawn here: drawn plainly, the object would lose them.
            if ((layer.smart->warped && !layer.smart->drawableWarp()) || layer.smart->filtered) {
                if (error) *error = "A warped or filtered Smart Object of this source cannot be drawn yet.";
                drawn = false;
                return;
            }
            if (!smart::render(*decoded, *layer.smart, *state.encoding, state.compositeLevels, &pixels, &x, &y)) {
                drawn = false;
                return;
            }
            // An unscaled native document has its original process separations. Keep
            // them even if several CMYK mixtures project to the same on-screen RGB.
            if (nativecolour::projected(layer) && state.psd && decoded->nativeMode == state.psd->mode &&
                decoded->nativeDepth == state.psd->depth && decoded->nativePlanes.width() == pixels.width() &&
                decoded->nativePlanes.height() == pixels.height()) {
                const double right = x + decoded->width, bottom = y + decoded->height;
                const double q[8] = {double(x), double(y), right, double(y), right, bottom, double(x), bottom};
                if (std::equal(q, q + 8, layer.smart->quad) && std::equal(q, q + 8, layer.smart->nonAffine)) {
                    auto saved = std::make_shared<PsdLayerSource>(*layer.psd);
                    saved->pixels = pixels;
                    saved->pixelsX = x;
                    saved->pixelsY = y;
                    saved->native = decoded->nativePlanes;
                    saved->channels.erase(std::remove_if(saved->channels.begin(), saved->channels.end(),
                        [](const auto &channel) { return channel.id >= -1; }), saved->channels.end());
                    layer.psd = std::move(saved);
                }
            } else if (why == SourceRedraw::Opened && nativecolour::projected(layer) &&
                       x == layer.psd->pixelsX && y == layer.psd->pixelsY &&
                       pixels.width() == layer.psd->native.width() && pixels.height() == layer.psd->native.height()) {
                // A working PSD saved the placement's separations alongside its RGB
                // contents. Pair them again on open: decoding CMYK through RGB alone
                // cannot recover the exact working colours. Replacing or editing the
                // source must compare against this baseline, never reset it.
                auto saved = std::make_shared<PsdLayerSource>(*layer.psd);
                saved->pixels = pixels;
                layer.psd = std::move(saved);
            }
            layer.pixels = std::move(pixels);
            layer.x = x;
            layer.y = y;
            layer.effectShape.reset();
        });
    }
    return drawn;
}
// PSD interprets 32-bit RGB as linear and rejects some ordinary blend
// modes at that depth. The RGB editing view of an 8/16-bit native source uses
// encoded float for exact working edits. Give public PSDs its layered 16-bit
// counterpart; the original native file inside and unrelated sources stay intact.
inline bool prepareNativeContentsExport(DocumentState &state, std::string &error) {
    if (!state.smartSources) return true;
    std::vector<std::string> projected;
    forEachLayer(state, [&](const Layer &l) { if (nativecolour::projected(l)) projected.push_back(l.smart->sourceId); });
    if (projected.empty()) return true;
    auto table = std::make_shared<SmartSources>(*state.smartSources);
    for (auto &s : *table) {
        if (!s || s->kind != "liFD" || std::find(projected.begin(), projected.end(), s->id) == projected.end()) continue;
        const uint8_t *bytes = s->data();
        if (!bytes || s->dataSize < 26 || std::memcmp(bytes, "8BPS", 4) || bytes[23] != 32 || bytes[25] != psd::kRGB) continue;
        struct Scratch {
            std::string path = privateFile(g_get_tmp_dir());
            ~Scratch() { if (!path.empty()) std::remove(path.c_str()); }
        } scratch;
        DocumentState child;
        int next = 1;
        if (scratch.path.empty() || !g_file_set_contents(scratch.path.c_str(), reinterpret_cast<const char *>(bytes), s->dataSize, nullptr)) {
            error = "Cannot prepare the embedded RGB contents for PSD export.";
            return false;
        }
        if (!importPsd(scratch.path, child, nullptr, [&] { return next++; }, &error)) return false;
        bool generated = false;
        std::shared_ptr<const SmartSource> legacyOriginal;
        forEachLayer(child, [&](const Layer &l) {
            if (!l.smart || !l.psd) return;
            for (const auto &b : l.psd->blocks) if (b.key == "omNO" && b.data == nativecolour::signature) generated = true;
            // Working masters from before the marker: identify the retained
            // native file inside the specific editing tree created by presentNative.
            if (!generated && !l.visible && child.layers.size() == 2 && child.layers[1]->isGroup && !child.layers[1]->visible) {
                const auto original = sourceOf(child, *l.smart);
                if (!original || original->kind != "liFD" || !original->data() || original->dataSize < 26 ||
                    std::memcmp(original->data(), "8BPS", 4)) return;
                const int mode = original->data()[25];
                const std::string model = mode == psd::kCMYK ? "CMYK" : mode == psd::kLab ? "Lab" : "";
                generated = !model.empty() && l.name == "Original " + model + " source" &&
                    (child.layers[0]->name == "PSD " + model + " appearance" ||
                     child.layers[0]->name == "Photoshop " + model + " appearance") &&  // legacy unmarked master
                    child.layers[1]->name == model + " layers — RGB approximations";
                if (generated) legacyOriginal = original;
            }
        });
        if (!generated) continue;
        if (legacyOriginal && state.psd && state.psd->mode == legacyOriginal->data()[25]) {
            // Earlier working files cached an RGB-to-ink conversion even where
            // only alpha changed. Recover the comparison baseline from the embedded
            // original. The writer reuses it only at pixels whose RGB still matches.
            DocumentState originalView = state;
            std::vector<int> ids;
            forEachLayer(state, [&](const Layer &l) {
                if (nativecolour::projected(l) && l.smart->sourceId == s->id && !l.smart->filtered && !l.smart->warped) ids.push_back(l.id);
            });
            for (int id : ids) editLayer(originalView, id, [&](Layer &l) {
                auto p = std::make_shared<SmartPlacement>(*l.smart);
                p->sourceId = legacyOriginal->id;
                l.smart = std::move(p);
            });
            if (!ids.empty()) {
                if (!redrawPlacements(originalView, *legacyOriginal, &error)) return false;
                for (int id : ids) {
                    const auto baseline = findLayer(originalView, id)->psd;
                    if (baseline != findLayer(state, id)->psd) editLayer(state, id, [&](Layer &l) { l.psd = baseline; });
                }
            }
        }
        PsdWriteOptions opts;
        opts.depth = 16;
        opts.publicExport = true;
        std::vector<uint8_t> payload;
        if (!writePsd(child, scratch.path, opts, &error)) return false;
        if (!readFile(scratch.path, &payload) || !(s = psd::withData(*s, payload, s->name, "8BPS"))) {
            error = "Cannot embed the RGB contents.";
            return false;
        }
    }
    state.smartSources = std::move(table);
    return true;
}
// The table with source in place of the one of the same id, or added.
inline std::shared_ptr<SmartSources> withSource(const DocumentState &state, std::shared_ptr<const SmartSource> source, const std::string &replacing) {
    auto table = state.smartSources ? std::make_shared<SmartSources>(*state.smartSources) : std::make_shared<SmartSources>();
    bool replaced = false;
    for (auto &s : *table)
        if (s && s->id == replacing) {
            s = source;
            replaced = true;
        }
    if (!replaced) table->push_back(std::move(source));
    return table;
}
// A linked source's record for the file now at path (its bytes, for the fingerprint).
inline std::shared_ptr<SmartSource> linkedFor(const std::string &id, const std::string &path, std::vector<uint8_t> *bytes) {
    if (!readFile(path, bytes)) return nullptr;
    struct stat st;
    const double modified = stat(path.c_str(), &st) == 0 ? double(st.st_mtime) : 0;
    gchar *absolute = g_canonicalize_filename(path.c_str(), nullptr);
    auto s = psd::linkedSource(id, absolute, fileType(*bytes), bytes->size(), modified);
    if (s) s->path = absolute;
    g_free(absolute);
    return s;
}
// A Smart Object layer for a new placement of source.
inline LayerPtr smartLayer(const DocumentState &state, const SmartSource &source, const smart::Decoded &decoded,
                           const std::string &name, int reservedId = 0) {
    auto placement = std::make_shared<SmartPlacement>();
    placement->sourceId = source.id;
    placement->placementId = psd::newSmartId();
    placement->width = decoded.width;
    placement->height = decoded.height;
    placement->resolution = decoded.resolution;
    // Centred, at its own size.
    const double x0 = (state.width - decoded.width) / 2, y0 = (state.height - decoded.height) / 2;
    const double corners[8] = {x0, y0, x0 + decoded.width, y0, x0 + decoded.width, y0 + decoded.height, x0, y0 + decoded.height};
    std::copy(corners, corners + 8, placement->quad);
    std::copy(corners, corners + 8, placement->nonAffine);
    auto layer = std::make_shared<Layer>();
    layer->id = reservedId ? reservedId : engine().nextItemId++;
    layer->name = name;
    layer->smart = placement;
    auto psd = std::make_shared<PsdLayerSource>();
    psd->flags = 8;
    psd->blocks.push_back({"SoLd", psd::placementBlock(*placement)});
    layer->psd = psd;
    int x = 0, y = 0;
    if (!smart::render(decoded, *placement, *state.encoding, state.compositeLevels, &layer->pixels, &x, &y)) return nullptr;
    layer->x = x;
    layer->y = y;
    return layer;
}
inline std::string stemOf(const std::string &path) {
    std::string name = path.substr(path.rfind('/') == std::string::npos ? 0 : path.rfind('/') + 1);
    if (const std::size_t dot = name.rfind('.'); dot != std::string::npos && dot > 0) name.resize(dot);
    return name;
}
// The layer's source in the current document, with its layer; null when it is not a Smart Object.
inline std::shared_ptr<const SmartSource> smartSourceOf(int id, const Layer **layer) {
    const Layer *l = layerById(id);
    if (layer) *layer = l;
    return l && l->smart && doc() ? sourceOf(doc()->state(), *l->smart) : nullptr;
}

// A camera RAW's file is its link, as a linked Smart Object's is: current while its bytes are the
// ones it was developed from, modified when they changed, missing when it is gone. Remembered per
// document, and read again only when the links are polled.
inline int rawLinkStatus(Document &d, const Layer &l, bool recheck) {
    const std::string path = rawPathOf(l), print = rawPrintOf(l), key = "raw:" + path + "#" + print;
    if (!recheck)
        if (const auto known = d.linkStatus.find(key); known != d.linkStatus.end()) return known->second;
    std::vector<uint8_t> file;
    const int status = !readFile(path, &file) ? OMA_SMART_LINK_MISSING : fingerprint(file) == print ? OMA_SMART_LINK_CURRENT : OMA_SMART_LINK_MODIFIED;
    d.linkStatus[key] = status;
    return status;
}

}  // namespace

extern "C" {

int oma_layer_is_smart(int id);
#if BRIDGE_HERE
int oma_layer_is_smart(int id) {
    const Layer *l = layerById(id);
    Document *d = doc();
    return l && d && l->smart && !l->isGroup && sourceOf(d->state(), *l->smart) ? 1 : 0;
}
#endif

const char *oma_smart_link_path(int id);
#if BRIDGE_HERE
const char *oma_smart_link_path(int id) {
    static std::string path;
    path.clear();
    const Layer *l = layerById(id);
    if (l && l->smart && doc()) {
        if (auto s = sourceOf(doc()->state(), *l->smart); s && s->kind != "liFD") path = s->path;
        else path = rawPathOf(*l);   // a camera RAW develops again from its file
    }
    return path.c_str();
}
#endif

int oma_smart_link_status(int id);
#if BRIDGE_HERE
int oma_smart_link_status(int id) {
    const Layer *l = layerById(id);
    Document *d = doc();
    if (!l || !l->smart || !d) return OMA_SMART_LINK_ERROR;
    if (!rawPathOf(*l).empty()) return rawLinkStatus(*d, *l, false);
    auto s = sourceOf(d->state(), *l->smart);
    if (!s) return OMA_SMART_LINK_MISSING;
    if (s->kind == "liFD") return OMA_SMART_LINK_EMBEDDED;
    const auto known = d->linkStatus.find(s->id);
    return known == d->linkStatus.end() ? OMA_SMART_LINK_CHECKING : known->second;
}
#endif

// The source's size and its placement, independent of the pixels drawn from it: matrix maps
// source pixels to the document (row major, 3 x 3); x, y is where the placement's bounds start.
char *oma_smart_geometry_json(int id);
#if BRIDGE_HERE
char *oma_smart_geometry_json(int id) {
    const Layer *l = layerById(id);
    if (!l || !l->smart || !doc() || !sourceOf(doc()->state(), *l->smart)) return nullptr;
    const SmartPlacement &p = *l->smart;
    double m[6];
    placementMatrix(p, m);
    double left = p.quad[0], top = p.quad[1];
    for (int i = 2; i < 8; i += 2) {
        left = std::min(left, p.quad[i]);
        top = std::min(top, p.quad[i + 1]);
    }
    std::string json = "{\"matrix\":[";
    const double values[9] = {m[0], m[1], m[2], m[3], m[4], m[5], 0, 0, 1};
    for (int i = 0; i < 9; ++i) {
        if (!std::isfinite(values[i])) return nullptr;
        char number[64];
        std::snprintf(number, sizeof number, "%s%.17g", i ? "," : "", values[i]);
        json += number;
    }
    char rest[160];
    std::snprintf(rest, sizeof rest, "],\"width\":%d,\"height\":%d,\"x\":%d,\"y\":%d,\"interpolation\":2}", int(std::lround(p.width)),
                  int(std::lround(p.height)), int(std::floor(left + 1e-9)), int(std::floor(top + 1e-9)));
    json += rest;
    return strdup(json.c_str());
}
#endif

// Rasterize Layer: the pixels stay, the Smart Object goes.
int oma_smart_rasterize(int id);
#if BRIDGE_HERE
int oma_smart_rasterize(int id) {
    Document *d = doc();
    const Layer *l = layerById(id);
    if (!d || !l || !l->smart || strokeActive()) return -1;
    DocumentState next = d->state();
    editLayer(next, id, [](Layer &layer) {
        layer.smart.reset();
        if (layer.psd) {
            auto source = std::make_shared<PsdLayerSource>(*layer.psd);
            source->blocks.erase(std::remove_if(source->blocks.begin(), source->blocks.end(),
                                                [](const auto &b) { return b.key == "SoLd" || b.key == "SoLE" || b.key == "PlLd"; }),
                                 source->blocks.end());
            layer.psd = std::move(source);
        }
    });
    d->commit("Rasterize Layer", std::move(next));
    notify();
    return id;
}
#endif

// Merge Smart Filters: what the layer shows through its filters and effects becomes its pixels, in
// one step. A Smart Object keeps its filtered render as plain pixels (as Rasterize does); a layer
// style is drawn into them as the reference editor’s Rasterize Layer Style does: Fill folded in, the layer's
// opacity, mode and mask kept as they were. Text, fill and shape layers are rasterized first.
int oma_layer_filter_merge_all(int id);
#if BRIDGE_HERE
int oma_layer_filter_merge_all(int id) {
    Document *d = doc();
    const Layer *l = layerById(id);
    if (!d || !l || l->isAdjustment || l->isGroup || strokeActive()) return 1;
    if (oma_filter_active()) oma_filter_cancel();
    l = layerById(id);
    const bool styled = oma_style_count(id) > 0, filtered = l->smart && l->smart->filtered;
    if (!styled && !filtered) return 1;
    if (styled && !l->smart && (l->text || fillKindOf(l) || l->alphaIsShape)) {
        refuse("Rasterize the layer before merging its effects into it.");
        return 1;
    }
    DocumentState next = d->state();
    if (l->smart)
        editLayer(next, id, [](Layer &layer) {
            layer.smart.reset();
            if (layer.psd) {
                auto source = std::make_shared<PsdLayerSource>(*layer.psd);
                source->blocks.erase(std::remove_if(source->blocks.begin(), source->blocks.end(),
                                                    [](const auto &b) { return b.key == "SoLd" || b.key == "SoLE" || b.key == "PlLd"; }),
                                     source->blocks.end());
                layer.psd = std::move(source);
            }
        });
    if (styled) {
        auto alone = std::make_shared<Layer>(*findLayer(next, id));
        alone->blend = Blend::Normal;
        alone->passThrough = false;
        alone->clipped = false;
        alone->visible = true;
        alone->opacity = 1;
        if (alone->mask) {
            auto mask = std::make_shared<LayerMask>(*alone->mask);
            mask->disabled = true;
            alone->mask = std::move(mask);
        }
        const Rect box = layerExtent(*alone);
        if (box.empty()) return 1;
        Layer holder;
        holder.isGroup = true;
        holder.children = {alone};
        std::vector<float> rgba(std::size_t(box.w) * box.h * 4);
        renderChildren(holder, box, rgba.data());
        editLayer(next, id, [&](Layer &layer) {
            layer.pixels = Surface(box.w, box.h);
            layer.pixels.write({0, 0, box.w, box.h}, rgba.data());
            layer.x = box.x;
            layer.y = box.y;
            layer.fill = 1;
        });
        putEffects(next, id, nullptr);
    }
    d->commit("Merge Smart Filters", std::move(next));
    notifyWhole();
    return 0;
}
#endif

// The generic filter path makes an operation by name and sets nothing; Equalize needs the image's
// histogram first and has its own call (oma_equalize).
int oma_op_needs_construct_object(const char *op);
#if BRIDGE_HERE
int oma_op_needs_construct_object(const char *op) { return op && !std::strcmp(op, "gimp:equalize") ? 1 : 0; }
#endif

// ---- Edit Contents ---------------------------------------------------------------------------

int oma_docs_smart_owner(int index);
#if BRIDGE_HERE
int oma_docs_smart_owner(int index) {
    Document *d = docAt(index);
    if (!d || d->smartKey.empty()) return -1;
    for (const auto &owner : engine().documents) {
        if (owner->id() != d->smartOwner) continue;
        const auto &sources = owner->state().smartSources;
        if (sources)
            for (const auto &s : *sources)
                if (s && s->id == d->smartKey) return owner->id();
    }
    return -1;
}
#endif
const char *oma_docs_smart_key(int index);
#if BRIDGE_HERE
const char *oma_docs_smart_key(int index) {
    Document *d = docAt(index);
    return d ? d->smartKey.c_str() : "";
}
#endif
int oma_docs_smart_bind(int index, int ownerId, const char *key);
#if BRIDGE_HERE
int oma_docs_smart_bind(int index, int ownerId, const char *key) {
    Document *d = docAt(index);
    if (!d || !key || !*key || d->id() == ownerId) return 1;
    Document *owner = nullptr;
    for (const auto &o : engine().documents)
        if (o->id() == ownerId) owner = o.get();
    if (!owner || !owner->state().smartSources) return 1;
    bool found = false;
    for (const auto &s : *owner->state().smartSources) found |= s && s->id == key;
    if (!found) return 1;
    // Never a cycle: the owner must not be contents of this document, however deep.
    for (Document *up = owner; up && !up->smartKey.empty();) {
        if (up->smartOwner == d->id()) return 1;
        Document *next = nullptr;
        for (const auto &o : engine().documents)
            if (o->id() == up->smartOwner) next = o.get();
        up = next;
    }
    d->smartOwner = ownerId;
    d->smartKey = key;
    return 0;
}
#endif

// Opens an embedded source as its own document, bound to this one: its Save publishes the source
// back. Linked files open as themselves.
int oma_smart_edit_contents(int id);
#if BRIDGE_HERE
int oma_smart_edit_contents(int id) {
    Document *parent = doc();
    const Layer *l = layerById(id);
    if (!parent || !l || !l->smart || strokeActive()) return -1;
    // A camera RAW's contents are its develop settings, edited in the developer, never a document.
    if (!rawPathOf(*l).empty()) return -1;
    // A changed source redraws the filters, which needs every one of them here.
    if (l->smart->filters && !drawable(*l->smart->filters)) {
        refuse("A filter on this Smart Object cannot be drawn here, so its contents cannot be edited.");
        return -1;
    }
    const auto source = sourceOf(parent->state(), *l->smart);
    if (!source) return -1;
    Engine &e = engine();
    const int owner = parent->id();
    if (source->kind != "liFD") {
        if (source->path.empty()) return -1;
        for (int i = 0; i < int(e.documents.size()); ++i)
            if (e.documents[std::size_t(i)]->path == source->path && e.documents[std::size_t(i)]->smartKey.empty())
                return oma_docs_select(i) == 0 ? i : -1;
        // The file as it opens on its own: PSDs here, other formats through the interface's reader.
        std::vector<uint8_t> head;
        int opened = 1;
        if (readFile(source->path, &head) && fileType(head) == "8BPS") opened = oma_core_open_psd(source->path.c_str());
        else if (oma_doc_open) opened = oma_doc_open(source->path.c_str());
        else {
            std::string error;
            const auto decoded = smart::decode(*source, &error);
            opened = decoded ? oma_core_adopt_pixels(decoded->rgba.data(), decoded->width, decoded->height, l->smart->resolution,
                                                     source->path.c_str())
                             : 1;
        }
        return opened ? -1 : e.current;
    }
    for (int i = 0; i < int(e.documents.size()); ++i)
        if (e.documents[std::size_t(i)]->smartOwner == owner && e.documents[std::size_t(i)]->smartKey == source->id)
            return oma_docs_select(i) == 0 ? i : -1;
    std::string stem = source->name;
    if (const std::size_t dot = stem.rfind('.'); dot != std::string::npos && dot > 0) stem.resize(dot);
    if (stem.empty()) stem = l->name;
    const std::string name = stem + ".psd";
    int opened = 1;
    if (source->dataSize >= 4 && !std::memcmp(source->data(), "8BPS", 4)) {
        const std::string cached = smart::nativeSourcePath(source->data(), source->dataSize);
        if (!cached.empty()) opened = openPsdView(cached.c_str(), PsdView::Contents, nativecolour::assumption(parent->state()));
        else {
            const std::string file = privateFile(g_get_tmp_dir());
            if (file.empty()) return -1;
            std::FILE *f = std::fopen(file.c_str(), "wb");
            const bool written = f && std::fwrite(source->data(), 1, source->dataSize, f) == source->dataSize;
            if (f) std::fclose(f);
            opened = written ? openPsdView(file.c_str(), PsdView::Contents, nativecolour::assumption(parent->state())) : 1;
            std::remove(file.c_str());
        }
    } else {
        std::string error;
        const auto decoded = smart::decode(*source, &error, true);
        if (!decoded) {
            refuse(error);
            return -1;
        }
        opened = adoptImagePixels(decoded->rgba.data(), decoded->width, decoded->height, l->smart->resolution, name.c_str(),
                                  decoded->sourceEncoding, decoded->depth == 8 ? 255 : decoded->depth == 16 ? 32768 : 0);
    }
    if (opened) return -1;
    Document *contents = doc();
    contents->path = name;
    contents->untitled = false;
    contents->smartOwner = owner;
    contents->smartKey = source->id;
    return e.current;
}
#endif

}  // extern "C"

// The contents' Save: the document written as a PSD becomes its parent's source, and every
// placement of that source draws again, in one parent undo step.
inline bool publishSmartContents(Document &editor) {
    Document *parent = nullptr;
    for (const auto &o : engine().documents)
        if (o->id() == editor.smartOwner) parent = o.get();
    if (!parent || !parent->state().smartSources) {
        refuse("The parent of these contents is no longer open. Save them as a PSD document.");
        return false;
    }
    const SmartSources &sources = *parent->state().smartSources;
    std::size_t at = sources.size();
    for (std::size_t i = 0; i < sources.size(); ++i)
        if (sources[i] && sources[i]->id == editor.smartKey) at = i;
    if (at == sources.size()) {
        refuse("The parent no longer holds these contents. Save them as a PSD document.");
        return false;
    }
    const std::string file = privateFile(g_get_tmp_dir());
    std::vector<uint8_t> bytes;
    std::string error;
    PsdWriteOptions options;
    const bool written = !file.empty() && writePsd(editor.state(), file, options, &error) && readFile(file, &bytes);
    if (!file.empty()) std::remove(file.c_str());
    if (!written) {
        refuse("Cannot save the contents: " + (error.empty() ? std::string("the source could not be written.") : error));
        return false;
    }
    std::string name = sources[at]->name;
    if (const std::size_t dot = name.rfind('.'); dot != std::string::npos && dot > 0) name.resize(dot);
    auto updated = psd::withData(*sources[at], bytes, (name.empty() ? std::string("contents") : name) + ".psd", "8BPS");
    if (!updated) {
        refuse("These contents cannot be saved into their parent.");
        return false;
    }
    DocumentState next = parent->state();
    auto table = std::make_shared<SmartSources>(sources);
    (*table)[at] = updated;
    next.smartSources = table;
    if (!redrawPlacements(next, *updated, &error, SourceRedraw::Edited)) {
        refuse(error.empty() ? "A placement of these contents cannot be drawn." : error);
        return false;
    }
    parent->commit("Edit Smart Object Contents", std::move(next));
    parent->invalidateAll();
    editor.markSaved();
    editor.recovered = false;   // saved into its parent: no longer only a recovery copy
    notifyWhole();
    return true;
}

// ---- Placing, copies and links -----------------------------------------------------------------

extern "C" {

// File > Place Embedded / Place Linked: the file as a Smart Object centred at its own size.
int oma_smart_place(const char *path, int linked);
#if BRIDGE_HERE
int oma_smart_place(const char *path, int linked) {
    Document *d = doc();
    if (!d || !path || !*path || strokeActive()) return -1;
    std::vector<uint8_t> bytes;
    const std::string id = psd::newSmartId();
    std::shared_ptr<SmartSource> source;
    if (linked) {
        source = linkedFor(id, path, &bytes);
        if (source) source->drawnPrint = fingerprint(bytes);
    } else if (readFile(path, &bytes)) {
        std::string name = path;
        name = name.substr(name.rfind('/') == std::string::npos ? 0 : name.rfind('/') + 1);
        source = psd::embeddedSource(id, name, fileType(bytes), bytes);
    }
    if (!source) {
        refuse("The file cannot be placed.");
        return -1;
    }
    std::string error;
    const auto decoded = smart::decode(*source, &error);
    if (!decoded) {
        refuse(error.empty() ? "The file cannot be placed." : error);
        return -1;
    }
    DocumentState next = d->state();
    LayerPtr layer = smartLayer(next, *source, *decoded, stemOf(path));
    if (!layer) {
        refuse("The placed file is too big to draw.");
        return -1;
    }
    next.smartSources = withSource(next, source, source->id);
    int parent = -1, index = 0;
    if (!next.selected.empty() && ownerList(next, next.selected.front(), &index)) parent = parentOf(next, next.selected.front());
    const int created = layer->id;
    insertLayer(next, layer, parent, index);
    next.selected = {created};
    d->commit(linked ? "Place Linked" : "Place Embedded", std::move(next));
    if (linked) {
        d->linkFingerprint[id] = d->linkSeen[id] = fingerprint(bytes);
        d->linkStatus[id] = OMA_SMART_LINK_CURRENT;
    }
    notify();
    return created;
}
#endif

// New Smart Object via Copy: the same contents as an independent source.
int oma_smart_new_copy(int id);
#if BRIDGE_HERE
int oma_smart_new_copy(int id) {
    Document *d = doc();
    const Layer *l = nullptr;
    const auto source = smartSourceOf(id, &l);
    if (!d || !source || strokeActive()) return -1;
    const std::string fresh = psd::newSmartId();
    auto copied = psd::withId(*source, fresh);
    if (!copied) return -1;
    copied->drawnPrint = source->drawnPrint;
    DocumentState next = d->state();
    auto layer = std::make_shared<Layer>(*l);
    layer->id = engine().nextItemId++;
    layer->name = l->name + " copy";
    auto placement = std::make_shared<SmartPlacement>(*l->smart);
    placement->sourceId = fresh;
    placement->placementId = psd::newSmartId();
    layer->smart = placement;
    auto table = std::make_shared<SmartSources>(next.smartSources ? *next.smartSources : SmartSources{});
    table->push_back(copied);
    next.smartSources = table;
    int index = 0;
    ownerList(next, id, &index);
    const int created = layer->id;
    insertLayer(next, layer, parentOf(next, id), index);
    next.selected = {created};
    d->commit("New Smart Object via Copy", std::move(next));
    if (d->linkStatus.count(source->id)) {
        d->linkStatus[fresh] = d->linkStatus[source->id];
        d->linkFingerprint[fresh] = d->linkFingerprint[source->id];
        if (d->linkSeen.count(source->id)) d->linkSeen[fresh] = d->linkSeen[source->id];
    }
    notify();
    return created;
}
#endif

// Embed Linked: the file's bytes go into the document, for this object alone.
int oma_smart_embed(int id);
#if BRIDGE_HERE
int oma_smart_embed(int id) {
    Document *d = doc();
    const Layer *l = nullptr;
    const auto source = smartSourceOf(id, &l);
    if (!d || !source || source->kind != "liFE" || strokeActive()) return 1;
    std::vector<uint8_t> bytes;
    if (!readFile(source->path, &bytes)) {
        refuse("The linked file cannot be found, so it cannot be embedded.");
        return 1;
    }
    auto embedded = psd::embeddedSource(psd::newSmartId(), source->name.empty() ? stemOf(source->path) : source->name, fileType(bytes), bytes);
    if (!embedded) return 1;
    std::string error;
    DocumentState next = d->state();
    editLayer(next, id, [&](Layer &layer) {
        auto placement = std::make_shared<SmartPlacement>(*layer.smart);
        placement->sourceId = embedded->id;
        layer.smart = placement;
    });
    auto table = std::make_shared<SmartSources>(*next.smartSources);
    table->push_back(embedded);
    next.smartSources = table;
    // Its pixels as the file draws now: an embedded object shows its own bytes.
    if (!redrawPlacements(next, *embedded, &error)) {
        refuse(error.empty() ? "The linked file cannot be drawn." : error);
        return 1;
    }
    d->commit("Embed Linked", std::move(next));
    notify();
    return 0;
}
#endif

// Relink to File (linked) or Replace Contents (embedded): every object sharing the source shows
// the new file, keeping its transform.
int oma_smart_replace(int id, const char *path);
#if BRIDGE_HERE
int oma_smart_replace(int id, const char *path) {
    Document *d = doc();
    const Layer *l = nullptr;
    const auto source = smartSourceOf(id, &l);
    if (!d || !source || !path || !*path || strokeActive()) return 1;
    if (source->kind != "liFE")
        if (const int raw = rawReplace(id, path); raw >= 0) return raw;
    std::vector<uint8_t> bytes;
    std::shared_ptr<SmartSource> replaced;
    if (source->kind == "liFE") {
        replaced = linkedFor(source->id, path, &bytes);
        if (replaced) replaced->drawnPrint = fingerprint(bytes);
    } else if (readFile(path, &bytes)) {
        std::string name = path;
        name = name.substr(name.rfind('/') == std::string::npos ? 0 : name.rfind('/') + 1);
        replaced = psd::embeddedSource(source->id, name, fileType(bytes), bytes);
    }
    if (!replaced) {
        refuse("The file cannot be read.");
        return 1;
    }
    std::string error;
    DocumentState next = d->state();
    next.smartSources = withSource(next, replaced, source->id);
    if (!redrawPlacements(next, *replaced, &error)) {
        refuse(error.empty() ? "The file cannot be drawn." : error);
        return 1;
    }
    // Ordinary contents end a RAW's link: the placements are ordinary Smart Objects now.
    std::vector<int> sharing;
    forEachLayer(next, [&](const Layer &layer) {
        if (layer.smart && layer.smart->sourceId == source->id && layer.psd) sharing.push_back(layer.id);
    });
    for (int other : sharing)
        editLayer(next, other, [](Layer &layer) {
            auto blocks = std::make_shared<PsdLayerSource>(*layer.psd);
            blocks->blocks.erase(std::remove_if(blocks->blocks.begin(), blocks->blocks.end(), [](const auto &b) { return b.key == "omRw"; }),
                                 blocks->blocks.end());
            layer.psd = std::move(blocks);
        });
    d->commit(source->kind == "liFE" ? "Relink to File" : "Replace Contents", std::move(next));
    if (source->kind == "liFE") {
        d->linkFingerprint[source->id] = d->linkSeen[source->id] = fingerprint(bytes);
        d->linkStatus[source->id] = OMA_SMART_LINK_CURRENT;
    }
    notify();
    return 0;
}
#endif

}  // extern "C"

namespace bridge {
// Linked sources of d drawn again from their files where those changed (or all, when every);
// one undo step. An automatic update draws a file's version once: undone, it stays undone until
// the file changes again. The number of sources whose status or drawing changed.
inline bool hasFilterSession(const Document &d);   // bridge_filters.inc

// Whether something open on the document holds its state: a history step under way (a stroke, a
// transform, the Layer Style or fill dialog, type being edited), a filter preview, a warp shown.
// A redraw committed now would be folded into that session, or thrown away when it ends.
inline bool documentHeld(const Document &d) {
    return d.inAction() || hasFilterSession(d) || warpSession().document == &d ||
           (transformSession().active && transformSession().documentId == d.id());
}

// The linked file's fingerprint for the once-a-second check. The file is read and hashed only
// when its size or time changed, or when it was written so recently that the clock's grain could
// hide a second write. False when it cannot be read.
inline bool linkPrint(Document &d, const SmartSource &s, std::string &print) {
    struct stat st;
    if (::stat(s.path.c_str(), &st) != 0) {
        d.linkStamp.erase(s.id);
        return false;
    }
    Document::LinkStamp &stamp = d.linkStamp[s.id];
    const bool settled = std::time(nullptr) - oma_mtime_seconds(&st) > 2;
    if (settled && !stamp.print.empty() && stamp.size == (long long)st.st_size && stamp.seconds == (long long)oma_mtime_seconds(&st) &&
        stamp.nanoseconds == (long long)oma_mtime_nanoseconds(&st)) {
        print = stamp.print;
        return true;
    }
    std::vector<uint8_t> bytes;
    if (!readFile(s.path, &bytes)) {
        d.linkStamp.erase(s.id);
        return false;
    }
    print = fingerprint(bytes);
    stamp = {(long long)st.st_size, (long long)oma_mtime_seconds(&st), (long long)oma_mtime_nanoseconds(&st), print};
    return true;
}

inline int updateLinks(Document &d, bool redraw, bool every, const std::string &only, bool automatic = false) {
    if (!d.state().smartSources) return 0;
    // An automatic update waits for the session to end; the file is looked at again then.
    if (automatic && documentHeld(d)) redraw = false;
    DocumentState next = d.state();
    int changed = 0;
    bool drew = false;
    for (const auto &s : *d.state().smartSources) {
        if (!s || s->kind != "liFE" || (!only.empty() && s->id != only)) continue;
        std::vector<uint8_t> bytes;
        int status = OMA_SMART_LINK_MISSING;
        std::string print;
        if (automatic ? linkPrint(d, *s, print) : readFile(s->path, &bytes)) {
            if (!automatic) print = fingerprint(bytes);
            if (!d.linkFingerprint.count(s->id)) d.linkFingerprint[s->id] = print;   // first sight: what is drawn
            const std::string &drawn = s->drawnPrint.empty() ? d.linkFingerprint[s->id] : s->drawnPrint;
            status = drawn == print ? OMA_SMART_LINK_CURRENT : OMA_SMART_LINK_MODIFIED;
        }
        bool draw = redraw && status != OMA_SMART_LINK_MISSING && (every || status == OMA_SMART_LINK_MODIFIED);
        if (draw && automatic) {
            const auto seen = d.linkSeen.find(s->id);
            draw = seen == d.linkSeen.end() || seen->second != print;
            d.linkSeen[s->id] = print;
        }
        if (draw) {
            std::string error;
            auto updated = std::make_shared<SmartSource>(*s);
            updated->drawnPrint = print;
            if (redrawPlacements(next, *updated, &error)) {
                drew = true;
                next.smartSources = withSource(next, updated, s->id);
                status = OMA_SMART_LINK_CURRENT;
            } else {
                status = OMA_SMART_LINK_ERROR;
            }
        }
        if (d.linkStatus[s->id] != status) ++changed;
        d.linkStatus[s->id] = status;
    }
    if (drew) {
        d.commit("Update Modified Content", std::move(next));
        d.invalidateAll();
        ++changed;
    }
    return changed;
}
}  // namespace

extern "C" {

// Update Modified Content for the selected object (PSD draws it from its file again).
int oma_smart_refresh(int id);
#if BRIDGE_HERE
int oma_smart_refresh(int id) {
    Document *d = doc();
    const Layer *l = nullptr;
    const auto source = smartSourceOf(id, &l);
    if (!d || !source) return 1;
    if (source->kind != "liFE") return 0;
    std::vector<uint8_t> bytes;
    if (!readFile(source->path, &bytes)) {
        d->linkStatus[source->id] = OMA_SMART_LINK_MISSING;
        refuse("The linked file cannot be found.");
        return 1;
    }
    updateLinks(*d, true, true, source->id);
    notify();
    return d->linkStatus[source->id] == OMA_SMART_LINK_CURRENT ? 0 : 1;
}
#endif

// Update All Modified Content: every changed linked file in this document, one step; missing
// files keep their last drawing.
int oma_smart_refresh_all(void);
#if BRIDGE_HERE
int oma_smart_refresh_all(void) {
    Document *d = doc();
    if (!d) return 1;
    updateLinks(*d, true, false, {});
    notify();
    return 0;
}
#endif

// Every open document's linked files looked at; update draws the changed ones again.
int oma_smart_poll_links(int update);
#if BRIDGE_HERE
int oma_smart_poll_links(int update) {
    int changed = 0;
    for (auto &d : engine().documents) {
        changed += updateLinks(*d, update != 0, false, {}, true);
        std::vector<const Layer *> raws;
        forEachLayer(d->state(), [&](const Layer &l) { if (l.smart && !rawPathOf(l).empty()) raws.push_back(&l); });
        for (const Layer *l : raws) {
            const int was = rawLinkStatus(*d, *l, false), now = rawLinkStatus(*d, *l, true);
            changed += was != now;
        }
    }
    if (changed) notify();
    return changed;
}
#endif

}  // extern "C"

namespace bridge {
// Everything a layer draws into: its pixels, its children's, its masks.
inline Rect contentBounds(const Layer &layer) {
    Rect r = layer.isGroup ? Rect{} : layer.bounds();
    for (const auto &child : layer.children) r = r.empty() ? contentBounds(*child) : (contentBounds(*child).empty() ? r : r.united(contentBounds(*child)));
    return r;
}
// A layer and everything with it moved, masks included whether linked or not: into the
// contents' own coordinates.
inline void moveUnlinkedMasks(Layer &layer, int dx, int dy) {
    for (MaskPtr *slot : {&layer.mask, &layer.secondMask})
        if (*slot && !(*slot)->derived && !(*slot)->linked && !(*slot)->fromVector) {
            auto moved = std::make_shared<LayerMask>(**slot);
            moved->x += dx;
            moved->y += dy;
            *slot = std::move(moved);
        }
    // Every level: a mask deep in a group belongs to the contents as much as the group's own.
    for (auto &child : layer.children) {
        auto copy = std::make_shared<Layer>(*child);
        moveUnlinkedMasks(*copy, dx, dy);
        child = std::move(copy);
    }
}
inline void moveAll(Layer &layer, int dx, int dy) {
    translateLayer(layer, dx, dy);
    moveUnlinkedMasks(layer, dx, dy);
}
}  // namespace

extern "C" {

// Convert to Smart Object: the selected layers become the contents of one embedded object, a
// document the size of everything they draw, placed where they were; one undo step.
int oma_smart_convert_selected(void);
#if BRIDGE_HERE
int oma_smart_convert_selected(void) {
    Document *d = doc();
    if (!d || strokeActive()) return -1;
    DocumentState next = d->state();
    const std::vector<int> roots = selectedRoots(next);
    if (roots.empty()) return -1;
    const int parent = parentOf(next, roots.front());
    Rect bounds;
    for (int id : roots) {
        const Layer *l = findLayer(next, id);
        if (!l || parentOf(next, id) != parent) return -1;
        // The Background's own locks do not count: it converts to Layer 0.
        if ((l->locks & (kLockPosition | kLockAll)) && !isBackgroundLayer(next, *l)) {
            refuse("Unlock the layers before converting them to a Smart Object.");
            return -1;
        }
        const Rect r = contentBounds(*l);
        if (!r.empty()) bounds = bounds.empty() ? r : bounds.united(r);
    }
    if (bounds.empty()) bounds = {0, 0, next.width, next.height};
    // The contents: those layers in a document of their own, moved to its origin.
    DocumentState contents = next;
    contents.width = bounds.w;
    contents.height = bounds.h;
    contents.layers.clear();
    contents.selected.clear();
    contents.selection.reset();
    contents.channels.clear();
    contents.comps.reset();
    contents.quickMask = false;
    const Layer *top = findLayer(next, roots.front());
    const bool background = roots.size() == 1 && isBackgroundLayer(next, *top);
    const std::string name = background ? std::string("Layer 0") : top->name;
    for (int id : roots) {
        auto copy = std::make_shared<Layer>(*findLayer(next, id));
        if (background) {
            copy->locks = 0;
            copy->name = name;
        }
        moveAll(*copy, -bounds.x, -bounds.y);
        contents.layers.push_back(std::move(copy));
    }
    // A single layer's blending stays outside, as PSD converts it: its contents draw plainly.
    const bool single = roots.size() == 1 && !top->isGroup;
    if (single) {
        auto inner = std::make_shared<Layer>(*contents.layers.front());
        inner->blend = Blend::Normal;
        inner->opacity = inner->fill = 1;
        inner->clipped = false;
        contents.layers.front() = inner;
    }
    const std::string file = privateFile(g_get_tmp_dir());
    std::vector<uint8_t> bytes;
    std::string error;
    PsdWriteOptions options;
    options.big = true;
    const bool written = !file.empty() && writePsd(contents, file, options, &error) && readFile(file, &bytes);
    if (!file.empty()) std::remove(file.c_str());
    if (!written) {
        refuse("Cannot convert to a Smart Object: " + (error.empty() ? std::string("the contents could not be written.") : error));
        return -1;
    }
    auto source = psd::embeddedSource(psd::newSmartId(), name + ".psb", "8BPB", bytes);
    const auto decoded = source ? smart::decode(*source, &error) : nullptr;
    if (!decoded) {
        refuse(error.empty() ? "The Smart Object's contents cannot be drawn." : error);
        return -1;
    }
    LayerPtr made = smartLayer(next, *source, *decoded, name);
    if (!made) return -1;
    auto layer = std::make_shared<Layer>(*made);
    {
        // Where they were, not centred.
        auto placement = std::make_shared<SmartPlacement>(*layer->smart);
        const double corners[8] = {double(bounds.x), double(bounds.y), double(bounds.x + bounds.w), double(bounds.y),
                                   double(bounds.x + bounds.w), double(bounds.y + bounds.h), double(bounds.x), double(bounds.y + bounds.h)};
        std::copy(corners, corners + 8, placement->quad);
        std::copy(corners, corners + 8, placement->nonAffine);
        auto block = std::make_shared<PsdLayerSource>(*layer->psd);
        block->blocks = {{"SoLd", psd::placementBlock(*placement)}};
        layer->psd = block;
        layer->smart = placement;
        int x = 0, y = 0;
        if (!smart::render(*decoded, *placement, *next.encoding, next.compositeLevels, &layer->pixels, &x, &y)) return -1;
        layer->x = x;
        layer->y = y;
    }
    if (single) {
        layer->blend = top->blend;
        layer->opacity = top->opacity;
        layer->fill = top->fill;
        layer->clipped = top->clipped;
        layer->visible = top->visible;
    }
    int index = 0;
    ownerList(next, roots.front(), &index);
    for (int id : roots) detachLayer(next, id);
    const int created = layer->id;
    insertLayer(next, layer, parent, index);
    next.smartSources = withSource(next, source, source->id);
    next.selected = {created};
    d->commit("Convert to Smart Object", std::move(next));
    notify();
    return created;
}
#endif

}  // extern "C"
