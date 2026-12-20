#include "surface.h"
#include "scratcherror.h"

#include <fcntl.h>
#include <cerrno>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>

namespace oma::core {

Rect Rect::intersected(const Rect &o) const {
    const int left = std::max(x, o.x), top = std::max(y, o.y);
    const int right = std::min<long long>(x + (long long)w, o.x + (long long)o.w);
    const int bottom = std::min<long long>(y + (long long)h, o.y + (long long)o.h);
    if (right <= left || bottom <= top) return {};
    return {left, top, right - left, bottom - top};
}

Rect Rect::united(const Rect &o) const {
    if (empty()) return o;
    if (o.empty()) return *this;
    const int left = std::min(x, o.x), top = std::min(y, o.y);
    const int right = std::max(x + w, o.x + o.w), bottom = std::max(y + h, o.y + o.h);
    return {left, top, right - left, bottom - top};
}

static constexpr std::size_t kTileBytes = kTileSamples * sizeof(float);

// Each volume owns its own free list. A swapped tile retains the file
// even if Preferences removes that volume while the document is open.
struct TileSwapFile {
    std::string folder;
    // Set when the platform cannot unlink an open file: the name is removed
    // when this volume closes instead (Windows).
    std::string linked;
    int fd = -1;
    long long slots = 0;
    std::vector<long long> freeSlots;
    explicit TileSwapFile(std::string path) : folder(std::move(path)) {}
    ~TileSwapFile() {
        if (fd >= 0) close(fd);
        if (!linked.empty()) unlink(linked.c_str());
    }

    long long write(const float *samples) {
        if (fd < 0) {
            fd = open(folder.c_str(), O_TMPFILE | O_RDWR | O_CLOEXEC, 0600);
            if (fd < 0) {
                std::string name = folder + "/omaimage-tiles-XXXXXX";
                fd = mkostemp(name.data(), O_CLOEXEC);
                if (fd < 0) return -1;
#if defined(_WIN32)
                // Windows cannot delete an open file: keep the name and
                // remove it when this volume closes.
                linked = name;
#else
                if (unlink(name.c_str())) { close(fd); fd = -1; return -1; }
#endif
            }
        }
        const long long slot = freeSlots.empty() ? slots : freeSlots.back();
        const auto *from = reinterpret_cast<const char *>(samples);
        for (std::size_t done = 0; done < kTileBytes;) {
            const ssize_t n = pwrite(fd, from + done, kTileBytes - done, off_t(slot) * off_t(kTileBytes) + off_t(done));
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return -1;
            done += std::size_t(n);
        }
        if (freeSlots.empty()) ++slots;
        else freeSlots.pop_back();
        return slot;
    }
};

// Every tile with pixels, resident or swapped. Eviction walks it like a clock.
struct TileStore {
    std::mutex lock;
    std::vector<const Tile *> tiles;
    std::size_t hand = 0;
    std::atomic<std::size_t> total{0}, resident{0}, budget{std::size_t(-1)};
    std::atomic<std::size_t> writes{0}, reads{0};
    std::vector<std::shared_ptr<TileSwapFile>> files;
    std::string lastWrite;

    // Never destroyed: documents may outlive every other static at exit.
    static TileStore &get() {
        static TileStore *store = new TileStore;
        return *store;
    }

    void configure(const std::vector<std::string> &paths) {
        std::vector<std::shared_ptr<TileSwapFile>> next;
        for (const auto &path : paths) {
            auto found = std::find_if(files.begin(), files.end(), [&](const auto &f) { return f->folder == path; });
            next.push_back(found != files.end() ? *found : std::make_shared<TileSwapFile>(path));
        }
        files.swap(next);
    }

    void releaseSlot(const Tile *tile) {
        if (tile->m_swapSlot < 0) return;
        tile->m_swapFile->freeSlots.push_back(tile->m_swapSlot);
        tile->m_swapSlot = -1;
        tile->m_swapFile.reset();
    }

    void add(const Tile *tile) {
        std::lock_guard guard(lock);
        tile->m_registry = tiles.size();
        tiles.push_back(tile);
    }

    void remove(const Tile *tile) {
        std::lock_guard guard(lock);
        if (tile->m_registry < tiles.size()) {
            tiles[tile->m_registry] = tiles.back();
            tiles[tile->m_registry]->m_registry = tile->m_registry;
            tiles.pop_back();
        }
        tile->m_registry = std::size_t(-1);
        releaseSlot(tile);
    }

    // Called with lock held. Writes one unpinned, not recently used tile out.
    bool evictOne(std::unique_ptr<float[]> *reuse = nullptr) {
        if (tiles.empty()) return false;
        if (files.empty()) {
            const char *tmp = getenv("TMPDIR");
#if defined(_WIN32)
            const char *fallback = getenv("TEMP");
            configure({tmp && *tmp ? tmp : fallback && *fallback ? fallback : "C:/Windows/Temp"});
#else
            configure({tmp && *tmp ? tmp : "/tmp"});
#endif
        }
        for (std::size_t tried = 0; tried < tiles.size() * 2; ++tried) {
            if (hand >= tiles.size()) hand = 0;
            const Tile *tile = tiles[hand++];
            float *samples = tile->m_samples.load(std::memory_order_acquire);
            if (!samples) continue;
            if (tile->m_referenced.exchange(false, std::memory_order_relaxed)) continue;
            int unpinned = 0;
            if (!tile->m_pins.compare_exchange_strong(unpinned, -1, std::memory_order_acq_rel)) continue;
            // Unpinned tiles are not written to, so a swapped copy stays valid
            // for as long as nobody pins the tile for writing.
            if (tile->m_swapSlot < 0) {
                for (const auto &file : files) {
                    const auto slot = file->write(samples);
                    if (slot < 0) continue;
                    tile->m_swapFile = file;
                    tile->m_swapSlot = slot;
                    lastWrite = file->folder;
                    writes++;
                    break;
                }
                if (tile->m_swapSlot < 0) {
                    tile->m_pins.store(0, std::memory_order_release);
                    return false; // Every destination failed. Keep these pixels in RAM.
                }
            }
            tile->m_samples.store(nullptr, std::memory_order_release);
            if (reuse) reuse->reset(samples);
            else delete[] samples;
            resident -= kTileBytes;
            tile->m_pins.store(0, std::memory_order_release);
            return true;
        }
        return false;
    }

    // Transfer a victim's allocation directly to the next tile. Repeated
    // cross-thread free/allocate cycles can otherwise leave whole tile sets
    // cached in allocator arenas even though resident is within budget.
    std::unique_ptr<float[]> acquireLocked() {
        std::unique_ptr<float[]> buffer;
        if (resident.load(std::memory_order_relaxed) >= budget.load(std::memory_order_relaxed))
            evictOne(&buffer);
        if (!buffer) buffer = std::make_unique_for_overwrite<float[]>(kTileSamples);
        return buffer;
    }

    std::unique_ptr<float[]> acquire() {
        if (resident.load(std::memory_order_relaxed) < budget.load(std::memory_order_relaxed))
            return std::make_unique_for_overwrite<float[]>(kTileSamples);
        std::lock_guard guard(lock);
        return acquireLocked();
    }

    void enforceBudget() {
        if (resident.load(std::memory_order_relaxed) <= budget.load(std::memory_order_relaxed)) return;
        std::lock_guard guard(lock);
        while (resident.load(std::memory_order_relaxed) > budget.load(std::memory_order_relaxed))
            if (!evictOne()) break;
    }

    void load(const Tile *tile) {
        std::lock_guard guard(lock);
        if (tile->m_samples.load(std::memory_order_acquire)) return;
        auto samples = acquireLocked();
        const off_t offset = off_t(tile->m_swapSlot) * off_t(kTileBytes);
        char *to = reinterpret_cast<char *>(samples.get());
        std::size_t done = 0;
        int retries = 2;
        while (done < kTileBytes) {
            const ssize_t n = pread(tile->m_swapFile->fd, to + done, kTileBytes - done, offset + off_t(done));
            if (n < 0 && errno == EINTR) continue;
            // Resume after a short read. Publish only a complete tile and
            // keep its slot intact so a later operation can retry the read.
            if (n <= 0) {
                const int error = n == 0 ? EIO : errno;
                if (retries-- > 0) continue;
                throw ScratchReadError(error, tile->m_swapFile->folder);
            }
            done += std::size_t(n);
        }
        resident += kTileBytes;
        reads++;
        tile->m_samples.store(samples.release(), std::memory_order_release);
    }
};

std::size_t tileBytes() { return TileStore::get().total.load(std::memory_order_relaxed); }
std::size_t residentTileBytes() { return TileStore::get().resident.load(std::memory_order_relaxed); }
std::size_t tileBudget() { return TileStore::get().budget.load(std::memory_order_relaxed); }
void setTileBudget(std::size_t bytes) {
    TileStore::get().budget.store(bytes, std::memory_order_relaxed);
    TileStore::get().enforceBudget();
}
void setTileSwapDirectory(const std::string &directory) {
    std::error_code ignored;
    if (!directory.empty()) std::filesystem::create_directories(directory, ignored);
    setTileSwapDirectories(directory.empty() ? std::vector<std::string>{} : std::vector<std::string>{directory});
}
void setTileSwapDirectories(const std::vector<std::string> &directories) {
    TileStore &store = TileStore::get();
    std::lock_guard guard(store.lock);
    store.configure(directories);
}
std::string activeTileSwapDirectory() {
    TileStore &store = TileStore::get();
    std::lock_guard guard(store.lock);
    return store.lastWrite;
}
TileSwapStats tileSwapStats() {
    TileStore &store = TileStore::get();
    std::lock_guard guard(store.lock);
    std::size_t slots = 0;
    for (const auto &file : store.files) slots += file->slots;
    return {store.writes.load(), store.reads.load(), slots};
}

float *Tile::pinSamples() const {
    if (!m_hasPixels) return nullptr;
    int current = m_pins.load(std::memory_order_acquire);
    for (;;) {
        if (current < 0) {       // being written out; the lock is held until it is done
            std::lock_guard guard(TileStore::get().lock);
            current = m_pins.load(std::memory_order_acquire);
            continue;
        }
        if (m_pins.compare_exchange_weak(current, current + 1, std::memory_order_acq_rel)) break;
    }
    m_referenced.store(true, std::memory_order_relaxed);
    float *samples = m_samples.load(std::memory_order_acquire);
    if (!samples) {
        try {
            TileStore::get().load(this);
            samples = m_samples.load(std::memory_order_acquire);
            TileStore::get().enforceBudget();
        } catch (...) {
            unpin(); // TilePin did not finish construction.
            throw;
        }
    }
    return samples;
}

void Tile::unpin() const {
    if (m_hasPixels) m_pins.fetch_sub(1, std::memory_order_acq_rel);
}

TilePin::TilePin(const Tile *tile) : m_tile(tile), m_samples(tile ? tile->pinSamples() : nullptr) {}
TilePin::~TilePin() {
    if (m_tile) m_tile->unpin();
}
TilePin &TilePin::operator=(TilePin &&other) noexcept {
    if (this != &other) {
        if (m_tile) m_tile->unpin();
        m_tile = other.m_tile;
        m_samples = other.m_samples;
        other.m_tile = nullptr;
        other.m_samples = nullptr;
    }
    return *this;
}

Tile::Tile(const Colour &solid) : m_solid(solid) {}

Tile::Tile(const Tile &other) : m_solid(other.m_solid) {
    TilePin source(&other);
    if (source.samples()) {
        auto samples = TileStore::get().acquire();
        std::memcpy(samples.get(), source.samples(), kTileBytes);
        m_samples.store(samples.release(), std::memory_order_release);
        m_hasPixels = true;
        TileStore &store = TileStore::get();
        store.total += kTileBytes;
        store.resident += kTileBytes;
        store.add(this);
        store.enforceBudget();
    }
}

Tile::~Tile() {
    if (!m_hasPixels) return;
    TileStore &store = TileStore::get();
    store.remove(this);
    store.total -= kTileBytes;
    if (float *samples = m_samples.load(std::memory_order_acquire)) {
        delete[] samples;
        store.resident -= kTileBytes;
    }
}

bool Tile::isSolid() const { return !m_hasPixels; }

TilePin Tile::materialize() {
    if (m_hasPixels) {
        // A swapped copy is stale as soon as this pin writes, so forget it.
        TilePin pin(this);
        TileStore &store = TileStore::get();
        std::lock_guard guard(store.lock);
        store.releaseSlot(this);
        return pin;
    }
    auto samples = TileStore::get().acquire();
    for (std::size_t i = 0; i < kTileSamples; i += 4) std::memcpy(samples.get() + i, m_solid.data(), sizeof(float) * 4);
    m_samples.store(samples.release(), std::memory_order_release);
    m_hasPixels = true;
    m_referenced.store(true, std::memory_order_relaxed);
    TileStore &store = TileStore::get();
    store.total += kTileBytes;
    store.resident += kTileBytes;
    TilePin pin(this);
    store.add(this);
    store.enforceBudget();
    return pin;
}

Surface::Surface(int width, int height)
    : m_width(std::max(width, 0)), m_height(std::max(height, 0)),
      m_columns((m_width + kTileSize - 1) / kTileSize), m_rows((m_height + kTileSize - 1) / kTileSize),
      m_tiles(std::size_t(m_columns) * m_rows) {}

Rect Surface::tileRect(int column, int row) const {
    return Rect{column * kTileSize, row * kTileSize, kTileSize, kTileSize}.intersected({0, 0, m_width, m_height});
}

Tile &Surface::unshared(int column, int row) {
    auto &slot = m_tiles[index(column, row)];
    if (!slot) {
        slot = std::make_shared<Tile>(Colour{0, 0, 0, 0});
    } else if (slot.use_count() > 1) {
        slot = std::make_shared<Tile>(*slot);
    }
    return const_cast<Tile &>(*slot);
}

TilePin Surface::writableTile(int column, int row) { return unshared(column, row).materialize(); }

void Surface::setSolidTile(int column, int row, const Colour &colour) {
    auto &slot = m_tiles[index(column, row)];
    if (colour == Colour{0, 0, 0, 0}) {
        slot.reset();
    } else {
        slot = std::make_shared<Tile>(colour);
    }
}

bool Surface::shareTileOverClear(const Surface &source, int column, int row) {
    if (m_width != source.m_width || m_height != source.m_height) return false;
    const auto &slot = source.m_tiles[index(column, row)];
    if (slot) {
        // Source-over preserves straight RGB at positive finite coverage. At zero
        // coverage it emits four positive zeros, including for hidden source RGB.
        const auto unchanged = [](const float *pixel) {
            constexpr Colour clear{};
            return (pixel[3] > 0.f && std::isfinite(pixel[3])) ||
                   std::memcmp(pixel, clear.data(), sizeof(float) * 4) == 0;
        };
        const TilePin pin(slot.get());
        if (const float *samples = pin.samples()) {
            const Rect piece = tileRect(column, row);
            for (int y = 0; y < piece.h; ++y) {
                const float *pixel = samples + std::size_t(y) * kTileSize * 4;
                for (int x = 0; x < piece.w; ++x, pixel += 4)
                    if (!unchanged(pixel)) return false;
            }
        } else if (!unchanged(slot->solid().data())) return false;
    }
    m_tiles[index(column, row)] = slot;
    return true;
}

void Surface::read(const Rect &rect, float *dest) const {
    if (rect.empty()) return;
    const std::size_t stride = std::size_t(rect.w) * 4;
    const Rect part = rect.intersected({0, 0, m_width, m_height});
    const bool cleared = !(part == rect);
    if (cleared) std::memset(dest, 0, stride * rect.h * sizeof(float));
    if (part.empty()) return;
    for (int row = part.y / kTileSize; row <= (part.y + part.h - 1) / kTileSize; ++row) {
        for (int column = part.x / kTileSize; column <= (part.x + part.w - 1) / kTileSize; ++column) {
            const Tile *t = tile(column, row);
            if (!t && cleared) continue;
            const Rect piece = tileRect(column, row).intersected(part);
            const int tx = piece.x - column * kTileSize, ty = piece.y - row * kTileSize;
            const TilePin pin(t);
            for (int yy = 0; yy < piece.h; ++yy) {
                float *out = dest + std::size_t(piece.y - rect.y + yy) * stride + std::size_t(piece.x - rect.x) * 4;
                if (!t) {
                    std::fill_n(out, std::size_t(piece.w) * 4, 0.f);
                } else if (pin.samples()) {
                    std::memcpy(out, pin.samples() + (std::size_t(ty + yy) * kTileSize + tx) * 4,
                                std::size_t(piece.w) * 4 * sizeof(float));
                } else {
                    for (int xx = 0; xx < piece.w; ++xx) std::memcpy(out + xx * 4, t->solid().data(), sizeof(float) * 4);
                }
            }
        }
    }
}

void Surface::write(const Rect &rect, const float *source, std::size_t rowSamples) {
    const Rect part = rect.intersected({0, 0, m_width, m_height});
    if (part.empty()) return;
    const std::size_t stride = rowSamples ? rowSamples : std::size_t(rect.w) * 4;
    for (int row = part.y / kTileSize; row <= (part.y + part.h - 1) / kTileSize; ++row) {
        for (int column = part.x / kTileSize; column <= (part.x + part.w - 1) / kTileSize; ++column) {
            const Rect piece = tileRect(column, row).intersected(part);
            const int tx = piece.x - column * kTileSize, ty = piece.y - row * kTileSize;
            const TilePin pin = writableTile(column, row);
            float *samples = pin.samples();
            for (int yy = 0; yy < piece.h; ++yy) {
                std::memcpy(samples + (std::size_t(ty + yy) * kTileSize + tx) * 4,
                            source + std::size_t(piece.y - rect.y + yy) * stride + std::size_t(piece.x - rect.x) * 4,
                            std::size_t(piece.w) * 4 * sizeof(float));
            }
        }
    }
}

void Surface::fill(const Rect &rect, const Colour &colour) {
    const Rect part = rect.intersected({0, 0, m_width, m_height});
    if (part.empty()) return;
    for (int row = part.y / kTileSize; row <= (part.y + part.h - 1) / kTileSize; ++row) {
        for (int column = part.x / kTileSize; column <= (part.x + part.w - 1) / kTileSize; ++column) {
            const Rect whole = tileRect(column, row);
            const Rect piece = whole.intersected(part);
            if (piece == whole) {
                setSolidTile(column, row, colour);
                continue;
            }
            const int tx = piece.x - column * kTileSize, ty = piece.y - row * kTileSize;
            const TilePin pin = writableTile(column, row);
            float *samples = pin.samples();
            for (int yy = 0; yy < piece.h; ++yy) {
                float *line = samples + (std::size_t(ty + yy) * kTileSize + tx) * 4;
                for (int xx = 0; xx < piece.w; ++xx) std::memcpy(line + xx * 4, colour.data(), sizeof(float) * 4);
            }
        }
    }
}

Colour Surface::pixel(int x, int y) const {
    Colour c{0, 0, 0, 0};
    read({x, y, 1, 1}, c.data());
    return c;
}

}  // namespace oma::core
