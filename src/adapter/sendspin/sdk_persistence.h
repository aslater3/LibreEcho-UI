/*
 * Sendspin companion — SDK persistence provider over BlobStore.
 *
 * The SDK writes the client identity (KEYPAIR), the Pairing PSK and the
 * long-term pairing records through this provider; state_translation.h keeps
 * them on disk in the format older LibreEcho versions read. A lost or
 * unreadable blob must not be mistaken for a first boot: the SDK would mint a
 * new identity and every paired server would lose this player. So
 * verify_state() is run before start() and the companion refuses to run on
 * corrupt state (the owner unpairs or resets from the Web UI instead).
 *
 * This header has the SDK dependency and is compiled only by the companion's
 * opt-in target.
 */
#ifndef LIBREECHO_SENDSPIN_SDK_PERSISTENCE_H
#define LIBREECHO_SENDSPIN_SDK_PERSISTENCE_H

#include <array>
#include <string>
#include <string_view>

#include <sendspin/client.h>
#include <sendspin/persistence_keys.h>

#include "blob_store.h"
#include "state_translation.h"

namespace libreecho::sendspin {

class SdkPersistence : public ::sendspin::SendspinPersistenceProvider {
public:
    explicit SdkPersistence(BlobStore store) : store_(std::move(store)) {}

    std::optional<size_t> read_blob(std::string_view key, std::span<uint8_t> out) override {
        size_t written = 0;
        if (state_to_sdk(store_, key, out, &written) != Translation::Ok) return std::nullopt;
        return written;
    }
    bool write_blob(std::string_view key, std::span<const uint8_t> data) override {
        return state_from_sdk(store_, key, data);
    }
    // Every accepted write is already durable: BlobStore syncs the file and its
    // directory before save() returns.
    bool commit() override { return true; }

    std::optional<bool> stored_unpaired_access() const {
        return ::libreecho::sendspin::stored_unpaired_access(store_, nullptr);
    }
    bool store_unpaired_access(bool enabled) {
        return ::libreecho::sendspin::store_unpaired_access(store_, enabled);
    }

    // Every pairing blob the SDK will read back must be readable and decode.
    // Returns false with the offending key in *why.
    bool verify_state(size_t max_records, std::string* why) const {
        namespace keys = ::sendspin::persistence_keys;
        // BlobStore::open() already refused an unreadable or malformed file;
        // here each blob the SDK will read back must also decode.
        auto check = [&](std::string_view key) {
            std::array<uint8_t, keys::RECORD_SLOT_SIZE> blob;
            size_t written = 0;
            const bool ok = state_to_sdk(store_, key, blob, &written) != Translation::Corrupt;
            wipe_secret(blob);
            if (!ok && why != nullptr) *why = key;
            return ok;
        };
        if (!check(keys::KEYPAIR) || !check(keys::PAIRING_PSK)) return false;
        bool corrupt = false;
        (void)::libreecho::sendspin::stored_unpaired_access(store_, &corrupt);
        if (corrupt) {
            if (why != nullptr) *why = "pair_config";
            return false;
        }
        for (size_t slot = 0; slot < max_records; ++slot)
            if (!check(keys::RecordSlotKey(slot).view())) return false;
        return true;
    }

private:
    BlobStore store_;
};

}  // namespace libreecho::sendspin

#endif
