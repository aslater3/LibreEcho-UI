#include "state_translation.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include <ArduinoJson.h>
#include <sendspin/persistence_codec.h>
#include <sendspin/persistence_keys.h>

#include "platform/json_arena.h"
#include "platform/secure_zero.h"

namespace libreecho::sendspin {

namespace {

namespace keys = ::sendspin::persistence_keys;

constexpr const char* kPairConfig = "pair_config";
constexpr const char* kStaticDelay = "static_delay";
constexpr int kFormatVersion = 1;
constexpr uint8_t kOrderPadding = 0xff;
constexpr size_t kPskSize = keys::PAIRING_PSK_SIZE;

using RecordBlob = std::array<uint8_t, keys::RECORD_SLOT_SIZE>;

// Bytes that may hold key material, wiped at the end of their scope. The stored
// JSON holds the key as text, so its copies count too.
template <typename Container>
struct Secret {
    Container bytes{};
    Secret() = default;
    explicit Secret(Container&& b) : bytes(std::move(b)) {}
    Secret(const Secret&) = delete;
    Secret& operator=(const Secret&) = delete;
    ~Secret() { ::sendspin::secure_zero_container(bytes); }
};

// A document whose memory is wiped as it is freed: the SDK's arena without a
// buffer takes every block from the heap and wipes it on release.
struct SecretDocument {
    ::sendspin::SendspinArenaAllocator allocator{0};
    JsonDocument json{&allocator};
};

bool parse_object(const std::vector<uint8_t>& blob, JsonDocument& json) {
    return !deserializeJson(json, reinterpret_cast<const char*>(blob.data()), blob.size()) &&
           json.is<JsonObject>();
}

bool save_json(BlobStore& store, const std::string& key, const JsonDocument& json) {
    if (json.overflowed()) return false;
    Secret<std::vector<uint8_t>> text;
    text.bytes.resize(measureJson(json));
    if (serializeJson(json, static_cast<void*>(text.bytes.data()), text.bytes.size()) !=
        text.bytes.size())
        return false;
    return store.save(key, text.bytes.data(), text.bytes.size());
}

void set_psk(JsonDocument& json, const std::string& psk_id, const std::array<uint8_t, kPskSize>& psk) {
    json["v"] = kFormatVersion;
    json["psk_id"] = psk_id;
    const Secret<std::string> text(::sendspin::base64url_encode(psk.data(), psk.size()));
    json["psk"] = text.bytes;
}

// The key every stored pairing carries beside its id.
bool read_psk(const JsonDocument& json, std::array<uint8_t, kPskSize>& psk) {
    const char* id = json["psk_id"].as<const char*>();
    const char* text = json["psk"].as<const char*>();
    if (id == nullptr || *id == '\0' || text == nullptr) return false;
    auto decoded = ::sendspin::base64url_decode(text);
    if (!decoded) return false;
    const Secret<std::vector<uint8_t>> key(std::move(*decoded));
    if (key.bytes.size() != psk.size()) return false;
    std::copy(key.bytes.begin(), key.bytes.end(), psk.begin());
    return true;
}

Translation record_to_sdk(const std::vector<uint8_t>& blob, JsonDocument& json, RecordBlob& out) {
    if (blob.empty()) return Translation::Absent;
    ::sendspin::SendspinPairingRecord record;
    if (!parse_object(blob, json) || !read_psk(json, record.psk)) return Translation::Corrupt;
    const char* stored_id = json["server_id"].as<const char*>();
    const auto server = ::sendspin::base64url_decode(stored_id != nullptr ? stored_id : "");
    if (!server || server->size() != keys::RECORD_SLOT_SIZE - kPskSize) return Translation::Corrupt;
    // Spelled as the SDK does. The old library also took an id whose last character
    // sets one of its two unused bits; the file keeps that spelling.
    record.server_id = ::sendspin::base64url_encode(server->data(), server->size());
    auto encoded = ::sendspin::encode_pairing_record(record);
    if (!encoded) return Translation::Corrupt;
    out = *encoded;
    ::sendspin::secure_zero_container(*encoded);
    // The SDK derives the id from the key. A stored id that disagrees means one of
    // the two is damaged, and the server could not resolve this pairing.
    const auto derived = ::sendspin::decode_pairing_record(out.data(), out.size());
    return derived && derived->psk_id == json["psk_id"].as<const char*>() ? Translation::Ok
                                                                          : Translation::Corrupt;
}

Translation pairing_psk_to_sdk(const std::vector<uint8_t>& blob, std::array<uint8_t, kPskSize>& out) {
    if (blob.empty()) return Translation::Absent;
    SecretDocument stored;
    // Unlike a record's, the id is not compared: the old SDK corrected it and kept
    // the key, so a pairing token handed out before stays valid.
    return parse_object(blob, stored.json) && read_psk(stored.json, out) &&
                   ::sendspin::decode_pairing_psk(out.data(), out.size())
               ? Translation::Ok
               : Translation::Corrupt;
}

bool record_from_sdk(BlobStore& store, const std::string& key, std::span<const uint8_t> data) {
    if (data.size() != keys::RECORD_SLOT_SIZE) return false;
    const Secret<std::vector<uint8_t>> old(store.load(key).value_or(std::vector<uint8_t>{}));
    SecretDocument stored;
    Secret<RecordBlob> current;
    const Translation status = record_to_sdk(old.bytes, stored.json, current.bytes);
    if (status == Translation::Corrupt) return false;

    if (std::all_of(data.begin(), data.end(), [](uint8_t b) { return b == 0; }))
        return store.save(key, nullptr, 0);
    const auto record = ::sendspin::decode_pairing_record(data.data(), data.size());
    if (!record) return false;
    if (status == Translation::Ok && std::equal(data.begin(), data.end(), current.bytes.begin()))
        return store.save(key, old.bytes.data(), old.bytes.size());

    SecretDocument next;
    set_psk(next.json, record->psk_id, record->psk);
    next.json["server_id"] = record->server_id;
    bool used = false;
    if (status == Translation::Ok && record->psk_id == stored.json["psk_id"].as<const char*>()) {
        if (const char* label = stored.json["label"].as<const char*>()) next.json["label"] = label;
        used = stored.json["used"].is<bool>() && stored.json["used"].as<bool>();
    }
    next.json["used"] = used;
    return save_json(store, key, next.json);
}

bool pairing_psk_from_sdk(BlobStore& store, std::span<const uint8_t> data) {
    const auto psk = ::sendspin::decode_pairing_psk(data.data(), data.size());
    if (!psk) return false;
    const Secret<std::vector<uint8_t>> old(store.load(keys::PAIRING_PSK).value_or(std::vector<uint8_t>{}));
    Secret<std::array<uint8_t, kPskSize>> current;
    const Translation status = pairing_psk_to_sdk(old.bytes, current.bytes);
    if (status == Translation::Corrupt) return false;
    if (status == Translation::Ok && current.bytes == psk->psk)
        return store.save(keys::PAIRING_PSK, old.bytes.data(), old.bytes.size());
    SecretDocument next;
    set_psk(next.json, psk->psk_id, psk->psk);
    return save_json(store, keys::PAIRING_PSK, next.json);
}

bool is_record_slot(std::string_view key) {
    const std::string_view prefix = keys::RECORD_SLOT_PREFIX;
    return key.starts_with(prefix) && key.size() > prefix.size() &&
           std::all_of(key.begin() + prefix.size(), key.end(), [](char c) { return c >= '0' && c <= '9'; });
}

Translation copy_out(std::span<const uint8_t> blob, std::span<uint8_t> out, size_t* written) {
    if (blob.size() > out.size()) return Translation::Corrupt;
    std::copy(blob.begin(), blob.end(), out.begin());
    *written = blob.size();
    return Translation::Ok;
}

}  // namespace

Translation state_to_sdk(const BlobStore& store, std::string_view sdk_key,
                         std::span<uint8_t> out, size_t* written) {
    const std::string key(sdk_key == keys::OUTPUT_DELAY ? kStaticDelay : sdk_key);
    auto loaded = store.load(key);
    const bool present = loaded.has_value();
    const Secret<std::vector<uint8_t>> blob(present ? std::move(*loaded) : std::vector<uint8_t>{});

    if (is_record_slot(sdk_key)) {
        SecretDocument stored;
        Secret<RecordBlob> record;
        const Translation status = record_to_sdk(blob.bytes, stored.json, record.bytes);
        return status == Translation::Ok ? copy_out(record.bytes, out, written) : status;
    }
    if (sdk_key == keys::PAIRING_PSK) {
        Secret<std::array<uint8_t, kPskSize>> psk;
        const Translation status = pairing_psk_to_sdk(blob.bytes, psk.bytes);
        return status == Translation::Ok ? copy_out(psk.bytes, out, written) : status;
    }
    if (sdk_key == keys::LAST_PLAYED) {
        if (blob.bytes.empty()) return Translation::Absent;
        const auto server = ::sendspin::base64url_decode(
            {reinterpret_cast<const char*>(blob.bytes.data()), blob.bytes.size()});
        if (!server || server->size() != keys::LAST_PLAYED_SIZE) return Translation::Corrupt;
        return copy_out(*server, out, written);
    }
    if (!present && (sdk_key == keys::KEYPAIR || sdk_key == keys::RECORD_ORDER ||
                     sdk_key == keys::OUTPUT_DELAY || sdk_key == keys::CLIENT_NAME))
        return Translation::Absent;
    if (sdk_key == keys::OUTPUT_DELAY) {
        const char* begin = reinterpret_cast<const char*>(blob.bytes.data());
        const char* end = begin + blob.bytes.size();
        uint16_t ms = 0;
        const auto parsed = std::from_chars(begin, end, ms);
        if (parsed.ec != std::errc() || parsed.ptr != end) return Translation::Corrupt;
        std::array<uint8_t, keys::OUTPUT_DELAY_SIZE> raw;
        std::memcpy(raw.data(), &ms, raw.size());
        return copy_out(raw, out, written);
    }
    if ((sdk_key == keys::KEYPAIR && blob.bytes.size() == keys::KEYPAIR_SIZE) ||
        (sdk_key == keys::CLIENT_NAME && blob.bytes.size() == keys::CLIENT_NAME_SIZE) ||
        sdk_key == keys::RECORD_ORDER)
        return copy_out(blob.bytes, out, written);
    return Translation::Corrupt;
}

bool state_from_sdk(BlobStore& store, std::string_view sdk_key, std::span<const uint8_t> data) {
    if (is_record_slot(sdk_key)) return record_from_sdk(store, std::string(sdk_key), data);
    if (sdk_key == keys::PAIRING_PSK) return pairing_psk_from_sdk(store, data);
    if (sdk_key == keys::KEYPAIR) {
        if (data.size() != keys::KEYPAIR_SIZE) return false;
        auto old = store.load(keys::KEYPAIR);
        const bool corrupt = old && old->size() != keys::KEYPAIR_SIZE;
        if (old) ::sendspin::secure_zero_container(*old);
        return !corrupt && store.save(keys::KEYPAIR, data.data(), data.size());
    }
    if (sdk_key == keys::RECORD_ORDER) {
        const auto end = std::find(data.begin(), data.end(), kOrderPadding);
        return store.save(keys::RECORD_ORDER, data.data(), static_cast<size_t>(end - data.begin()));
    }
    if (sdk_key == keys::LAST_PLAYED) {
        if (data.size() != keys::LAST_PLAYED_SIZE) return false;
        const std::string text = ::sendspin::base64url_encode(data.data(), data.size());
        return store.save(keys::LAST_PLAYED, reinterpret_cast<const uint8_t*>(text.data()), text.size());
    }
    if (sdk_key == keys::OUTPUT_DELAY) {
        uint16_t ms = 0;
        if (data.size() != sizeof(ms)) return false;
        std::memcpy(&ms, data.data(), sizeof(ms));
        const std::string text = std::to_string(ms);
        return store.save(kStaticDelay, reinterpret_cast<const uint8_t*>(text.data()), text.size());
    }
    if (sdk_key == keys::CLIENT_NAME)
        return data.size() == keys::CLIENT_NAME_SIZE &&
               store.save(keys::CLIENT_NAME, data.data(), data.size());
    return false;
}

std::optional<bool> stored_unpaired_access(const BlobStore& store, bool* corrupt) {
    if (corrupt != nullptr) *corrupt = false;
    const auto blob = store.load(kPairConfig);
    if (!blob) return std::nullopt;
    JsonDocument config;
    if (!parse_object(*blob, config)) {
        if (corrupt != nullptr) *corrupt = true;
        return std::nullopt;
    }
    const auto enabled = config["unpaired_access_enabled"];
    return enabled.is<bool>() ? std::optional<bool>(enabled.as<bool>()) : std::nullopt;
}

bool store_unpaired_access(BlobStore& store, bool enabled) {
    JsonDocument config;
    if (const auto blob = store.load(kPairConfig)) {
        if (!parse_object(*blob, config)) return false;
        config["unpaired_access_enabled"] = enabled;
    } else {
        // The old SDK's defaults, in its order.
        config["v"] = kFormatVersion;
        config["pairing_psk_enabled"] = true;
        config["unpaired_access_enabled"] = enabled;
        config["dynamic_pin_enabled"] = true;
        config["static_pin_enabled"] = false;
    }
    return save_json(store, kPairConfig, config);
}

void wipe_secret(std::span<uint8_t> bytes) { ::sendspin::secure_zero(bytes.data(), bytes.size()); }

}  // namespace libreecho::sendspin
