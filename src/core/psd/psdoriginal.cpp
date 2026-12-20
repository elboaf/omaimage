#include "psdoriginal.h"
#include "nativecolour.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <glib.h>
#include <sys/stat.h>
#include <unistd.h>

namespace oma::core {
namespace {
constexpr char marker[] = "OmaImage-native-settings-v1";
// 8BIM, plug-in resource 4996, empty padded Pascal name.
constexpr uint8_t record[] = {'8','B','I','M',0x13,0x84,0,0};
uint32_t word(const uint8_t *p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }
void put(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; ++i) p[i] = uint8_t(v >> (24 - 8*i)); }
bool resourceBounds(psd::Span bytes, std::size_t &at, std::size_t &end) {
    if (bytes.size < 34 || word(bytes.data + 26) > bytes.size - 34) return false;
    at = 30u + std::size_t(word(bytes.data + 26));
    if (word(bytes.data + at) > bytes.size - at - 4) return false;
    end = at + 4 + word(bytes.data + at);
    return true;
}
}

bool preservesNativeMode(int mode) {
    return mode == psd::kCMYK || mode == psd::kLab || mode == psd::kIndexed ||
           mode == psd::kMultichannel || mode == psd::kBitmap || mode == psd::kDuotone;
}

NativeSaveSettings nativeSaveSettings(const psd::PsdFile &file) {
    if (!preservesNativeMode(file.mode()) || file.resources().empty()) return {};
    const auto &r = file.resources().back();
    if (r.id != 4996 || r.data.size < sizeof(marker) + 5 || std::memcmp(r.data.data, marker, sizeof(marker))) return {};
    const auto bytes = file.bytes();
    std::size_t at, end;
    if (!resourceBounds(bytes, at, end)) return {};
    const std::size_t payload = std::size_t(r.data.data - bytes.data);
    if (payload < at + 4 + 12 || payload + r.data.size + (r.data.size & 1) != end ||
        std::memcmp(bytes.data + payload - 12, record, sizeof(record))) return {};
    const uint8_t *p = r.data.data + sizeof(marker);
    const std::size_t n = word(p + 1);
    if (*p > 1 || n > r.data.size - sizeof(marker) - 5 || (n && !*p)) return {};
    NativeSaveSettings result;
    result.pinnedCmyk = *p != 0;
    result.profile.assign(p + 5, p + 5 + n);
    if (n && !nativecolour::isCmykProfile(result.profile)) return {};
    result.metadata.assign(reinterpret_cast<const char *>(p + 5 + n), r.data.size - sizeof(marker) - 5 - n);
    const std::size_t start = payload - 12;
    auto base = std::make_shared<std::vector<uint8_t>>();
    base->reserve(bytes.size - (end - start));
    base->insert(base->end(), bytes.data, bytes.data + start);
    base->insert(base->end(), bytes.data + end, bytes.data + bytes.size);
    put(base->data() + at, uint32_t(start - at - 4));
    result.original = std::move(base);
    return result;
}

bool writeOriginalPsd(const OriginalPsd &original, const DocumentState &state, const std::string &path, std::string *error) {
    const psd::Span bytes{original.bytes.get(), original.size};
    const auto *assumed = nativecolour::assumption(state);
    if (!assumed && state.colourMetadata == original.colourMetadata) return publishPsd(path, {bytes}, error);
    // Append only what the original cannot express. The four-byte section size
    // and this last resource are the only differences from the opened file.
    std::size_t at, end;
    const std::size_t profileSize = assumed ? assumed->size() : 0;
    const uint64_t payload = sizeof(marker) + 5ull + profileSize + state.colourMetadata.size();
    const uint64_t extra = 12 + payload + (payload & 1);
    if (!resourceBounds(bytes, at, end) || extra + (end - at - 4) > UINT32_MAX) {
        if (error) *error = "The original PSD image resources cannot hold the working colour settings.";
        return false;
    }
    std::vector<uint8_t> block(std::size_t(extra), 0);
    std::copy(std::begin(record), std::end(record), block.begin());
    put(block.data() + 8, uint32_t(payload));
    uint8_t *p = block.data() + 12;
    std::memcpy(p, marker, sizeof(marker)); p += sizeof(marker);
    *p++ = assumed != nullptr;
    put(p, uint32_t(profileSize)); p += 4;
    if (profileSize) std::memcpy(p, assumed->data(), profileSize);
    std::memcpy(p + profileSize, state.colourMetadata.data(), state.colourMetadata.size());
    uint8_t length[4]; put(length, uint32_t(end - at - 4 + extra));
    return publishPsd(path, {{bytes.data, at}, {length, 4}, {bytes.data + at + 4, end - at - 4},
                            {block.data(), block.size()}, {bytes.data + end, bytes.size - end}}, error);
}

// A failed write must leave the existing file intact, including for an in-place Save.
bool publishPsd(const std::string &path, const std::vector<psd::Span> &parts, std::string *error) {
    std::string tmp = path + ".saving-XXXXXX";
    const int fd = g_mkstemp_full(tmp.data(), O_RDWR | O_CLOEXEC, 0666);
    if (fd < 0) { if (error) *error = "The file could not be created."; return false; }
#if !defined(_WIN32)
    struct stat existing;
    if (::stat(path.c_str(), &existing) == 0) ::fchmod(fd, existing.st_mode & 07777);
#endif
    std::FILE *f = ::fdopen(fd, "wb");
    bool ok = f != nullptr;
    if (f) {
        for (const auto &s : parts) if (s.size && std::fwrite(s.data, 1, s.size, f) != s.size) { ok = false; break; }
        if (std::fclose(f) != 0) ok = false;
    } else ::close(fd);
    if (ok && std::rename(tmp.c_str(), path.c_str()) == 0) return true;
    std::remove(tmp.c_str());
    if (error) *error = "The file could not be written.";
    return false;
}
} // namespace oma::core
