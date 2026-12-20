// Smart Object records. See linked.h.
#include "linked.h"

#include <cmath>
#include <cstring>

#include "descriptor.h"

// glib first: its Windows headers define C++ templates that cannot sit inside
// an extern "C" block (Linux tolerates the ordering, Windows does not).
#include <glib.h>

extern "C" {
#include "omasowarp.h"
}

namespace oma::psd {
using core::SmartPlacement;
using core::SmartSource;
using core::SmartSources;

namespace {

uint32_t be32(const uint8_t *p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }
uint64_t be64(const uint8_t *p) { return uint64_t(be32(p)) << 32 | be32(p + 4); }
void put32(std::vector<uint8_t> &b, uint32_t v) { for (int s = 24; s >= 0; s -= 8) b.push_back(uint8_t(v >> s)); }
void put64(std::vector<uint8_t> &b, uint64_t v) { for (int s = 56; s >= 0; s -= 8) b.push_back(uint8_t(v >> s)); }

// Where a record's parts are.
struct Header {
    std::size_t nameAt = 0, nameEnd = 0, typeAt = 0, sizeAt = 0, dataAt = 0, dataSize = 0, end = 0;
    std::size_t linkedAt = 0, linkedEnd = 0;   // a linked file's descriptor (version and descriptor)
    std::string kind, id, name, type, creator, path, original, relative;
    uint32_t version = 0;
};
// A descriptor version and descriptor at p: its length, or 0 when damaged.
std::size_t descriptorLength(const uint8_t *p, std::size_t size, std::shared_ptr<Descriptor> *out) {
    if (size < 4) return 0;
    // The reader's own count of the bytes: writing it out again to measure is slower, and a
    // descriptor is not always written back at the length it was read.
    std::size_t read = 0;
    auto d = parseDescriptor(p + 4, size - 4, &read);
    if (!d) return 0;
    const std::size_t n = 4 + read;
    if (n > size) return 0;
    if (out) *out = d;
    return n;
}
std::string utf16(const uint8_t *p, std::size_t units) {
    std::string s;
    for (std::size_t i = 0; i < units; ++i) {
        uint32_t c = uint32_t(p[2 * i]) << 8 | p[2 * i + 1];
        if (c >= 0xd800 && c < 0xdc00 && i + 1 < units) {
            const uint32_t low = uint32_t(p[2 * i + 2]) << 8 | p[2 * i + 3];
            if (low >= 0xdc00 && low < 0xe000) {
                c = 0x10000 + ((c - 0xd800) << 10) + (low - 0xdc00);
                ++i;
            }
        }
        if (!c) continue;
        if (c < 0x80) s += char(c);
        else if (c < 0x800) { s += char(0xc0 | c >> 6); s += char(0x80 | (c & 63)); }
        else if (c < 0x10000) { s += char(0xe0 | c >> 12); s += char(0x80 | (c >> 6 & 63)); s += char(0x80 | (c & 63)); }
        else { s += char(0xf0 | c >> 18); s += char(0x80 | (c >> 12 & 63)); s += char(0x80 | (c >> 6 & 63)); s += char(0x80 | (c & 63)); }
    }
    return s;
}
void putUnicode(std::vector<uint8_t> &b, const std::string &utf8) {
    std::vector<uint16_t> units;
    for (std::size_t i = 0; i < utf8.size();) {
        const uint8_t c = uint8_t(utf8[i]);
        uint32_t code = c;
        int extra = c >= 0xf0 ? 3 : c >= 0xe0 ? 2 : c >= 0xc0 ? 1 : 0;
        code &= extra == 3 ? 7 : extra == 2 ? 15 : extra == 1 ? 31 : 127;
        ++i;
        for (int k = 0; k < extra && i < utf8.size(); ++k, ++i) code = code << 6 | (uint8_t(utf8[i]) & 63);
        if (code >= 0x10000) {
            code -= 0x10000;
            units.push_back(uint16_t(0xd800 + (code >> 10)));
            units.push_back(uint16_t(0xdc00 + (code & 0x3ff)));
        } else {
            units.push_back(uint16_t(code));
        }
    }
    put32(b, uint32_t(units.size()));
    for (uint16_t u : units) {
        b.push_back(uint8_t(u >> 8));
        b.push_back(uint8_t(u));
    }
}

// PSD counts a trailing UTF-16 NUL in linked filenames, including when
// the embedded file is replaced. Without it Edit Contents drops the last letter.
void putFilename(std::vector<uint8_t> &b, const std::string &name) {
    putUnicode(b, name + '\0');
}

// psd-tools' LinkedLayer.read, keeping positions.
bool parse(const uint8_t *r, std::size_t n, Header &h) {
    std::size_t at = 0;
    const auto need = [&](std::size_t k) { return k <= n - at && at <= n; };
    if (!need(8)) return false;
    h.kind.assign(reinterpret_cast<const char *>(r), 4);
    h.version = be32(r + 4);
    at = 8;
    if (h.kind != "liFD" && h.kind != "liFE" && h.kind != "liFA") return false;
    if (h.version < 1 || h.version > 8 || !need(1)) return false;
    const std::size_t idLength = r[at];
    if (!need(1 + idLength)) return false;
    h.id.assign(reinterpret_cast<const char *>(r + at + 1), idLength);
    at += 1 + idLength;
    if (!need(4)) return false;
    h.nameAt = at;
    const std::size_t units = be32(r + at);
    if (units > 1 << 20 || !need(4 + 2 * units)) return false;
    h.name = utf16(r + at + 4, units);
    at += 4 + 2 * units;
    h.nameEnd = h.typeAt = at;
    if (!need(4 + 4 + 8 + 1)) return false;
    h.type.assign(reinterpret_cast<const char *>(r + at), 4);
    h.creator.assign(reinterpret_cast<const char *>(r + at + 4), 4);
    h.sizeAt = at + 8;
    const uint64_t dataSize = be64(r + at + 8);
    const bool open = r[at + 16];
    at += 17;
    if (open) {
        const std::size_t k = descriptorLength(r + at, n - at, nullptr);
        if (!k) return false;
        at += k;
    }
    if (h.kind == "liFE") {
        std::shared_ptr<Descriptor> linked;
        const std::size_t k = descriptorLength(r + at, n - at, &linked);
        if (!k) return false;
        h.linkedAt = at;
        h.linkedEnd = at + k;
        at += k;
        const auto trim = [](std::string v) {
            while (!v.empty() && v.back() == '\0') v.pop_back();
            return v;
        };
        h.original = trim(linked->text("originalPath"));
        h.relative = trim(linked->text("relPath"));
        // fullPath is a file URL: file:///… (some PSD writers use file:////…).
        std::string full = trim(linked->text("fullPath"));
        if (full.rfind("file://", 0) == 0) {
            full.erase(0, 7);
            while (full.size() > 1 && full[0] == '/' && full[1] == '/') full.erase(0, 1);
        }
        h.path = !h.original.empty() ? h.original : full;
        if (h.version > 3) {
            if (!need(16)) return false;
            at += 16;
        }
        if (!need(8)) return false;
        at += 8;
        if (h.version > 2) {
            if (dataSize > n - at) return false;
            h.dataAt = at;
            h.dataSize = std::size_t(dataSize);
            at += h.dataSize;
        }
    } else if (h.kind == "liFA") {
        if (!need(8)) return false;
        at += 8;
    } else {
        if (dataSize > n - at) return false;
        h.dataAt = at;
        h.dataSize = std::size_t(dataSize);
        at += h.dataSize;
    }
    h.end = at;
    return true;
}

}  // namespace

bool readSmartSources(const char *key, const uint8_t *data, std::size_t size, SmartSources &out) {
    bool any = false;
    for (std::size_t at = 0; size - at >= 8 && at < size;) {
        const uint64_t length = be64(data + at);
        if (length > size - at - 8) break;
        const uint8_t *record = data + at + 8;
        Header h;
        auto s = std::make_shared<SmartSource>();
        s->block = std::string(key, 4);
        if (!parse(record, std::size_t(length), h)) {
            // A record this reader cannot take apart (a newer version, a descriptor it refuses) is
            // still some layer's contents: kept whole, with no kind or id, and written back as it
            // came. The records after it are read as usual.
            s->record.assign(record, record + length);
            out.push_back(std::move(s));
            at += 8 + std::size_t(length);
            at = (at + 3) & ~std::size_t(3);
            continue;
        }
        s->kind = h.kind;
        s->version = h.version;
        s->id = h.id;
        s->name = h.name;
        s->type = h.type;
        s->creator = h.creator;
        s->record.assign(record, record + length);
        s->dataAt = h.dataAt;
        s->dataSize = h.dataSize;
        s->path = h.path;
        s->original = h.original;
        s->relative = h.relative;
        out.push_back(std::move(s));
        any = true;
        at += 8 + std::size_t(length);
        at = (at + 3) & ~std::size_t(3);
    }
    return any;
}

std::vector<uint8_t> writeSmartSources(const char *key, const SmartSources &sources) {
    std::vector<uint8_t> b;
    for (const auto &s : sources) {
        if (!s || s->block != std::string(key, 4)) continue;
        put64(b, s->record.size());
        b.insert(b.end(), s->record.begin(), s->record.end());
        while (b.size() % 4) b.push_back(0);
    }
    return b;
}

std::shared_ptr<SmartSource> withData(const SmartSource &source, const std::vector<uint8_t> &bytes, const std::string &name,
                                      const std::string &type) {
    Header h;
    if (source.kind != "liFD" || type.size() != 4 || !parse(source.record.data(), source.record.size(), h)) return nullptr;
    const uint8_t *r = source.record.data();
    std::vector<uint8_t> out(r, r + h.nameAt);
    putFilename(out, name);
    out.insert(out.end(), type.begin(), type.end());
    out.insert(out.end(), r + h.typeAt + 4, r + h.sizeAt);   // the creator
    put64(out, bytes.size());
    out.insert(out.end(), r + h.sizeAt + 8, r + h.dataAt);   // open descriptor
    const std::size_t dataAt = out.size();
    out.insert(out.end(), bytes.begin(), bytes.end());
    out.insert(out.end(), r + h.dataAt + h.dataSize, r + source.record.size());   // child id, times, lock
    auto s = std::make_shared<SmartSource>(source);
    s->name = name;
    s->type = type;
    s->record = std::move(out);
    s->dataAt = dataAt;
    s->dataSize = bytes.size();
    return s;
}

namespace {
void putPascal(std::vector<uint8_t> &b, const std::string &s) {
    b.push_back(uint8_t(std::min<std::size_t>(s.size(), 255)));
    b.insert(b.end(), s.begin(), s.begin() + std::min<std::size_t>(s.size(), 255));
}
void putDouble(std::vector<uint8_t> &b, double v) {
    uint64_t bits;
    std::memcpy(&bits, &v, 8);
    put64(b, bits);
}
void putDescriptor(std::vector<uint8_t> &b, const Descriptor &d) {
    put32(b, 16);
    const std::vector<uint8_t> body = writeDescriptor(d);
    b.insert(b.end(), body.begin(), body.end());
}
DescriptorValue text(const std::string &s) {
    DescriptorValue v;
    v.kind = DescriptorValue::Text;
    v.text = s;
    return v;
}
DescriptorValue integer(int64_t i) {
    DescriptorValue v;
    v.kind = DescriptorValue::Integer;
    v.integer = i;
    return v;
}
DescriptorValue real(double d) {
    DescriptorValue v;
    v.kind = DescriptorValue::Double;
    v.number = d;
    return v;
}
DescriptorValue enumerated(const std::string &type, const std::string &value) {
    DescriptorValue v;
    v.kind = DescriptorValue::Enum;
    v.unit = type;
    v.text = value;
    return v;
}
DescriptorValue object(const std::string &classId, std::vector<std::pair<std::string, DescriptorValue>> items) {
    DescriptorValue v;
    v.kind = DescriptorValue::Object;
    v.object = std::make_shared<Descriptor>();
    v.object->classId = classId;
    v.object->items = std::move(items);
    return v;
}
Descriptor compInfo() {
    Descriptor d;
    d.classId = "null";
    d.items = {{"compInfo", object("null", {{"compID", integer(-1)}, {"originalCompID", integer(-1)}})}};
    return d;
}
// A record's fields after the file data: child document id, asset time, lock, content id.
void putTail(std::vector<uint8_t> &b) {
    putUnicode(b, std::string(1, '\0'));
    putDouble(b, 0);
    b.push_back(0);
    Descriptor content;
    content.classId = "null";
    content.items = {{"contentID", text(newSmartId())}};
    putDescriptor(b, content);
}
std::shared_ptr<SmartSource> fromRecord(const std::string &block, std::vector<uint8_t> record) {
    Header h;
    if (!parse(record.data(), record.size(), h)) return nullptr;
    auto s = std::make_shared<SmartSource>();
    s->block = block;
    s->kind = h.kind;
    s->version = h.version;
    s->id = h.id;
    s->name = h.name;
    s->type = h.type;
    s->creator = h.creator;
    s->dataAt = h.dataAt;
    s->dataSize = h.dataSize;
    s->path = h.path;
    s->original = h.original;
    s->relative = h.relative;
    s->record = std::move(record);
    return s;
}
Descriptor linkedDescriptor(const std::string &name, const std::string &original, const std::string &relative) {
    Descriptor d;
    d.classId = "ExternalFileLink";
    d.items = {{"descVersion", integer(2)}, {"Nm  ", text(name)}, {"fullPath", text("file://" + original)},
               {"originalPath", text(original)}, {"relPath", text(relative)}};
    return d;
}
std::string baseName(const std::string &path) {
    const std::size_t slash = path.rfind('/');
    return slash == std::string::npos ? path : path.substr(slash + 1);
}
}  // namespace

std::string relativePath(const std::string &dir, const std::string &path) {
    if (dir.empty() || path.empty() || dir[0] != '/' || path[0] != '/') return {};
    const auto split = [](const std::string &p) {
        std::vector<std::string> parts;
        std::size_t at = 0;
        while (at <= p.size()) {
            const std::size_t slash = p.find('/', at);
            const std::string part = p.substr(at, slash == std::string::npos ? std::string::npos : slash - at);
            if (!part.empty() && part != ".") parts.push_back(part);
            if (slash == std::string::npos) break;
            at = slash + 1;
        }
        return parts;
    };
    const auto a = split(dir), b = split(path);
    std::size_t common = 0;
    while (common < a.size() && common < b.size() && a[common] == b[common]) ++common;
    std::string out;
    for (std::size_t i = common; i < a.size(); ++i) out += "../";
    for (std::size_t i = common; i < b.size(); ++i) out += b[i] + (i + 1 < b.size() ? "/" : "");
    return out;
}

std::string resolveLink(const SmartSource &source, const std::string &container) {
    if (source.kind != "liFE") return source.path;
    std::string relative;
    if (!source.relative.empty() && !container.empty()) {
        gchar *dir = g_path_get_dirname(container.c_str());
        gchar *full = g_canonicalize_filename(source.relative.c_str(), dir);
        relative = full;
        g_free(full);
        g_free(dir);
    }
    if (!relative.empty() && g_file_test(relative.c_str(), G_FILE_TEST_IS_REGULAR)) return relative;
    if (!source.original.empty() && g_file_test(source.original.c_str(), G_FILE_TEST_IS_REGULAR)) return source.original;
    return relative.empty() ? source.path : relative;
}

std::string newSmartId() {
    gchar *id = g_uuid_string_random();
    std::string s = id;
    g_free(id);
    return s;
}

std::shared_ptr<SmartSource> embeddedSource(const std::string &id, const std::string &name, const std::string &type,
                                            const std::vector<uint8_t> &bytes) {
    return embeddedSource(id, name, type, bytes.data(), bytes.size());
}

std::shared_ptr<SmartSource> embeddedSource(const std::string &id, const std::string &name, const std::string &type,
                                            const uint8_t *data, std::size_t size) {
    if (type.size() != 4 || (!data && size)) return nullptr;
    std::vector<uint8_t> r = {'l', 'i', 'F', 'D'};
    put32(r, 8);
    putPascal(r, id);
    putFilename(r, name);
    r.insert(r.end(), type.begin(), type.end());
    put32(r, type == "8BPS" ? 0x3842494d : 0);   // classic PSD file creator: 8BIM
    put64(r, size);
    r.push_back(1);
    putDescriptor(r, compInfo());
    r.reserve(r.size() + size + 32);
    if (size) r.insert(r.end(), data, data + size);
    putTail(r);
    return fromRecord("lnk2", std::move(r));
}

std::shared_ptr<SmartSource> linkedSource(const std::string &id, const std::string &path, const std::string &type, uint64_t size,
                                          double modified) {
    if (type.size() != 4) return nullptr;
    const std::string name = baseName(path);
    std::vector<uint8_t> r = {'l', 'i', 'F', 'E'};
    put32(r, 8);
    putPascal(r, id);
    putFilename(r, name);
    r.insert(r.end(), type.begin(), type.end());
    put32(r, 0);
    put64(r, 0);   // no bytes carried
    r.push_back(1);
    putDescriptor(r, compInfo());
    putDescriptor(r, linkedDescriptor(name, path, name));
    // The file's modification time: year, month, day, hour, minute, seconds.
    GDateTime *t = g_date_time_new_from_unix_utc(int64_t(modified));
    put32(r, uint32_t(t ? g_date_time_get_year(t) : 1970));
    r.push_back(uint8_t(t ? g_date_time_get_month(t) : 1));
    r.push_back(uint8_t(t ? g_date_time_get_day_of_month(t) : 1));
    r.push_back(uint8_t(t ? g_date_time_get_hour(t) : 0));
    r.push_back(uint8_t(t ? g_date_time_get_minute(t) : 0));
    putDouble(r, t ? g_date_time_get_seconds(t) : 0);
    if (t) g_date_time_unref(t);
    put64(r, size);
    putTail(r);
    return fromRecord("lnkE", std::move(r));
}

std::shared_ptr<SmartSource> withLinkPaths(const SmartSource &source, const std::string &original, const std::string &relative) {
    Header h;
    if (source.kind != "liFE" || !parse(source.record.data(), source.record.size(), h) || !h.linkedEnd) return nullptr;
    const uint8_t *r = source.record.data();
    std::vector<uint8_t> out(r, r + h.linkedAt);
    putDescriptor(out, linkedDescriptor(h.name.empty() ? baseName(original) : h.name, original, relative.empty() ? baseName(original) : relative));
    out.insert(out.end(), r + h.linkedEnd, r + source.record.size());
    auto s = fromRecord(source.block, std::move(out));
    if (s) s->path = source.path;   // where it is now, whatever the record says
    return s;
}

std::shared_ptr<SmartSource> withId(const SmartSource &source, const std::string &id) {
    Header h;
    if (!parse(source.record.data(), source.record.size(), h)) return nullptr;
    const uint8_t *r = source.record.data();
    std::vector<uint8_t> out(r, r + 8);
    putPascal(out, id);
    out.insert(out.end(), r + h.nameAt, r + source.record.size());
    auto s = fromRecord(source.block, std::move(out));
    if (s) s->path = source.path;
    return s;
}

std::vector<uint8_t> placementBlock(const SmartPlacement &p) {
    Descriptor d;
    d.classId = "null";
    DescriptorValue trnf, nonAffine;
    trnf.kind = nonAffine.kind = DescriptorValue::List;
    for (int i = 0; i < 8; ++i) {
        trnf.list.push_back(real(p.quad[i]));
        nonAffine.list.push_back(real(p.nonAffine[i]));
    }
    DescriptorValue resolution;
    resolution.kind = DescriptorValue::Unit;
    resolution.unit = "#Rsl";
    resolution.number = p.resolution;
    d.items = {
        {"Idnt", text(p.sourceId)},
        {"placed", text(p.placementId)},
        {"PgNm", integer(1)},
        {"totalPages", integer(1)},
        {"Crop", integer(1)},
        {"frameStep", object("null", {{"numerator", integer(0)}, {"denominator", integer(600)}})},
        {"duration", object("null", {{"numerator", integer(0)}, {"denominator", integer(600)}})},
        {"frameCount", integer(1)},
        {"Annt", integer(16)},
        {"Type", integer(2)},
        {"Trnf", trnf},
        {"nonAffineTransform", nonAffine},
        {"warp", object("warp", {{"warpStyle", enumerated("warpStyle", "warpNone")},
                                 {"warpValue", real(0)},
                                 {"warpPerspective", real(0)},
                                 {"warpPerspectiveOther", real(0)},
                                 {"warpRotate", enumerated("Ornt", "Hrzn")},
                                 {"bounds", object("classFloatRect", {{"Top ", real(0)}, {"Left", real(0)}, {"Btom", real(p.height)}, {"Rght", real(p.width)}})},
                                 {"uOrder", integer(4)},
                                 {"vOrder", integer(4)}})},
        {"Sz  ", object("Pnt ", {{"Wdth", real(p.width)}, {"Hght", real(p.height)}})},
        {"Rslt", resolution},
        {"comp", integer(-1)},
        {"compInfo", object("null", {{"compID", integer(-1)}, {"originalCompID", integer(-1)}})},
    };
    std::vector<uint8_t> b = {'s', 'o', 'L', 'D'};
    put32(b, 4);
    putDescriptor(b, d);
    return b;
}

namespace {
bool quad(const Descriptor &d, const char *key, double out[8]) {
    const auto *list = d.list(key);
    if (!list || list->size() != 8) return false;
    for (int i = 0; i < 8; ++i) {
        const DescriptorValue &v = (*list)[std::size_t(i)];
        out[i] = v.kind == DescriptorValue::Integer ? double(v.integer) : v.number;
        if (!std::isfinite(out[i]) || std::fabs(out[i]) > 1e7) return false;
    }
    return true;
}
}  // namespace

std::shared_ptr<SmartPlacement> readPlacement(const uint8_t *data, std::size_t size) {
    if (!data || size <= 12 || (std::memcmp(data, "soLD", 4) && std::memcmp(data, "soLE", 4))) return nullptr;
    const auto d = parseDescriptor(data + 12, size - 12);
    if (!d) return nullptr;
    auto p = std::make_shared<SmartPlacement>();
    auto trim = [](std::string s) {
        while (!s.empty() && s.back() == '\0') s.pop_back();
        return s;
    };
    p->sourceId = trim(d->text("Idnt"));
    p->placementId = trim(d->text("placed"));
    if (p->sourceId.empty() || !quad(*d, "Trnf", p->quad)) return nullptr;
    if (!quad(*d, "nonAffineTransform", p->nonAffine)) std::memcpy(p->nonAffine, p->quad, sizeof p->quad);
    const Descriptor *sz = d->child("Sz  ");
    p->width = sz ? sz->number("Wdth") : 0;
    p->height = sz ? sz->number("Hght") : 0;
    if (!(p->width > 0) || !(p->height > 0) || p->width > 300000 || p->height > 300000) return nullptr;
    p->resolution = d->number("Rslt", 72);
    const Descriptor *warp = d->child("warp");
    const Descriptor *quilt = d->child("quiltWarp");
    const std::string style = warp ? warp->enumValue("warpStyle") : std::string();
    // A list of numbers (UnFl, or an object array's unit list).
    const auto numbers = [](const Descriptor *owner, const char *key) {
        std::vector<double> out;
        const DescriptorValue *v = owner ? owner->find(key) : nullptr;
        if (v)
            for (const auto &item : v->list) out.push_back(item.kind == DescriptorValue::Integer ? double(item.integer) : item.number);
        return out;
    };
    const auto mesh = [&](const Descriptor *envelope, std::vector<double> &points) {
        const Descriptor *m = envelope ? envelope->child("meshPoints") : nullptr;
        const std::vector<double> x = numbers(m, "Hrzn"), y = numbers(m, "Vrtc");
        if (x.size() != y.size()) return false;
        for (std::size_t i = 0; i < x.size(); ++i) {
            points.push_back(x[i]);
            points.push_back(y[i]);
        }
        return !x.empty();
    };
    if (quilt) {
        // A split warp.
        const int cols = int(quilt->number("deformNumCols")), rows = int(quilt->number("deformNumRows"));
        const Descriptor *envelope = quilt->child("customEnvelopeWarp");
        std::vector<double> points;
        const Descriptor *sx = envelope ? envelope->child("quiltSliceX") : nullptr, *sy = envelope ? envelope->child("quiltSliceY") : nullptr;
        const std::vector<double> sliceX = numbers(sx, "quiltSliceX"), sliceY = numbers(sy, "quiltSliceY");
        p->warped = true;
        if (cols >= 4 && rows >= 4 && cols <= 301 && rows <= 301 && mesh(envelope, points) && points.size() == std::size_t(cols) * rows * 2)
            if (OmaSoQuilt *q = oma_so_quilt_from_record(cols, rows, points.data(), cols * rows, sliceX.empty() ? nullptr : sliceX.data(),
                                                         int(sliceX.size()), sliceY.empty() ? nullptr : sliceY.data(), int(sliceY.size()))) {
                gsize size = 0;
                guint8 *blob = oma_so_quilt_serialize(q, &size);
                if (blob) p->quilt.assign(blob, blob + size);
                g_free(blob);
                oma_so_quilt_free(q);
            }
    } else if (warp && !style.empty() && style != "warpNone") {
        const Descriptor *b = warp->child("bounds");
        const double bounds[4] = {b ? b->number("Left") : 0, b ? b->number("Top ") : 0, b ? b->number("Rght") : 0, b ? b->number("Btom") : 0};
        const int u = warp->find("uOrder") ? int(warp->number("uOrder")) : 4, v = warp->find("vOrder") ? int(warp->number("vOrder")) : 4;
        std::vector<double> points;
        mesh(warp->child("customEnvelopeWarp"), points);
        // A custom net that is the regular grid of its bounds is no warp: PSD draws it plainly.
        bool identity = style == "warpCustom" && u == 4 && v == 4 && points.size() == 32 && warp->number("warpPerspective") == 0 &&
                        warp->number("warpPerspectiveOther") == 0 && bounds[2] > bounds[0] && bounds[3] > bounds[1];
        const double tolerance = 1e-6 * std::max(bounds[2] - bounds[0], bounds[3] - bounds[1]);
        for (int i = 0; identity && i < 16; ++i)
            identity = std::fabs(points[std::size_t(2 * i)] - (bounds[0] + (bounds[2] - bounds[0]) * (i % 4) / 3.)) <= tolerance &&
                       std::fabs(points[std::size_t(2 * i + 1)] - (bounds[1] + (bounds[3] - bounds[1]) * (i / 4) / 3.)) <= tolerance;
        p->warped = !identity;
        OmaSoWarp net;
        if (!identity && points.size() <= 32 &&
            oma_so_warp_mesh_from_record(style.c_str(), warp->number("warpValue"), warp->number("warpPerspective"),
                                         warp->number("warpPerspectiveOther"), warp->enumValue("warpRotate") == "Vrtc", bounds, u, v,
                                         points.empty() ? nullptr : points.data(), int(points.size() / 2), &net)) {
            p->warpU = net.nu;
            p->warpV = net.nv;
            for (int i = 0; i < net.nu * net.nv; ++i) {
                p->warpNet.push_back(net.net[i][0]);
                p->warpNet.push_back(net.net[i][1]);
            }
        }
    }
    p->filtered = d->child("filterFX") != nullptr;
    return p;
}

// PlLd holds the source id, page fields, non-affine corners and warp descriptor.
// PSD initializes a warped placement from these corners even when SoLd
// also contains the transform. Preserve the original warp and page fields.
std::vector<uint8_t> writeLegacyPlacement(const std::vector<uint8_t> &data, const SmartPlacement &placement) {
    if (data.size() < 9 || std::memcmp(data.data(), "plcL", 4) || be32(data.data() + 4) != 3) return {};
    const std::size_t pages = 9 + data[8], corners = pages + 16, warp = corners + 64;
    if (data.size() < warp + 8 || placement.sourceId.empty() || placement.sourceId.size() > 255) return {};
    std::vector<uint8_t> out(data.begin(), data.begin() + 8);
    putPascal(out, placement.sourceId);
    out.insert(out.end(), data.begin() + pages, data.begin() + corners);
    for (double value : placement.nonAffine) putDouble(out, value);
    out.insert(out.end(), data.begin() + warp, data.end());
    return out;
}

std::vector<uint8_t> writePlacement(const uint8_t *data, std::size_t size, const SmartPlacement &placement) {
    if (!data || size <= 12) return {};
    auto d = parseDescriptor(data + 12, size - 12);
    if (!d) return {};
    for (auto &[key, value] : d->items) {
        // The ids, kept as stored when they are the same (the stored text has its terminator).
        if ((key == "Idnt" || key == "placed") && value.kind == DescriptorValue::Text) {
            std::string now = value.text;
            while (!now.empty() && now.back() == '\0') now.pop_back();
            const std::string &want = key == "Idnt" ? placement.sourceId : placement.placementId;
            if (!want.empty() && now != want) {
                value.text = want;
                value.units.clear();
            }
        }
        // The Smart Filters as they are now, once edited.
        if (key == "filterFX" && value.kind == DescriptorValue::Object && placement.filters && placement.filters->edited && placement.filters->fx)
            value.object = std::make_shared<Descriptor>(*placement.filters->fx);
        if (key == "Sz  " && value.kind == DescriptorValue::Object && value.object)
            for (auto &[dimension, component] : value.object->items) {
                if (dimension != "Wdth" && dimension != "Hght") continue;
                const double size = dimension == "Wdth" ? placement.width : placement.height;
                if (component.kind == DescriptorValue::Integer || component.kind == DescriptorValue::LargeInteger)
                    component.integer = std::llround(size);
                else component.number = size;
            }
        if ((key == "Trnf" || key == "nonAffineTransform") && value.kind == DescriptorValue::List && value.list.size() == 8)
            for (int i = 0; i < 8; ++i) {
                DescriptorValue &v = value.list[std::size_t(i)];
                v.kind = DescriptorValue::Double;
                v.number = key == "Trnf" ? placement.quad[i] : placement.nonAffine[i];
            }
    }
    // Smart Filters added to an object that had none: filterFX where PSD puts it, after Rslt.
    if (placement.filters && placement.filters->edited && placement.filters->fx && !d->find("filterFX")) {
        DescriptorValue fx;
        fx.kind = DescriptorValue::Object;
        fx.object = std::make_shared<Descriptor>(*placement.filters->fx);
        auto at = d->items.end();
        for (auto it = d->items.begin(); it != d->items.end(); ++it)
            if (it->first == "Rslt") at = it + 1;
        if (at == d->items.end())
            for (auto it = d->items.begin(); it != d->items.end(); ++it)
                if (it->first == "comp") {
                    at = it;
                    break;
                }
        d->items.insert(at, {"filterFX", std::move(fx)});
    }
    std::vector<uint8_t> out(data, data + 12);
    const std::vector<uint8_t> body = writeDescriptor(*d);
    out.insert(out.end(), body.begin(), body.end());
    return out;
}

}  // namespace oma::psd
