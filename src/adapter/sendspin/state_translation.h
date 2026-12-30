/*
 * Sendspin companion — the SDK's binary blobs over LibreEcho's on-disk state.
 *
 * The state file keeps the format LibreEcho 0.14.7 and 0.15.0 write, so a
 * rollback finds every pairing, those made since the update included:
 *
 *   SDK key        SDK blob                     state file
 *   keypair        32 bytes                     the same
 *   rec_N          64 bytes, zeros = free       JSON v, psk_id, psk, server_id,
 *                                               label, used; empty = free
 *   rec_order      padded with 0xFF             without the padding
 *   pairing_psk    32 bytes                     JSON v, psk_id, psk, label
 *   last_played    32 bytes                     43 characters base64url
 *   output_delay   uint16                       static_delay, decimal text
 *   client_name    65 bytes                     the same (older images ignore it)
 *
 * pair_config is LibreEcho's alone: the SDK no longer stores the
 * play-without-pairing choice.
 */
#ifndef LIBREECHO_SENDSPIN_STATE_TRANSLATION_H
#define LIBREECHO_SENDSPIN_STATE_TRANSLATION_H

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

#include "blob_store.h"

namespace libreecho::sendspin {

enum class Translation { Ok, Absent, Corrupt };

// Reads the blob the SDK knows as sdk_key into out, its length into *written.
// Absent and Corrupt leave both untouched. A free record slot is Absent. A blob
// that does not fit out and a key without a translation are Corrupt.
Translation state_to_sdk(const BlobStore& store, std::string_view sdk_key,
                         std::span<uint8_t> out, size_t* written);

// Stores a blob the SDK writes. False when it is not a blob of that key, when the
// identity, record or Pairing PSK it would replace is corrupt, or when the write
// failed. The file is then unchanged, except that a write failing only in its last
// step is in place but may not survive a power cut (see BlobStore::save()).
bool state_from_sdk(BlobStore& store, std::string_view sdk_key, std::span<const uint8_t> data);

// The owner's play-without-pairing choice; nullopt when the config is absent or holds
// no boolean for it, or with *corrupt set when the config cannot be read.
std::optional<bool> stored_unpaired_access(const BlobStore& store, bool* corrupt);

// Stores the choice and keeps the config's other fields. False when the stored
// config cannot be read, which is then not overwritten, or when the write failed as
// for state_from_sdk().
bool store_unpaired_access(BlobStore& store, bool enabled);

// Overwrites key material the caller is done with; the compiler cannot drop it.
void wipe_secret(std::span<uint8_t> bytes);

}  // namespace libreecho::sendspin

#endif
