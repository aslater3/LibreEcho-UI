/*
 * Sendspin companion — durable blob store for the SDK's persistence keys.
 *
 * The SDK owns the keyspace and every blob's format; this is a plain byte
 * store kept in ONE file (default /data/libreecho/config/sendspin-state).
 * One plain file, not a directory: the boot-time data contract of older
 * images rejects unknown directories under config/, and a rollback must not
 * be blocked by state the newer image wrote.
 *
 *   * The file is 0600, owned by this user, and never a symlink; anything
 *     else is refused rather than trusted.
 *   * Format: a version line, then one "<key> <lowercase hex>" line per blob
 *     (an empty blob is "<key> "). Keys are the SDK's short [a-z0-9_] names.
 *     Anything that does not parse is corrupt: open() fails, so the caller
 *     fails closed instead of treating it as a first boot.
 *   * Every save/erase rewrites the whole file through a 0600 temporary in
 *     the same directory, fsync, rename and directory fsync, so a reader
 *     sees the old or the new state, never a torn one. Temporaries left by a
 *     crash are removed on open.
 *   * The blobs and the file text hold the player's keys, so every buffer of
 *     them is overwritten before it is freed. load() hands out a plain copy;
 *     wiping that one is up to the caller.
 *
 * No Sendspin SDK dependency; exercised by the dependency-free companion lane.
 */
#ifndef LIBREECHO_SENDSPIN_BLOB_STORE_H
#define LIBREECHO_SENDSPIN_BLOB_STORE_H

#include <cstddef>
#include <cstdint>
#include <map>
#include <new>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace libreecho::sendspin {

// Allocates like std::allocator and overwrites each block before freeing it. The
// writes are volatile, so the compiler cannot drop them.
template <typename T>
struct WipingAllocator {
    using value_type = T;
    WipingAllocator() = default;
    template <typename U>
    WipingAllocator(const WipingAllocator<U>&) {}
    T* allocate(size_t n) { return static_cast<T*>(::operator new(n * sizeof(T))); }
    void deallocate(T* p, size_t n) {
        volatile auto* bytes = reinterpret_cast<volatile unsigned char*>(p);
        for (size_t i = 0; i < n * sizeof(T); ++i) bytes[i] = 0;
        ::operator delete(p);
    }
    bool operator==(const WipingAllocator&) const { return true; }
};

class BlobStore {
public:
    static constexpr size_t kMaxBlobBytes = 16 * 1024;
    static constexpr size_t kMaxFileBytes = 128 * 1024;
    static constexpr size_t kMaxKeyLength = 32;
    static constexpr const char* kVersionLine = "libreecho-sendspin-state 1";

    // Loads the state file (absent = empty first-boot state). Returns nullopt
    // with a reason in *error when the file is unsafe or corrupt, or its
    // directory is unusable.
    static std::optional<BlobStore> open(const std::string& path, std::string* error);

    static bool valid_key(const std::string& key);

    std::optional<std::vector<uint8_t>> load(const std::string& key) const;
    // False when the change was not made or may not survive a power cut: the last
    // step, syncing the directory, can fail after the new file is in place. The
    // store always matches the file.
    bool save(const std::string& key, const uint8_t* data, size_t length);
    bool erase(const std::string& key);

    const std::string& path() const { return path_; }

private:
    using Blob = std::vector<uint8_t, WipingAllocator<uint8_t>>;
    using Blobs = std::map<std::string, Blob>;
    BlobStore(std::string path, Blobs blobs) : path_(std::move(path)), blobs_(std::move(blobs)) {}
    bool replace(Blobs next);
    std::string path_;
    Blobs blobs_;
};

}  // namespace libreecho::sendspin

#endif
