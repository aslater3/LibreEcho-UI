// SPDX-License-Identifier: MIT
// The SDK's binary blobs over the state file of LibreEcho 0.14.7/0.15.0: every
// pairing is found after the update, and what the new SDK writes is byte for
// byte what the old one wrote, so a rollback finds it too. No network.
#include "sdk_persistence.h"
#include "sendspin_state_fixture.h"

#include "record_store.h"

#include <sendspin/config.h>
#include <sendspin/persistence_codec.h>

#include <algorithm>
#include <array>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fstream>
#include <iterator>
#include <map>
#include <string>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

using namespace libreecho::sendspin;
namespace fixture = libreecho::sendspin::test;
using ::sendspin::PairingRecord;
using ::sendspin::RecordStore;

static int failures = 0;
#define CHECK(c, m) do { if (!(c)) { std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, m); ++failures; } } while (0)

using Bytes = std::vector<uint8_t>;
constexpr size_t kSlots = ::sendspin::SendspinClientConfig::DEFAULT_MAX_PAIRING_RECORDS;
constexpr size_t kRecordSize = ::sendspin::persistence_keys::RECORD_SLOT_SIZE;

static std::string g_path;

static std::string file() {
    std::ifstream in(g_path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

static void write_file(const std::string& text) {
    std::ofstream(g_path, std::ios::binary | std::ios::trunc) << text;
    ::chmod(g_path.c_str(), 0600);
}

static BlobStore open_store() {
    std::string error;
    auto store = BlobStore::open(g_path, &error);
    if (!store) {
        std::fprintf(stderr, "FAIL: %s\n", error.c_str());
        std::exit(1);
    }
    return std::move(*store);
}

static BlobStore open_state(const std::string& text) {
    write_file(text);
    return open_store();
}

static size_t directory_entries() {
    size_t n = 0;
    DIR* d = ::opendir(g_path.substr(0, g_path.rfind('/')).c_str());
    while (d != nullptr && ::readdir(d) != nullptr) ++n;
    if (d != nullptr) ::closedir(d);
    return n - 2;
}

static std::string text_of(const BlobStore& store, const std::string& key) {
    const auto blob = store.load(key);
    return blob ? std::string(blob->begin(), blob->end()) : "(absent)";
}

static void put(BlobStore& store, const std::string& key, const std::string& bytes) {
    CHECK(store.save(key, reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size()), "put");
}

struct Read {
    Translation status;
    Bytes blob;
};

static Read read(const BlobStore& store, std::string_view key) {
    std::array<uint8_t, 255> out{};
    size_t written = 0;
    const Translation status = state_to_sdk(store, key, out, &written);
    return {status, {out.begin(), out.begin() + static_cast<long>(written)}};
}

// The value one stored blob reads as, everything else being the old state.
static Read read(const std::string& disk_key, std::string_view key, const std::string& stored) {
    BlobStore store = open_state(fixture::kOldState);
    put(store, disk_key, stored);
    return read(store, key);
}

static std::string replaced(std::string text, const std::string& from, const std::string& to) {
    const size_t at = text.find(from);
    CHECK(at != std::string::npos, "replacement target missing");
    return at == std::string::npos ? text : text.replace(at, from.size(), to);
}

static void translating_keeps_every_byte() {
    BlobStore store = open_state(fixture::kOldState);
    std::vector<std::string> keys = {"keypair", "pairing_psk", "last_played", "output_delay", "rec_order"};
    for (size_t slot = 0; slot < kSlots; ++slot)
        keys.emplace_back(::sendspin::persistence_keys::RecordSlotKey(slot).view());
    size_t translated = 0;
    for (const std::string& key : keys) {
        Read blob = read(store, key);
        CHECK(blob.status != Translation::Corrupt, key.c_str());
        if (blob.status != Translation::Ok) continue;
        if (key == "rec_order") blob.blob.resize(kSlots, 0xff);
        CHECK(state_from_sdk(store, key, blob.blob), key.c_str());
        ++translated;
    }
    CHECK(translated == 8, "a stored blob was not translated");
    CHECK(file() == fixture::kOldState, "translating without a change keeps every byte");
}

static void the_sdk_sees_the_old_state() {
    BlobStore store = open_state(fixture::kOldState);
    for (const char* key : {"rec_0", "rec_1", "rec_4"}) {
        const Read blob = read(store, key);
        CHECK(blob.status == Translation::Ok && blob.blob.size() == kRecordSize, key);
        const auto record = ::sendspin::decode_pairing_record(blob.blob.data(), blob.blob.size());
        CHECK(record && text_of(store, key).find("\"psk_id\":\"" + record->psk_id + "\"") != std::string::npos,
              "the SDK derives the stored psk_id");
        CHECK(record && text_of(store, key).find("\"server_id\":\"" + record->server_id + "\"") != std::string::npos,
              "the server keeps its record");
    }
    CHECK(read(store, "rec_2").status == Translation::Absent, "an empty record is a free slot");
    CHECK(read(store, "rec_3").status == Translation::Absent, "an unused slot is free");
    CHECK(read(store, "keypair").blob.size() == 32, "keypair");
    CHECK(read(store, "pairing_psk").blob.size() == 32, "Pairing PSK");
    CHECK(read(store, "rec_order").blob == Bytes({2, 4, 0}), "record order");
    const Bytes last = read(store, "last_played").blob;
    CHECK(last.size() == 32 && ::sendspin::base64url_encode(last.data(), last.size()) == text_of(store, "last_played"),
          "last played server");
    CHECK(read(store, "client_name").status == Translation::Absent, "no name stored");
}

// The new SDK's record store takes the steps the old one took on the same state.
// Its keys come from the old SDK's result, so equal files mean the old codec reads
// everything the new SDK writes.
static void new_pairings_survive_a_rollback() {
    auto record_of = [](const char* state, const char* key) {
        const Read blob = read(open_state(state), key);
        const auto record = ::sendspin::decode_pairing_record(blob.blob.data(), blob.blob.size());
        CHECK(record.has_value(), "fixture record");
        return PairingRecord(record.value_or(::sendspin::SendspinPairingRecord{}));
    };
    const PairingRecord unpaired = record_of(fixture::kOldState, "rec_0");
    const PairingRecord added = record_of(fixture::kAfterPairing, "rec_2");
    const PairingRecord again = record_of(fixture::kAfterPairingAgain, "rec_1");

    SdkPersistence persistence(open_state(fixture::kOldState));
    std::string why;
    CHECK(persistence.verify_state(kSlots, &why), why.c_str());
    RecordStore records(&persistence);
    CHECK(!records.has_pending_writes(), "loading an old state owes no write");
    CHECK(file() == fixture::kOldState, "starting on an old state changes nothing");
    CHECK(records.resolve_by_psk_id(unpaired.psk_id.view(), ::sendspin::PskCategory::LONG_TERM).has_value(),
          "an old pairing resolves");

    CHECK(records.store_record_superseding(added) && records.persist_records(), "pairing not stored");
    CHECK(file() == fixture::kAfterPairing, "a pairing written by the new library survives rollback");
    CHECK(records.store_record_superseding(again) && records.persist_records(), "second pairing not stored");
    CHECK(file() == fixture::kAfterPairingAgain, "pairing a server again leaves the old library's file");
    CHECK(records.note_record_removed(unpaired.psk_id.view()) && records.persist_records(), "unpairing not stored");
    CHECK(file() == fixture::kAfterUnpairing, "unpairing leaves the old library's file");
    CHECK(read(open_store(), "rec_0").status == Translation::Absent, "an unpaired record is a free slot");
}

static void label_and_used_follow_the_psk() {
    BlobStore store = open_state(fixture::kOldState);
    const std::string before = text_of(store, "rec_4");
    Bytes blob = read(store, "rec_4").blob;
    const Bytes other = read(store, "rec_0").blob;
    CHECK(blob.size() == kRecordSize && other.size() == kRecordSize, "fixture records");
    if (blob.size() != kRecordSize || other.size() != kRecordSize) return;

    // The same key for another server.
    std::copy(other.begin() + 32, other.end(), blob.begin() + 32);
    CHECK(state_from_sdk(store, "rec_4", blob), "record not stored");
    const auto old_server = ::sendspin::base64url_encode(read(open_state(fixture::kOldState), "rec_4").blob.data() + 32, 32);
    CHECK(text_of(store, "rec_4") == replaced(before, old_server, ::sendspin::base64url_encode(other.data() + 32, 32)),
          "same psk_id keeps label and used");

    // Fields this version does not know stay while the record does.
    const std::string extended = replaced(before, "{\"v\":1,", "{ \"v\":2,\"added\":[1],");
    put(store, "rec_4", extended);
    CHECK(state_from_sdk(store, "rec_4", read(store, "rec_4").blob), "record not stored");
    CHECK(text_of(store, "rec_4") == extended, "an unchanged record keeps every byte");
}

static bool verify(const BlobStore& store, std::string* why) {
    return SdkPersistence(store).verify_state(kSlots, why);
}

// The last of a server id's 43 characters carries two bits no key byte uses. The old
// library accepted an id that sets one; it names the same server key.
static void a_server_id_spelled_differently_is_the_same_server() {
    static const std::string alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    BlobStore store = open_state(fixture::kOldState);
    const Bytes blob = read(store, "rec_0").blob;
    CHECK(blob.size() == kRecordSize, "fixture record");
    if (blob.size() != kRecordSize) return;
    const std::string server = ::sendspin::base64url_encode(blob.data() + 32, 32);
    std::string spelled = server;
    spelled.back() = alphabet[alphabet.find(server.back()) | 1];
    CHECK(spelled != server, "the spelling differs");
    const std::string stored = replaced(text_of(store, "rec_0"), server, spelled);
    put(store, "rec_0", stored);
    const std::string before = file();

    std::string why;
    CHECK(verify(store, &why), "a server id spelled differently stops the player");
    const Read record = read(store, "rec_0");
    CHECK(record.status == Translation::Ok && record.blob == blob, "the SDK gets the server's key");
    CHECK(state_from_sdk(store, "rec_0", blob) && file() == before, "the stored spelling stays for a rollback");

    SdkPersistence persistence(open_store());
    RecordStore records(&persistence);
    for (const char* key : {"rec_0", "rec_1", "rec_4"}) {
        const Bytes one = read(store, key).blob;
        const auto decoded = ::sendspin::decode_pairing_record(one.data(), one.size());
        const auto hit = decoded ? records.resolve_by_psk_id(decoded->psk_id, ::sendspin::PskCategory::LONG_TERM)
                                 : std::nullopt;
        CHECK(hit && hit->counterparty_id == decoded->server_id, "every pairing keeps working");
    }
    CHECK(file() == before, "loading rewrote the record");
}

static void corrupt_state_is_refused() {
    const BlobStore old = open_state(fixture::kOldState);
    const std::string record = text_of(old, "rec_0"), pairing = text_of(old, "pairing_psk");
    auto field = [](const std::string& json, const std::string& name) {
        const size_t at = json.find("\"" + name + "\":\"") + name.size() + 4;
        return json.substr(at, json.find('"', at) - at);
    };
    const std::string zero_psk(43, 'A');
    const std::string server = field(record, "server_id");
    struct Case { const char* what; const char* key; std::string stored; };
    const std::vector<Case> cases = {
        {"truncated record", "rec_0", record.substr(0, record.size() / 2)},
        {"psk_id must match its psk", "rec_0", replaced(record, field(record, "psk_id"), field(text_of(old, "rec_1"), "psk_id"))},
        {"record without psk_id", "rec_0", replaced(record, "\"psk_id\"", "\"other\"")},
        {"record with a short psk", "rec_0", replaced(record, field(record, "psk"), "AAAA")},
        {"record with an all-zero psk", "rec_0", replaced(record, field(record, "psk"), zero_psk)},
        {"record without a server", "rec_0", replaced(record, "\"server_id\"", "\"other\"")},
        {"server_id of 31 bytes", "rec_0", replaced(record, server, server.substr(1))},
        {"server_id of 33 bytes", "rec_0", replaced(record, server, server + "A")},
        {"server_id that is no base64url", "rec_0", replaced(record, server, "!" + server.substr(1))},
        {"binary record", "rec_0", std::string(kRecordSize, '\1')},
        {"record that is no object", "rec_11", "[]"},
        {"truncated identity", "keypair", std::string(31, 'x')},
        {"empty identity", "keypair", ""},
        {"truncated Pairing PSK", "pairing_psk", pairing.substr(0, pairing.size() - 2)},
        {"Pairing PSK without psk", "pairing_psk", replaced(pairing, "\"psk\"", "\"other\"")},
        {"all-zero Pairing PSK", "pairing_psk", replaced(pairing, field(pairing, "psk"), zero_psk)},
    };
    const Bytes good = read(old, "rec_4").blob;
    for (const Case& c : cases) {
        BlobStore store = open_state(fixture::kOldState);
        put(store, c.key, c.stored);
        const std::string before = file();
        std::string why;
        CHECK(read(store, c.key).status == Translation::Corrupt, c.what);
        CHECK(!verify(store, &why) && why == c.key, c.what);
        const bool is_record = std::string_view(c.key).starts_with("rec_");
        CHECK(!state_from_sdk(store, c.key, is_record ? good : Bytes(32, 7)), c.what);
        CHECK(!is_record || !state_from_sdk(store, c.key, Bytes(kRecordSize, 0)), c.what);
        CHECK(file() == before, "corrupt is refused, not replaced");
    }

    // The old library corrected the id of the Pairing PSK in memory and kept running.
    BlobStore store = open_state(fixture::kOldState);
    const Bytes psk = read(store, "pairing_psk").blob;
    put(store, "pairing_psk", replaced(pairing, field(pairing, "psk_id"), field(record, "psk_id")));
    CHECK(verify(store, nullptr) && !psk.empty() && read(store, "pairing_psk").blob == psk,
          "a Pairing PSK with a wrong id is the same key");
    put(store, "pairing_psk", "");
    CHECK(verify(store, nullptr) && read(store, "pairing_psk").status == Translation::Absent, "no Pairing PSK stored");

    // Slots above the cap belong to no record, as before.
    put(store, "rec_12", "{");
    CHECK(verify(store, nullptr), "a slot the SDK never reads stops the player");
}

static void a_failed_write_leaves_the_old_file() {
    BlobStore store = open_state(fixture::kOldState);
    const Bytes record = read(store, "rec_4").blob;
    std::signal(SIGXFSZ, SIG_IGN);
    struct rlimit before{};
    ::getrlimit(RLIMIT_FSIZE, &before);
    struct rlimit full = before;
    full.rlim_cur = 100;  // the temporary file ends up torn, as on a full disk
    ::setrlimit(RLIMIT_FSIZE, &full);
    const bool stored = state_from_sdk(store, "rec_2", record);
    const bool freed = state_from_sdk(store, "rec_0", Bytes(kRecordSize, 0));
    const bool chosen = store_unpaired_access(store, false);
    ::setrlimit(RLIMIT_FSIZE, &before);
    CHECK(!stored && !freed && !chosen, "a failed write is reported");
    CHECK(file() == fixture::kOldState, "a failed write leaves the old file");
    CHECK(directory_entries() == 1, "a failed write leaves a temporary file");
    CHECK(read(store, "rec_2").status == Translation::Absent, "a failed write is not read back");
    CHECK(record.size() == kRecordSize && state_from_sdk(store, "rec_2", record), "the next write succeeds");
}

static void malformed_writes_are_refused() {
    BlobStore store = open_state(fixture::kOldState);
    Bytes no_psk = read(store, "rec_0").blob;
    std::fill_n(no_psk.begin(), std::min<size_t>(32, no_psk.size()), uint8_t{0});
    CHECK(!state_from_sdk(store, "rec_0", no_psk), "a record without a key");
    CHECK(!state_from_sdk(store, "rec_0", Bytes(63, 1)), "a short record");
    CHECK(!state_from_sdk(store, "keypair", Bytes(31, 1)), "a short identity");
    CHECK(!state_from_sdk(store, "pairing_psk", Bytes(32, 0)), "an all-zero Pairing PSK");
    CHECK(!state_from_sdk(store, "last_played", Bytes(43, 'a')), "a server id as text");
    CHECK(!state_from_sdk(store, "output_delay", Bytes(1, 4)), "a delay of one byte");
    CHECK(!state_from_sdk(store, "client_name", Bytes(64, 0)), "a short name");
    CHECK(!state_from_sdk(store, "pair_config", Bytes(2, '{')), "a key the SDK does not own");
    CHECK(file() == fixture::kOldState, "a refused write changed the file");

    std::array<uint8_t, 8> small;
    small.fill(0xee);
    size_t written = 99;
    for (const char* key : {"keypair", "rec_0", "pairing_psk", "last_played", "rec_x"})
        CHECK(state_to_sdk(store, key, small, &written) == Translation::Corrupt, key);
    CHECK(written == 99 && small == (std::array<uint8_t, 8>{0xee, 0xee, 0xee, 0xee, 0xee, 0xee, 0xee, 0xee}),
          "a refused read wrote to its buffer");
}

static void advisory_blobs() {
    auto delay = [](const std::string& stored) {
        const Read blob = read("static_delay", "output_delay", stored);
        uint16_t value = 0xffff;
        if (blob.status == Translation::Ok && blob.blob.size() == sizeof(value))
            std::memcpy(&value, blob.blob.data(), sizeof(value));
        return value;
    };
    CHECK(delay("4") == 4 && delay("5000") == 5000, "delay");
    for (const char* bad : {"x", "", "4 ", "-1", "65536"})
        CHECK(read("static_delay", "output_delay", bad).status == Translation::Corrupt, "bad delay");
    for (const std::string& bad : {std::string("x"), std::string(43, '!'), std::string(44, 'B')})
        CHECK(read("last_played", "last_played", bad).status == Translation::Corrupt, "bad last played server");
    CHECK(read("last_played", "last_played", "").status == Translation::Absent, "no last played server");

    CHECK(read("last_played", "last_played", std::string(42, 'A') + "B").blob == Bytes(32, 0),
          "a last played server spelled differently");

    // Neither stops the player nor blocks the next value, as before.
    BlobStore store = open_state(fixture::kOldState);
    const Bytes server = read(store, "last_played").blob;
    const std::string server_text = text_of(store, "last_played");
    put(store, "static_delay", "x");
    put(store, "last_played", "x");
    CHECK(verify(store, nullptr), "an unreadable delay or last played server stops the player");
    const uint16_t ms = 250;
    Bytes raw(sizeof(ms));
    std::memcpy(raw.data(), &ms, sizeof(ms));
    CHECK(state_from_sdk(store, "output_delay", raw) && text_of(store, "static_delay") == "250", "delay as decimal text");
    CHECK(!store.load("output_delay"), "the SDK's own delay key reached the file");
    CHECK(state_from_sdk(store, "last_played", server) && text_of(store, "last_played") == server_text,
          "last played server as text");

    CHECK(state_from_sdk(store, "rec_order", Bytes(kSlots, 0xff)) && text_of(store, "rec_order").empty(),
          "an order without records is empty");
    Bytes name(65, 0);
    name[0] = 1;
    name[1] = 'B';
    CHECK(state_from_sdk(store, "client_name", name) && read(open_store(), "client_name").blob == name, "client name");
}

static void the_unpaired_choice_survives() {
    bool corrupt = true;
    BlobStore store = open_state(fixture::kOldState);
    const std::string old_config = text_of(store, "pair_config");
    CHECK(stored_unpaired_access(store, &corrupt) == true && !corrupt, "the unpaired choice survives the update");
    CHECK(store_unpaired_access(store, true) && file() == fixture::kOldState, "storing the same choice keeps every byte");
    CHECK(store_unpaired_access(store, false) && stored_unpaired_access(store, &corrupt) == false, "switched off");

    // First choice on a state without a config: the file the old version wrote.
    CHECK(store.erase("pair_config"), "erase");
    CHECK(stored_unpaired_access(store, &corrupt) == std::nullopt && !corrupt, "no choice stored");
    CHECK(store_unpaired_access(store, true) && text_of(store, "pair_config") == old_config, "new config");

    const std::string custom = "{\"v\":1,\"pairing_psk_enabled\":false,\"unpaired_access_enabled\":false,\"added\":\"x\"}";
    put(store, "pair_config", custom);
    CHECK(store_unpaired_access(store, true) &&
              text_of(store, "pair_config") == replaced(custom, "access_enabled\":false", "access_enabled\":true"),
          "the other fields stay");
    put(store, "pair_config", "{\"v\":1,\"unpaired_access_enabled\":\"yes\"}");
    CHECK(stored_unpaired_access(store, &corrupt) == std::nullopt && !corrupt, "a choice of the wrong type is none");
    CHECK(verify(store, nullptr), "a choice of the wrong type stops the player");
    put(store, "pair_config", "{\"v\":1,\"pairing_psk_enabled\":true}");
    CHECK(stored_unpaired_access(store, &corrupt) == std::nullopt && !corrupt, "a config without the choice holds none");
    CHECK(store_unpaired_access(store, true) && stored_unpaired_access(store, &corrupt) == true,
          "a config without the choice takes one");

    for (const char* bad : {"", "{", "[]"}) {
        put(store, "pair_config", bad);
        std::string why;
        CHECK(stored_unpaired_access(store, &corrupt) == std::nullopt && corrupt, "unreadable config");
        CHECK(!store_unpaired_access(store, true) && text_of(store, "pair_config") == bad, "unreadable config replaced");
        CHECK(!verify(store, &why) && why == "pair_config", "unreadable config accepted");
    }
}

int main() {
    char base_template[] = "/tmp/le-sendspin-state.XXXXXX";
    const std::string base = ::mkdtemp(base_template);
    g_path = base + "/sendspin-state";

    translating_keeps_every_byte();
    the_sdk_sees_the_old_state();
    new_pairings_survive_a_rollback();
    label_and_used_follow_the_psk();
    a_server_id_spelled_differently_is_the_same_server();
    corrupt_state_is_refused();
    a_failed_write_leaves_the_old_file();
    malformed_writes_are_refused();
    advisory_blobs();
    the_unpaired_choice_survives();

    const std::string cleanup = "rm -rf " + base;
    (void)!std::system(cleanup.c_str());
    if (failures) return 1;
    std::printf("test_sendspin_state_translation: old state file kept by the new SDK PASS\n");
    return 0;
}
