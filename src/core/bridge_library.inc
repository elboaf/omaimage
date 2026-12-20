// What the Brushes, Patterns and Gradients panels share: a library of stock resources and the
// user's own files in a folder of the engine's profile, saved whole or not at all.
// Included at the end of bridge_core.cpp, before the libraries themselves.

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <filesystem>
#include <fstream>

#include "paint.h"

namespace oma::core {

// A library entry. Entries never change: saving over one puts a new entry in its place.
template <class T>
struct Resource {
    T data;
    std::string file;      // empty for a stock resource
    bool stock = false;
    // Brush tips prepared for painting, one per frame, made when first painted.
    mutable std::vector<std::shared_ptr<const TipImage>> images;
};

}  // namespace oma::core

namespace bridge {

namespace fs = std::filesystem;

bool strokeActive();   // bridge_paint.inc

// The engine's profile: what the launcher names, else the user's configuration folder.
inline std::string profileDir() {
    for (const char *name : {"GIMP3_DIRECTORY", "OMAIMAGE_GIMP_DIR"})
        if (const char *v = std::getenv(name); v && *v) return v;
    const char *config = std::getenv("XDG_CONFIG_HOME");
    const char *home = std::getenv("HOME");
    return (config && *config ? std::string(config) : std::string(home ? home : ".") + "/.config") + "/omaimage/engine";
}

inline bool readWhole(const fs::path &path, std::string *out, std::uintmax_t limit = 512ull << 20) {
    std::error_code ec;
    const auto size = fs::file_size(path, ec);
    if (ec || size > limit) return false;
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    out->assign(std::size_t(size), '\0');
    return bool(in.read(out->data(), std::streamsize(size)));
}

inline std::string lowerExtension(const fs::path &path) {
    std::string ext = path.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    return ext;
}

inline bool validUtf8Name(const std::string &s) {
    for (std::size_t i = 0; i < s.size();) {
        const uint8_t c = uint8_t(s[i]);
        const int extra = c < 0x80 ? 0 : (c >> 5) == 6 ? 1 : (c >> 4) == 14 ? 2 : (c >> 3) == 30 ? 3 : -1;
        if (extra < 0 || (c < 0x20 && c != '\t')) return false;
        for (int k = 1; k <= extra; ++k)
            if (i + std::size_t(k) >= s.size() || (uint8_t(s[i + std::size_t(k)]) >> 6) != 2) return false;
        i += std::size_t(extra) + 1;
    }
    return true;
}

inline void say(char *message, int size, const std::string &text) {
    if (message && size > 0) {
        std::strncpy(message, text.c_str(), std::size_t(size) - 1);
        message[size - 1] = 0;
    }
}

// Writes a file whole or not at all: a private temporary beside it, then renamed into place.
inline bool writeAtomically(const fs::path &target, const std::string &bytes) {
    const std::string temp = (target.parent_path() / ("." + target.filename().string() + ".XXXXXX")).string();
    std::vector<char> name(temp.begin(), temp.end());
    name.push_back('\0');
    const int fd = mkstemp(name.data());
    if (fd < 0) return false;
    bool ok = true;
    for (std::size_t done = 0; ok && done < bytes.size();) {
        const ssize_t n = ::write(fd, bytes.data() + done, bytes.size() - done);
        if (n <= 0) ok = false;
        else done += std::size_t(n);
    }
    ok = ok && ::fsync(fd) == 0;
    ok = ::close(fd) == 0 && ok;
    ok = ok && ::chmod(name.data(), 0644) == 0;
    ok = ok && std::rename(name.data(), target.string().c_str()) == 0;
    if (!ok) ::unlink(name.data());
    return ok;
}

// A private recovery snapshot: a new file, never one that exists.
inline bool writeExclusive(const char *path, const std::string &bytes) {
    const int fd = bytes.empty() ? -1 : ::open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    bool ok = fd >= 0;
    for (std::size_t done = 0; ok && done < bytes.size();) {
        const ssize_t n = ::write(fd, bytes.data() + done, bytes.size() - done);
        if (n <= 0) ok = false;
        else done += std::size_t(n);
    }
    if (fd >= 0) {
        ok = ::close(fd) == 0 && ok;
        if (!ok) ::unlink(path);
    }
    return ok;
}

// A snapshot's bytes: an absolute path to a regular file (never a link), not empty, of the
// expected extension.
inline bool readSnapshot(const char *path, const std::vector<std::string> &extensions, std::string *bytes) {
    struct stat info {};
#if defined(_WIN32)
    const bool absolute = std::string_view(path).size() > 2 && path[1] == ':' && (path[2] == '/' || path[2] == '\\');
#else
    const bool absolute = path && path[0] == '/';
#endif
    if (!path || !absolute || std::find(extensions.begin(), extensions.end(), lowerExtension(path)) == extensions.end()) return false;
    return ::lstat(path, &info) == 0 && S_ISREG(info.st_mode) && info.st_size > 0 && readWhole(path, bytes);
}

// The visible image, or what the selection covers of it through its softness, as linear sRGB:
// what a brush tip or a pattern is made from. A brush tip is at most 4096 pixels a side; a pattern
// 10,000 a side and 64 million pixels.
inline float *captureImage(int selection, bool tip, int *w, int *h, char *message, int size) {
    if (w) *w = 0;
    if (h) *h = 0;
    Document *d = doc();
    int x = 0, y = 0, width = d ? d->state().width : 0, height = d ? d->state().height : 0;
    const char *error = nullptr;
    if (!d) error = "Open an image before capturing a library resource.";
    else if (strokeActive() || d->state().quickMask) error = "Finish painting and leave Quick Mask before capturing the image.";
    else if (selection && !oma_sel_bounds(&x, &y, &width, &height)) error = "Make a selection first, or choose the whole image.";
    else if (tip && (width < 1 || height < 1 || width > 4096 || height > 4096))
        error = "Brush tips can be up to 4,096 pixels on either side. Select a smaller area.";
    else if (width < 1 || height < 1 || width > 10000 || height > 10000 || uint64_t(width) * height > 64000000)
        error = "Patterns can be up to 10,000 pixels on either side and 64 million pixels in total. Select a smaller area.";
    if (error) {
        say(message, size, error);
        return nullptr;
    }
    auto *pixels = static_cast<float *>(std::malloc(std::size_t(width) * height * 4 * sizeof(float)));
    if (!pixels) {
        say(message, size, "Not enough memory to capture this image.");
        return nullptr;
    }
    if (oma_doc_read_linear(x, y, width, height, pixels)) {
        say(message, size, "Could not read the visible image. Try capturing it again.");
        std::free(pixels);
        return nullptr;
    }
    if (selection) {
        const Coverage within = readSelection(d->state().selection, {x, y, width, height});
        for (int row = 0; row < height; ++row)
            for (int col = 0; col < width; ++col)
                pixels[(std::size_t(row) * width + col) * 4 + 3] *= std::clamp(within.at(x + col, y + row), 0.f, 1.f);
    }
    if (w) *w = width;
    if (h) *h = height;
    return pixels;
}

// What a library needs to know about its kind of resource (specialised beside each library).
template <class T>
struct Traits;

template <class T>
struct Library {
    using Ptr = std::shared_ptr<const Resource<T>>;
    bool loaded = false;
    std::vector<Ptr> entries;
    Ptr current;

    std::string folder() const { return profileDir() + "/" + Traits<T>::folder; }

    // Stock first, then the user's by name.
    void sort() {
        std::stable_sort(entries.begin(), entries.end(), [](const Ptr &a, const Ptr &b) {
            if (a->stock != b->stock) return a->stock;
            if (a->stock) return false;
            std::string x = Traits<T>::name(a->data), y = Traits<T>::name(b->data);
            for (auto *s : {&x, &y}) std::transform(s->begin(), s->end(), s->begin(), [](unsigned char c) { return char(std::tolower(c)); });
            return x != y ? x < y : a->file < b->file;
        });
    }
    // Every resource a file holds.
    std::vector<Ptr> loadFile(const fs::path &path) const {
        std::vector<Ptr> out;
        for (T &item : Traits<T>::read(path)) {
            auto entry = std::make_shared<Resource<T>>();
            entry->data = std::move(item);
            entry->file = path.string();
            out.push_back(std::move(entry));
        }
        return out;
    }
    // Read the folder (with its subfolders) the first time the library is asked for.
    Library &get() {
        if (loaded) return *this;
        loaded = true;
        for (T &item : Traits<T>::stock()) {
            auto entry = std::make_shared<Resource<T>>();
            entry->data = std::move(item);
            entry->stock = true;
            entries.push_back(std::move(entry));
        }
        std::error_code ec;
        std::vector<fs::path> files;
        for (fs::recursive_directory_iterator it(folder(), fs::directory_options::skip_permission_denied, ec), end; !ec && it != end;
             it.increment(ec))
            if (it->is_regular_file(ec)) files.push_back(it->path());
        std::sort(files.begin(), files.end());
        for (const fs::path &path : files)
            for (Ptr &entry : loadFile(path)) entries.push_back(std::move(entry));
        sort();
        if (!entries.empty()) current = entries.front();
        return *this;
    }
    int count() { return int(get().entries.size()); }
    Ptr at(int i) {
        get();
        return i >= 0 && i < int(entries.size()) ? entries[std::size_t(i)] : nullptr;
    }
    int index(const Ptr &entry) {
        get();
        for (std::size_t i = 0; i < entries.size(); ++i)
            if (entries[i] == entry) return int(i);
        return -1;
    }
    bool inFolder(const std::string &file) const {
        if (file.empty()) return false;
        std::error_code ec;
        const fs::path base = fs::weakly_canonical(folder(), ec);
        const fs::path path = fs::weakly_canonical(file, ec);
        if (ec) return false;
        const auto rel = path.lexically_relative(base);
        return !rel.empty() && *rel.begin() != "..";
    }
    bool deletable(int i) {
        const Ptr entry = at(i);
        return entry && !entry->stock && inFolder(entry->file);
    }
    // Removes the file, and with it every resource the file held.
    int remove(int i) {
        if (!deletable(i)) return 1;
        const std::string file = entries[std::size_t(i)]->file;
        std::error_code ec;
        if (!fs::remove(file, ec) || ec) {
            refuse(std::string("The ") + Traits<T>::noun + " file could not be removed.");
            return 1;
        }
        dropFile(file);
        return 0;
    }
    void dropFile(const std::string &file) {
        entries.erase(std::remove_if(entries.begin(), entries.end(), [&](const Ptr &e) { return e->file == file; }), entries.end());
        if (index(current) < 0) current = entries.empty() ? nullptr : entries.front();
    }
    // A copy goes into the folder, so it is there next time. The first resource it holds, or null.
    Ptr import(const char *path) {
        if (!path || !*path) return nullptr;
        const fs::path source(path);
        std::string bytes;
        if (!readWhole(source, &bytes)) {
            refuse(std::string("The ") + Traits<T>::noun + " file could not be read.");
            return nullptr;
        }
        if (Traits<T>::read(source).empty()) {
            refuse(Traits<T>::unreadable);
            return nullptr;
        }
        std::error_code ec;
        fs::create_directories(folder(), ec);
        // A file of that name already in the folder is kept: the same bytes are that file, anything
        // else goes in beside it under a free name.
        fs::path target = fs::path(folder()) / source.filename();
        std::string held;
        bool same = false;
        for (int n = 2; fs::exists(target, ec) || fs::is_symlink(target, ec); ++n) {
            if ((same = readWhole(target, &held) && held == bytes)) break;
            target = fs::path(folder()) / (source.stem().string() + "-" + std::to_string(n) + source.extension().string());
        }
        if (!same && !writeAtomically(target, bytes)) {
            refuse(std::string("The ") + Traits<T>::noun + " could not be copied into its library folder.");
            return nullptr;
        }
        get();
        dropFile(target.string());
        const std::vector<Ptr> added = loadFile(target);
        for (const Ptr &entry : added) entries.push_back(entry);
        sort();
        if (index(current) < 0) current = entries.front();
        return added.empty() ? nullptr : added.front();
    }
    // A new file name in the folder for a resource called name.
    fs::path newPath(const std::string &name, const char *extension) const {
        std::string stem;
        for (unsigned char c : name) stem.push_back(c < 32 || c == '/' || c == '\\' || c == 127 ? '-' : char(c));
        while (!stem.empty() && (stem.front() == ' ' || stem.front() == '.')) stem.erase(stem.begin());
        if (stem.size() > 64) stem.resize(64);
        // Never end inside a UTF-8 sequence.
        while (!stem.empty() && (uint8_t(stem.back()) & 0xc0) == 0x80) stem.pop_back();
        if (!stem.empty() && uint8_t(stem.back()) >= 0xc0) stem.pop_back();
        if (stem.empty()) stem = Traits<T>::noun;
        const fs::path base = folder();
        fs::path path = base / (stem + extension);
        std::error_code ec;
        for (int n = 2; fs::exists(path, ec) || fs::is_symlink(path, ec); ++n) path = base / (stem + "-" + std::to_string(n) + extension);
        return path;
    }
    // Whether a draft taken from source can be written back over it: still in the library, in the
    // folder, in its own native format.
    bool canUpdate(const Ptr &source, const T &draft) {
        if (!source || source->stock || index(source) < 0 || !inFolder(source->file)) return false;
        return Traits<T>::sameKind(source->data, draft) && lowerExtension(source->file) == Traits<T>::extension(draft);
    }
    // Saves a draft as name: over its source when asked and possible, else as a new file. The
    // saved entry, or null with a message (the draft and the library unchanged).
    Ptr save(const T &draft, const Ptr &source, bool asCopy, const char *name, char *message, int size) {
        say(message, size, "");
        const bool update = !asCopy && canUpdate(source, draft);
        if (source && !asCopy && !update) {
            say(message, size, std::string("This ") + Traits<T>::noun +
                                   " is no longer available for updating. Open it again or duplicate it to save a copy.");
            return nullptr;
        }
        const std::string label = name ? name : "";
        if (label.empty() || label.size() > 255 || label.find_first_of("\r\n") != std::string::npos || !validUtf8Name(label)) {
            say(message, size, std::string("Enter a ") + Traits<T>::noun + " name of at most 255 UTF-8 bytes on one line.");
            return nullptr;
        }
        get();
        for (const Ptr &entry : entries)
            if ((!update || entry != source) && Traits<T>::name(entry->data) == label) {
                say(message, size, std::string("A ") + Traits<T>::noun + " already has this name. Choose another name.");
                return nullptr;
            }
        auto saved = std::make_shared<Resource<T>>();
        saved->data = draft;
        Traits<T>::rename(saved->data, label);
        const std::string bytes = Traits<T>::write(saved->data);
        if (bytes.empty()) {
            say(message, size, std::string("This ") + Traits<T>::noun + " is beyond what its file can hold. Your draft is still available.");
            return nullptr;
        }
        std::error_code ec;
        fs::create_directories(folder(), ec);
        const fs::path target = update ? fs::path(source->file) : newPath(label, Traits<T>::extension(saved->data));
        if (!writeAtomically(target, bytes)) {
            say(message, size, std::string("Could not save the ") + Traits<T>::noun + ". Check that the " + Traits<T>::noun +
                                   " library folder is writable and try again. Your draft is still available.");
            return nullptr;
        }
        saved->file = target.string();
        if (update) {
            for (Ptr &entry : entries)
                if (entry == source) entry = saved;
            if (current == source) current = saved;
        } else {
            entries.push_back(saved);
        }
        sort();
        return saved;
    }
};

}  // namespace
