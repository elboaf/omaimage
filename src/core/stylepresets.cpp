#include "stylepresets.h"
#include "styleedit.h"

#include <glib.h>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <set>
#include <span>

namespace oma::core::stylepresets {
namespace {
namespace se = styleedit;
using Bytes = std::vector<uint8_t>;
using KeyFile = std::unique_ptr<GKeyFile, decltype(&g_key_file_free)>;
constexpr char prefix[] = "preset:";

std::filesystem::path libraryPath() {
    const char *path = g_getenv("OMAIMAGE_STYLE_PRESETS");
    return path && *path ? std::filesystem::path(path) : std::filesystem::path(g_get_user_config_dir()) / "omaimage/style-presets.ini";
}

KeyFile readFile(const std::filesystem::path &path) {
    KeyFile file(g_key_file_new(), g_key_file_free);
    GError *error = nullptr;
    if (!g_key_file_load_from_file(file.get(), path.string().c_str(), G_KEY_FILE_KEEP_COMMENTS, &error)) {
        if (!g_error_matches(error, G_FILE_ERROR, G_FILE_ERROR_NOENT)) file.reset();
        g_clear_error(&error);
    }
    return file;
}

std::vector<std::string> groups(GKeyFile *file) {
    std::vector<std::string> result;
    if (!file) return result;
    gchar **keys = g_key_file_get_groups(file, nullptr);
    for (gchar **k = keys; *k; ++k)
        if (g_str_has_prefix(*k, prefix)) result.emplace_back(*k);
    g_strfreev(keys);
    return result;
}

// Lock the library across read/modify/rename. A sibling lock file (not the
// library inode) keeps working when GLib atomically replaces the file; on
// Unix a directory fd would do, but the lock file is portable to Windows.
bool update(const std::function<bool(GKeyFile *)> &change) {
    const auto path = libraryPath();
    auto dir = path.parent_path();
    if (dir.empty()) dir = ".";
    if (g_mkdir_with_parents(dir.string().c_str(), 0700)) return false;
    const std::string lockPath = (dir / ".omaimage-presets.lock").string();
    const int fd = open(lockPath.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    bool ok = false;
    if (flock(fd, LOCK_EX) == 0) {
        auto file = readFile(path);
        if (file && change(file.get())) {
            gsize length = 0;
            gchar *data = g_key_file_to_data(file.get(), &length, nullptr);
            ok = data && g_file_set_contents_full(path.string().c_str(), data, length, G_FILE_SET_CONTENTS_CONSISTENT, 0600, nullptr);
            g_free(data);
        }
    }
    close(fd);
    return ok;
}

void putBytes(GKeyFile *file, const char *group, const char *key, const Bytes &bytes) {
    gchar *encoded = g_base64_encode(bytes.data(), bytes.size());
    g_key_file_set_string(file, group, key, encoded);
    g_free(encoded);
}

Bytes getBytes(GKeyFile *file, const char *group, const char *key) {
    gchar *encoded = g_key_file_get_string(file, group, key, nullptr);
    if (!encoded) return {};
    gsize size = 0;
    guchar *bytes = g_base64_decode(encoded, &size);
    Bytes result;
    if (size) result.assign(bytes, bytes + size);
    g_free(bytes);
    g_free(encoded);
    return result;
}

// A pattern block is a sequence of length-prefixed, four-byte-aligned records. Copy the
// original record for this identifier so indexed colours and channel data travel losslessly.
std::span<const uint8_t> patternRecordIn(std::span<const uint8_t> block, const std::string &id) {
    auto word = [](const uint8_t *p) {
        return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
    };
    while (block.size() >= 4) {
        const size_t length = word(block.data());
        if (length > block.size() - 4 || length < 17) break;
        auto record = block.subspan(4, length);
        const size_t name = word(record.data() + 12);
        if (name <= (length - 17) / 2) {
            const size_t pos = 16 + 2 * name;
            if (word(record.data()) == 1 && record[pos] == id.size() && id.size() <= length - pos - 1 &&
                !memcmp(record.data() + pos + 1, id.data(), id.size()))
                return block.first(length + 4);
        }
        const size_t padded = (length + 3) & ~size_t(3);
        if (padded > block.size() - 4) break;
        block = block.subspan(4 + padded);
    }
    return {};
}

std::span<const uint8_t> documentRecord(const DocumentState &state, const std::string &id) {
    if (state.patterns)
        if (auto record = patternRecordIn(*state.patterns, id); !record.empty()) return record;
    if (state.psd)
        for (const auto &block : state.psd->globals)
            if (block.key == "Patt" || block.key == "Pat2" || block.key == "Pat3")
                if (auto record = patternRecordIn(block.data, id); !record.empty()) return record;
    return {};
}

void appendRecord(Bytes &block, std::span<const uint8_t> record) {
    block.insert(block.end(), record.begin(), record.end());
    while (block.size() % 4) block.push_back(0);
}

void patternIds(const psd::Descriptor &d, std::set<std::string> &ids) {
    const auto id = d.text("Idnt");
    if (!id.empty()) ids.insert(id);
    for (const auto &[key, value] : d.items) {
        if (value.object) patternIds(*value.object, ids);
        for (const auto &element : value.list)
            if (element.object) patternIds(*element.object, ids);
    }
}

// The old engine stored named controls and two colour swatches per effect in a GLib key file.
std::shared_ptr<psd::Descriptor> legacyStyle(GKeyFile *file, const char *group, const DocumentState &target, int &patternIndex) {
    double angle = target.globalAngle;
    auto style = se::read(nullptr);
    se::setVisible(*style, !g_key_file_get_boolean(file, group, "effects-hidden", nullptr));
    for (int kind = 0; kind < se::kCount; ++kind) {
        auto key = [kind](const char *field) { return "k" + std::to_string(kind) + "_" + field; };
        if (!g_key_file_get_boolean(file, group, key("on").c_str(), nullptr)) continue;
        se::setEnabled(*style, kind, true);
        double radius = 5, grow = 0;
        double x = NAN, y = NAN;
        bool hasSize = false;
        if (kind == se::kPatternOverlay) patternIndex = 0;
        gchar **props = g_key_file_get_string_list(file, group, key("props").c_str(), nullptr, nullptr);
        for (gchar **p = props; p && *p; ++p) {
            const char *equals = strchr(*p, '=');
            if (!equals) continue;
            char *end = nullptr;
            double value = g_ascii_strtod(equals + 1, &end);
            if (end == equals + 1 || *end || !std::isfinite(value)) continue;
            const std::string prop(*p, equals - *p);
            if (prop == "radius" || prop == "grow-radius") {
                if (prop == "radius") radius = std::max(0.0, value);
                else grow = std::max(0.0, value);
                hasSize = true;
            } else if ((kind == se::kDropShadow || kind == se::kInnerShadow) && (prop == "x" || prop == "y")) {
                if (prop == "x") x = value;
                else y = value;
            } else if (kind == se::kPatternOverlay && prop == "index") {
                if (value >= 0 && value <= G_MAXINT) patternIndex = int(value);
            } else {
                se::set(*style, kind, prop, value, &angle);
            }
        }
        g_strfreev(props);
        if (std::isfinite(x) || std::isfinite(y)) {
            double direction = angle;
            se::get(*style, kind, "light-angle", angle, &direction);
            if (!std::isfinite(x)) se::get(*style, kind, "x", angle, &x);
            if (!std::isfinite(y)) se::get(*style, kind, "y", angle, &y);
            const double distance = std::hypot(x, y);
            if (distance > 0) direction = std::atan2(y, -x) * 180 / G_PI;
            se::setOffset(*style, kind, direction, distance, nullptr);
        }
        if (hasSize) {
            if (kind == se::kInnerShadow && grow <= 1) grow = 0;   // the old control's minimum meant no choke
            se::set(*style, kind, "radius", radius, nullptr);
            se::set(*style, kind, "grow-radius", grow, nullptr);
        }
        for (int which = 0; which < 2; ++which) {
            gsize count = 0;
            double *rgb = g_key_file_get_double_list(file, group, key(which ? "rgb2" : "rgb").c_str(), &count, nullptr);
            if (count == 3 && std::isfinite(rgb[0]) && std::isfinite(rgb[1]) && std::isfinite(rgb[2])) {
                target.encoding->convertSrgbSwatch(rgb, true);
                se::setColour(*style, kind, which, rgb);
            }
            g_free(rgb);
        }
        for (auto [saved, prop] : {std::pair{"fxop", "fx-opacity"}, std::pair{"fxblend", "fx-blend"}}) {
            GError *error = nullptr;
            double value = g_key_file_get_double(file, group, key(saved).c_str(), &error);
            if (!error && std::isfinite(value)) se::set(*style, kind, prop, value, &angle);
            g_clear_error(&error);
        }
        if (g_key_file_get_boolean(file, group, key("disabled").c_str(), nullptr)) se::setEnabled(*style, kind, false);
    }
    return style;
}

}  // namespace

std::vector<std::string> names() {
    auto list = groups(readFile(libraryPath()).get());
    for (auto &name : list) name.erase(0, sizeof(prefix) - 1);
    return list;
}

bool save(const std::string &name, const DocumentState &state, const psd::Descriptor &style) {
    if (name.empty() || !g_utf8_validate(name.c_str(), -1, nullptr) ||
        std::any_of(name.begin(), name.end(), [](unsigned char c) { return c < 32 || c == 127 || c == '[' || c == ']'; }))
        return false;
    std::set<std::string> ids;
    patternIds(style, ids);
    Bytes tiles;
    for (const auto &id : ids)
        if (auto record = documentRecord(state, id); !record.empty()) appendRecord(tiles, record);
    const std::string group = prefix + name;
    return update([&](GKeyFile *file) {
        putBytes(file, group.c_str(), "effects", se::write(style));
        if (tiles.empty()) g_key_file_remove_key(file, group.c_str(), "patterns", nullptr);
        else putBytes(file, group.c_str(), "patterns", tiles);
        return true;
    });
}

std::shared_ptr<psd::Descriptor> load(int index, DocumentState &target, int &legacyPatternIndex) {
    legacyPatternIndex = -1;
    auto file = readFile(libraryPath());
    const auto list = groups(file.get());
    if (index < 0 || size_t(index) >= list.size()) return nullptr;
    const char *group = list[index].c_str();
    auto style = se::read(nullptr);
    if (g_key_file_has_key(file.get(), group, "effects", nullptr)) {
        const auto bytes = getBytes(file.get(), group, "effects");
        style = se::read(&bytes);
    } else {
        style = legacyStyle(file.get(), group, target, legacyPatternIndex);
    }
    bool any = false;
    for (int k = 0; k < se::kCount; ++k) any |= se::present(*style, k);
    if (!any) return nullptr;
    const auto tiles = getBytes(file.get(), group, "patterns");
    if (!tiles.empty()) {
        std::set<std::string> ids;
        patternIds(*style, ids);
        std::shared_ptr<Bytes> added;
        for (const auto &id : ids) {
            if (!documentRecord(target, id).empty()) continue;
            if (auto record = patternRecordIn(tiles, id); !record.empty()) {
                if (!added) added = std::make_shared<Bytes>(target.patterns ? *target.patterns : Bytes{});
                appendRecord(*added, record);
            }
        }
        if (added) target.patterns = std::move(added);
    }
    return style;
}

bool erase(int index) {
    return update([&](GKeyFile *file) {
        const auto list = groups(file);
        return index >= 0 && size_t(index) < list.size() && g_key_file_remove_group(file, list[index].c_str(), nullptr);
    });
}

}  // namespace oma::core::stylepresets
