// The framework looking for a newer release of itself, and installing one to the SD card.
//
// A release is found in the list of releases the build was told to read, and is believed only through a file
// signed with the key the build was given. The list, the server and the connection are not trusted with what gets
// installed: the signed file names one download and the SHA-256 of each file inside it.
//
// What is installed is the module and its process metadata, in the program's folder on the SD card. An emulator
// loads that folder ahead of the mod folder the player installed into, and on a console it is where the module was
// installed. The game can write nowhere else that is loaded from. A patch file is out of its reach, so only a copy
// that wrote its own patch installs anything: any other tells the player that a release is there.
//
// A file is never changed where it is. It is written beside its place and read back, the old one is deleted, and
// the new one is moved in. Stopped at any point, the place holds the old file, the new one, or nothing, and with
// nothing there the copy the player installed loads.
//
// The game's thread starts the work and shows it. A download's thread checks the signature and writes the files.

#include "updater.h"

#include <string.h>

#include "dialog_service.h"
#include "files.h"
#include "frame.h"
#include "game.h"
#include "https_jobs.h"
#include "json.h"
#include "mods.h"
#include "modules.h"
#include "sd_card.h"
#include "sha256.h"
#include "ui_mod_list.h"
#include "ui_service.h"

namespace tsuchi {
namespace {

namespace t = game::table;
using update::Manifest;
using update::Part;
using update::Version;

constexpr char kStateFile[] = "tsuchisd:/tsuchi/update/state.json";
constexpr char kPayloadFile[] = "tsuchisd:/tsuchi/update/payload.bin";
constexpr char kSettingsFile[] = "rom:/tsuchi/settings.json";
constexpr char kMarkerFile[] = "rom:/tsuchi/release.json";
constexpr char kMetadataFile[] = "main.npdm";
constexpr char kEntry[] = "update";
constexpr char kSite[] = "tsuchi.jpasqui.dev";
constexpr uint64_t kFeedMost = 512u << 10, kManifestMost = 64u << 10, kSmallMost = 16u << 10, kChunk = 64u << 10;
constexpr int64_t kCheckEvery = 24 * 60 * 60;
constexpr uint32_t kFramesBefore = 300; // the game's start is left alone

// What the last run left on the card.
struct File {
    char name[16];
    char sha256[65];
};
struct Kept {
    int64_t checked;    // when the list last had nothing newer, in seconds since 1970, or 0
    char installed[80]; // the release this wrote to the card last, or empty
    char from[80];      // the release that wrote it, until the written one has run once
    File files[2];      // what it wrote
    uint32_t count;
};

enum class Phase { waiting, list, signed_file, quiet, offered, downloading, installed, failed, unloaded, standing_down };
enum class Failure : uint32_t { none, storage, size, digest };
enum class Asked { nothing, download, again }; // the question the player has in front of them

UpdateSetup setup{};
Version mine{};
char own_text[80]{};
Phase phase = Phase::waiting;
uint32_t frames = 0;
Kept kept{};
update::Pick pick{};
Manifest manifest{};
char offered_text[80]{}; // the release the row is about
TSUCHI_Dialog question{};
Asked asked = Asked::nothing;
uint32_t shown_percent = UINT32_MAX;
bool started = false;
bool can_check = false;  // this copy has a list to read and a key to believe a release by
bool by_player = false;  // the check under way is one the player chose from the row
bool up_to_date = false; // the last check the player chose found nothing newer
bool updated = false;    // this run is the first of the release an update put on the card
bool by_hand = false;    // the release offered is one no copy like this can read, so none can install it

// ---- Text ---------------------------------------------------------------------------------------

struct Line {
    char text[600]{};
    size_t used = 0;
    bool whole = true;
    Line& add(const char* part) {
        const size_t size = strlen(part), room = sizeof text - 1 - used;
        if (size > room) whole = false;
        const size_t taken = size < room ? size : room;
        memcpy(text + used, part, taken);
        used += taken;
        text[used] = 0;
        return *this;
    }
    Line& number(uint64_t value) {
        char digits[21];
        char* at = digits + sizeof digits;
        *--at = 0;
        do { *--at = char('0' + value % 10); value /= 10; } while (value);
        return add(at);
    }
    // A file's size as the player reads one: 4.2 MB.
    Line& megabytes(uint64_t bytes) {
        const uint64_t tenths = (bytes * 10 + (1u << 19)) >> 20;
        return number(tenths / 10).add(".").number(tenths % 10).add(" MB");
    }
};
void note(const Line& line) { mod_note(kFrameworkLogId, line.text); }

void hex(const uint8_t* bytes, size_t size, char* out) {
    for (size_t i = 0; i < size; ++i) { out[2 * i] = "0123456789abcdef"[bytes[i] >> 4]; out[2 * i + 1] = "0123456789abcdef"[bytes[i] & 15]; }
    out[2 * size] = 0;
}

// ---- Files on the card. Each caller holds an SdScope. ---------------------------------------------

using Rename = uint32_t (*)(const char*, const char*);
Rename rename_file = nullptr;
uint8_t* chunk = nullptr; // room to copy through, the game thread's to make and a download's thread's to use

char* name_of(const char* text) { return const_cast<char*>(text); }

bool folders(char* file) {
    for (char* p = file + strlen("tsuchisd:/"); *p; ++p)
        if (*p == '/') {
            *p = 0;
            int32_t kind = -1;
            const uint32_t found = t::fn::fs_entry_kind(&kind, file);
            const bool ok = (!found && uint32_t(kind) == t::constant::fs_entry_folder) || (found == t::constant::fs_no_such_path && !t::fn::fs_create_folder(file));
            *p = '/';
            if (!ok) return false;
        }
    return true;
}
bool create(char* file, uint64_t size, void** out) {
    return folders(file) && !t::fn::fs_create_file(file, int64_t(size)) && !t::fn::fs_open_file(out, file, int32_t(t::constant::fs_write));
}
bool write(void* file, uint64_t offset, const void* bytes, uint64_t size) {
    uint32_t how = uint32_t(t::constant::fs_write_through);
    return !t::fn::fs_write_file(file, int64_t(offset), const_cast<void*>(bytes), size, &how);
}
bool read(void* file, uint64_t offset, void* bytes, uint64_t size) {
    uint64_t got = 0;
    return !t::fn::fs_read_file(&got, file, int64_t(offset), bytes, size) && got == size;
}
bool missing(const char* file) {
    int32_t kind = -1;
    return t::fn::fs_entry_kind(&kind, name_of(file)) == t::constant::fs_no_such_path;
}
// Makes a small file hold these bytes: one that is not there is made, and one that is there is given its new
// size and written from its start.
bool put(const char* name, const void* bytes, uint64_t size) {
    char file[160];
    memcpy(file, name, strlen(name) + 1);
    void* opened = nullptr;
    if (missing(file)) {
        if (!create(file, size, &opened)) return false;
    } else if (t::fn::fs_open_file(&opened, file, int32_t(t::constant::fs_write)) || t::fn::fs_set_file_size(opened, int64_t(size))) {
        if (opened) t::fn::fs_close_file(opened);
        return false;
    }
    const bool ok = write(opened, 0, bytes, size);
    t::fn::fs_close_file(opened);
    return ok;
}
// A small file's bytes, with a terminator after them. Null when it is not there or is not small.
char* take(const char* name, uint64_t& size) {
    void* opened = nullptr;
    int64_t length = 0;
    if (t::fn::fs_open_file(&opened, name_of(name), int32_t(t::constant::fs_read))) return nullptr;
    char* data = nullptr;
    if (!t::fn::fs_file_size(&length, opened) && length > 0 && uint64_t(length) <= kSmallMost) data = static_cast<char*>(allocate(size_t(length) + 1));
    if (data && !read(opened, 0, data, uint64_t(length))) { release(data); data = nullptr; }
    t::fn::fs_close_file(opened);
    if (data) { data[length] = 0; size = uint64_t(length); }
    return data;
}
// The SHA-256 of a file that has to be `bytes` long.
bool digest_of(const char* name, uint64_t bytes, uint8_t out[32]) {
    void* opened = nullptr;
    int64_t length = 0;
    if (t::fn::fs_open_file(&opened, name_of(name), int32_t(t::constant::fs_read))) return false;
    bool ok = !t::fn::fs_file_size(&length, opened) && uint64_t(length) == bytes;
    Sha256 sum;
    for (uint64_t done = 0; ok && done < bytes;) {
        const uint64_t size = bytes - done < kChunk ? bytes - done : kChunk;
        ok = read(opened, done, chunk, size);
        sum.add(chunk, size_t(size));
        done += size;
    }
    t::fn::fs_close_file(opened);
    sum.finish(out);
    return ok;
}
// Where a file of the framework's goes on the card: the folder of the program this build of the game is.
void place_of(char (&out)[160], const char* name, const char* after) {
    Line line;
    line.add("tsuchisd:/atmosphere/contents/");
    char id[17];
    for (int i = 0; i < 16; ++i) id[i] = "0123456789ABCDEF"[(uint64_t(t::constant::program_id) >> (60 - 4 * i)) & 15];
    id[16] = 0;
    line.add(id).add("/exefs/").add(name).add(after);
    memcpy(out, line.text, sizeof out - 1);
    out[sizeof out - 1] = 0;
}

// ---- What the last run left ----------------------------------------------------------------------

bool state_text(const Kept& state, Line& out) {
    out.add("{\"format\":1,\"checked\":").number(uint64_t(state.checked < 0 ? 0 : state.checked));
    out.add(",\"installed\":\"").add(state.installed).add("\",\"from\":\"").add(state.from).add("\",\"files\":[");
    for (uint32_t i = 0; i < state.count; ++i)
        out.add(i ? "," : "").add("{\"name\":\"").add(state.files[i].name).add("\",\"sha256\":\"").add(state.files[i].sha256).add("\"}");
    out.add("]}\n");
    return out.whole;
}
void save_state() {
    Line text;
    if (!state_text(kept, text)) return;
    SdScope scope;
    put(kStateFile, text.text, text.used);
}
// A release's number out of a file this wrote, or nothing: a file someone else changed is not believed.
void version_of(const Json* value, char (&out)[80]) {
    Version read{};
    out[0] = 0;
    if (value && value->kind == Json::Kind::text && value->bytes < sizeof out && strlen(value->text) == value->bytes && update::read_version(value->text, read))
        update::write_version(read, out);
}
void read_state() {
    kept = {};
    uint64_t size = 0;
    char* data = nullptr;
    { SdScope scope; data = take(kStateFile, size); }
    if (!data) return;
    const Json* root = read_json(data, size_t(size));
    const Json* format = root && root->kind == Json::Kind::object ? root->find("format") : nullptr;
    if (format && format->kind == Json::Kind::number && format->whole && format->integer == 1) {
        const Json* checked = root->find("checked");
        if (checked && checked->kind == Json::Kind::number && checked->whole && checked->integer > 0) kept.checked = checked->integer;
        version_of(root->find("installed"), kept.installed);
        version_of(root->find("from"), kept.from);
        const Json* files = root->find("files");
        for (const Json* each = files && files->kind == Json::Kind::list ? files->first : nullptr; each && kept.count < 2; each = each->next) {
            const Json* name = each->kind == Json::Kind::object ? each->find("name") : nullptr;
            const Json* sum = name ? each->find("sha256") : nullptr;
            uint8_t bytes[32];
            if (!name || name->kind != Json::Kind::text || (strcmp(name->text, kMetadataFile) && strcmp(name->text, setup.module)) ||
                !sum || sum->kind != Json::Kind::text || sum->bytes != 64 || !update::hex_bytes(sum->text, 32, bytes)) continue;
            File& file = kept.files[kept.count++];
            memcpy(file.name, name->text, strlen(name->text) + 1);
            hex(bytes, 32, file.sha256);
        }
    }
    release_json(root);
    release(data);
}

// ---- A download's thread --------------------------------------------------------------------------

https::HttpsJob job;
https::HttpsAtomic<uint32_t> failure{};
void fail_on_worker(Failure why) { failure.exchange(uint32_t(Failure::none), uint32_t(why)); }

// The list, then the signed file, into memory the game's thread made.
struct {
    char* data;
    uint64_t room, used;
} memory{};
bool is_signed_file = false;
// What the download's thread found the signed file's signature to be, for the game's thread to read it by.
uint8_t signed_hash[32], signed_signature[64];
bool signed_by_key = false;

bool memory_open(const https::HttpsJob&, void** out) {
    memory.used = 0;
    *out = &memory;
    return true;
}
bool memory_write(void*, uint64_t offset, const void* bytes, uint64_t size) {
    if (offset != memory.used || size > memory.room - memory.used) return false;
    memcpy(memory.data + offset, bytes, size_t(size));
    memory.used += size;
    return true;
}
bool memory_commit(void*) {
    signed_by_key = false;
    if (is_signed_file && memory.used >= 130 && memory.data[128] == '\n' && update::hex_bytes(memory.data, 64, signed_signature)) {
        sha256(memory.data + 129, size_t(memory.used - 129), signed_hash);
        signed_by_key = setup.verify(setup.key, signed_hash, signed_signature);
    }
    return true;
}
void memory_abort(void*) {}
const https::FileSink memory_sink{memory_open, memory_write, memory_commit, memory_abort};
// The game's thread reads the signed file with the answer its download's thread already has.
bool verified_on_worker(const uint8_t*, const uint8_t hash[32], const uint8_t signature[64]) {
    return signed_by_key && !memcmp(hash, signed_hash, 32) && !memcmp(signature, signed_signature, 64);
}

// The release's file, to the card.
void* spool = nullptr;
Sha256 spooled;
Kept next_kept{};
Line next_state; // what the card says once the files are in place

// One file of the release out of the download, written beside its place and read back.
bool stage(void* payload, const Part& part, const char* name) {
    char fresh[160];
    place_of(fresh, name, ".new");
    t::fn::fs_delete_file(fresh); // one a stopped install left
    void* out = nullptr;
    if (!create(fresh, part.bytes, &out)) { fail_on_worker(Failure::storage); return false; }
    Sha256 sum;
    bool ok = true;
    for (uint64_t done = 0; ok && done < part.bytes;) {
        const uint64_t size = part.bytes - done < kChunk ? part.bytes - done : kChunk;
        ok = read(payload, part.offset + done, chunk, size) && write(out, done, chunk, size);
        sum.add(chunk, size_t(size));
        done += size;
    }
    t::fn::fs_close_file(out);
    uint8_t found[32];
    sum.finish(found);
    if (!ok) { fail_on_worker(Failure::storage); return false; }
    if (memcmp(found, part.sha256, 32)) { fail_on_worker(Failure::digest); return false; }
    if (!digest_of(fresh, part.bytes, found) || memcmp(found, part.sha256, 32)) { fail_on_worker(Failure::storage); return false; }
    return true;
}
// Moves a staged file into its place. The old file goes first, and what replaces it is whole or is not there.
bool settle(const Part& part, const char* name) {
    char fresh[160], file[160];
    place_of(file, name, "");
    place_of(fresh, name, ".new");
    // An old file that cannot be deleted stays as it is, and so does this release of the framework.
    if (!missing(file) && t::fn::fs_delete_file(file)) return false;
    bool moved = rename_file && !rename_file(fresh, file);
    if (!moved) {
        void* in = nullptr;
        void* out = nullptr;
        moved = !t::fn::fs_open_file(&in, fresh, int32_t(t::constant::fs_read)) && create(file, part.bytes, &out);
        for (uint64_t done = 0; moved && done < part.bytes;) {
            const uint64_t size = part.bytes - done < kChunk ? part.bytes - done : kChunk;
            moved = read(in, done, chunk, size) && write(out, done, chunk, size);
            done += size;
        }
        if (out) t::fn::fs_close_file(out);
        if (in) t::fn::fs_close_file(in);
    }
    uint8_t found[32];
    if (!moved || !digest_of(file, part.bytes, found) || memcmp(found, part.sha256, 32)) {
        t::fn::fs_delete_file(file);
        return false;
    }
    t::fn::fs_delete_file(fresh);
    return true;
}
bool install(void* payload) {
    // The metadata first: the old module runs with the new metadata, and a new module might not with the old.
    if (!stage(payload, manifest.metadata, kMetadataFile) || !stage(payload, manifest.module, manifest.module_name)) return false;
    if (!settle(manifest.metadata, kMetadataFile) || !settle(manifest.module, manifest.module_name)) { fail_on_worker(Failure::storage); return false; }
    put(kStateFile, next_state.text, next_state.used);
    return true;
}

bool payload_open(const https::HttpsJob&, void** out) {
    SdScope scope;
    spooled = Sha256{};
    char file[160];
    memcpy(file, kPayloadFile, sizeof kPayloadFile);
    t::fn::fs_delete_file(file);
    if (!create(file, 0, &spool)) { fail_on_worker(Failure::storage); return false; }
    *out = &job;
    return true;
}
bool payload_write(void*, uint64_t offset, const void* bytes, uint64_t size) {
    SdScope scope;
    if (offset > manifest.payload_bytes || size > manifest.payload_bytes - offset) { fail_on_worker(Failure::size); return false; }
    if (t::fn::fs_set_file_size(spool, int64_t(offset + size)) || !write(spool, offset, bytes, size)) { fail_on_worker(Failure::storage); return false; }
    spooled.add(bytes, size_t(size));
    return true;
}
bool payload_commit(void*) {
    SdScope scope;
    t::fn::fs_close_file(spool);
    spool = nullptr;
    uint8_t found[32];
    spooled.finish(found);
    bool ok = job.received.load() == manifest.payload_bytes;
    if (!ok) fail_on_worker(Failure::size);
    else if (memcmp(found, manifest.payload_sha256, 32)) { fail_on_worker(Failure::digest); ok = false; }
    void* payload = nullptr;
    if (ok && t::fn::fs_open_file(&payload, name_of(kPayloadFile), int32_t(t::constant::fs_read))) { fail_on_worker(Failure::storage); ok = false; }
    if (ok) ok = install(payload);
    if (payload) t::fn::fs_close_file(payload);
    t::fn::fs_delete_file(name_of(kPayloadFile));
    return ok;
}
void payload_abort(void*) {
    SdScope scope;
    if (spool) { t::fn::fs_close_file(spool); spool = nullptr; }
    t::fn::fs_delete_file(name_of(kPayloadFile));
}
const https::FileSink payload_sink{payload_open, payload_write, payload_commit, payload_abort};

// ---- The game's thread ----------------------------------------------------------------------------

bool queue(const char* url, uint64_t most, uint32_t timeout_ms, const https::FileSink* sink) {
    if (url != job.url) {
        if (strlen(url) >= sizeof job.url) return false;
        memcpy(job.url, url, strlen(url) + 1);
    }
    job.kind = https::HTTPS_FILE; job.max_bytes = most; job.timeout_ms = timeout_ms; job.connect_timeout_ms = 30000; job.sink = sink;
    job.cancelled.store(0); job.error.store(0); job.http_status.store(0); job.transport_error.store(0); job.received.store(0); job.total.store(0);
    failure.store(uint32_t(Failure::none));
    return https::https_queue_file(&job);
}
// Why a download ended without what it was for, as the log has it.
void reason(Line& line) {
    switch (Failure(failure.load())) {
    case Failure::storage: line.add("the SD card could not be written"); return;
    case Failure::size: line.add("the file is not the size the release names"); return;
    case Failure::digest: line.add("the file is not the one the release names"); return;
    case Failure::none: break;
    }
    switch (job.error.load()) {
    case https::HTTPS_ERROR_TLS: line.add("the server's certificate was refused"); break;
    case https::HTTPS_ERROR_HTTP: line.add("the server answered ").number(job.http_status.load()); break;
    case https::HTTPS_ERROR_TIMEOUT: line.add("the server took too long"); break;
    case https::HTTPS_ERROR_LIMIT: line.add("the answer was too large"); break;
    case https::HTTPS_ERROR_STORAGE: line.add("the answer could not be kept"); break;
    case https::HTTPS_ERROR_PROTOCOL: line.add("the answer was not understood"); break;
    default: line.add("the network could not be reached"); break;
    }
}
// The same in a sentence for the player, who can do something about a card or a network and nothing about a digest.
void plain_reason(Line& line) {
    switch (Failure(failure.load())) {
    case Failure::storage: line.add("The SD card couldn't be written."); return;
    case Failure::size:
    case Failure::digest: line.add("The download was damaged."); return;
    case Failure::none: break;
    }
    switch (job.error.load()) {
    case https::HTTPS_ERROR_TLS: line.add("The server couldn't be trusted."); break;
    case https::HTTPS_ERROR_HTTP: line.add("The server answered with error ").number(job.http_status.load()).add("."); break;
    case https::HTTPS_ERROR_TIMEOUT: line.add("The server took too long."); break;
    case https::HTTPS_ERROR_LIMIT: line.add("The download was too large."); break;
    case https::HTTPS_ERROR_STORAGE: line.add("The download couldn't be saved."); break;
    case https::HTTPS_ERROR_PROTOCOL: line.add("The server's answer wasn't understood."); break;
    default: line.add("The network couldn't be reached."); break;
    }
}
void drop_memory() {
    release(memory.data);
    memory = {};
}
void drop_chunk() {
    release(chunk);
    chunk = nullptr;
}

// The framework's row on the Mods page: this copy's version, beside a button that names what choosing it does. A
// label is one line of a button about 30 characters wide. Confirm does nothing on a button that only tells.
void show(const Line& label, bool only_tells = false) {
    if (!setup.framework) return;
    ui::table.hold_menu_entry(setup.framework, TSUCHI_MENU_MODS, kEntry, label.text, Line().add("Version ").add(own_text).text);
    ui_mod_list_own_entry_inert(only_tells);
}
void tell(const Line& text) {
    TSUCHI_Dialog ignored{};
    if (setup.framework) dialog::table.message(setup.framework, text.text, &ignored);
}
// The row with nothing to install: where the player asks for a check.
void rest() {
    phase = Phase::quiet;
    if (updated) show(Line().add("Updated to ").add(own_text), true);
    else if (can_check) show(Line().add(up_to_date ? "Up to date" : "Check for updates"));
}
// A check that found nothing newer for this copy.
void nothing_newer() {
    up_to_date = by_player;
    by_player = false;
    rest();
}
// A check that was not made, or that found a release this copy will not believe. The log has the reason either
// way, and the player is told when the check was theirs.
void unchecked(const char* plainly) {
    const bool theirs = by_player;
    by_player = false;
    rest();
    if (theirs) tell(Line().add("Tsuchi couldn't check for updates.\n").add(plainly));
}

// Whether this copy can put a release in place itself: it needs no patch file, and the release's module is the
// file this one is.
bool installs() { return !by_hand && setup.own_patch && !strcmp(manifest.module_name, setup.module); }

void offer() {
    by_player = false;
    phase = Phase::offered;
    show(Line().add(installs() ? "Update to " : "How to get ").add(offered_text));
}

// The player is asked with the answers as the buttons, or with yes and no where the game labels its own.
bool ask(const Line& text, const char* yes, const char* no, Asked what) {
    if (!setup.framework) return false;
    if (dialog::table.ask(setup.framework, text.text, yes, no, &question) != TSUCHI_OK &&
        dialog::table.confirm(setup.framework, text.text, &question) != TSUCHI_OK) return false;
    asked = what;
    return true;
}

void fail(const Line& why, const Line& plainly) {
    note(Line().add("Tsuchi ").add(offered_text).add(" was not installed: ").add(why.text));
    phase = Phase::failed;
    show(Line().add("Try the update again"));
    Line text;
    text.add("Tsuchi ").add(offered_text).add(" wasn't installed.\n").add(plainly.text).add("\nYou still have ").add(own_text).add(".");
    if (!ask(text, "Try again", "Not now", Asked::again)) tell(text);
}

void begin_download() {
    next_kept = kept;
    memcpy(next_kept.installed, offered_text, sizeof next_kept.installed);
    memcpy(next_kept.from, own_text, sizeof next_kept.from);
    next_kept.count = 2;
    memcpy(next_kept.files[0].name, kMetadataFile, sizeof kMetadataFile);
    hex(manifest.metadata.sha256, 32, next_kept.files[0].sha256);
    memcpy(next_kept.files[1].name, manifest.module_name, sizeof manifest.module_name);
    hex(manifest.module.sha256, 32, next_kept.files[1].sha256);
    next_state = Line();
    chunk = static_cast<uint8_t*>(allocate(kChunk));
    if (!chunk || !state_text(next_kept, next_state) || !update::sibling_url(pick.url, manifest.payload, job.url) ||
        !queue(job.url, manifest.payload_bytes, 1800000, &payload_sink)) {
        drop_chunk();
        fail(Line().add("the download did not start"), Line().add("The download couldn't start."));
        return;
    }
    phase = Phase::downloading;
    shown_percent = UINT32_MAX;
    show(Line().add("Downloading ").add(offered_text), true);
}

Line ready() { return Line().add("Tsuchi ").add(offered_text).add(" is ready.\nClose Pikmin 4 and open it again to use it."); }

void download_step() {
    const uint32_t state = job.state.load();
    if (state == https::HTTPS_QUEUED || state == https::HTTPS_RUNNING) {
        // The row follows the download in steps of five in a hundred: each change draws the list again.
        const uint32_t percent = uint32_t(job.received.load() * 20 / manifest.payload_bytes) * 5;
        if (percent != shown_percent && percent < 100) {
            shown_percent = percent;
            show(Line().add("Downloading ").add(offered_text).add(": ").number(percent).add("%"), true);
        }
        return;
    }
    drop_chunk();
    if (state != https::HTTPS_SUCCEEDED) {
        Line why, plainly;
        reason(why);
        plain_reason(plainly);
        fail(why, plainly);
        return;
    }
    // The download's thread wrote this to the card after the files, for a game closed before this frame.
    kept = next_kept;
    save_state();
    phase = Phase::installed;
    note(Line().add("Tsuchi ").add(offered_text).add(" is on the SD card and loads the next time the game starts"));
    show(Line().add("Restart to use ").add(offered_text));
    tell(ready());
}

void signed_file_step() {
    const uint32_t state = job.state.load();
    if (state == https::HTTPS_QUEUED || state == https::HTTPS_RUNNING) return;
    if (state != https::HTTPS_SUCCEEDED) {
        Line line, plainly;
        line.add("Tsuchi ").add(offered_text).add(" is released, but what it holds could not be read: ");
        reason(line);
        plain_reason(plainly);
        note(line);
        drop_memory();
        unchecked(plainly.text);
        return;
    }
    const update::Read found = update::read_manifest(memory.data, size_t(memory.used), setup.key, verified_on_worker,
                                                     t::constant::program_id, t::build_key, manifest);
    drop_memory();
    constexpr char kNotBelieved[] = "The update it found couldn't be trusted.";
    if (found == update::Read::ok && update::compare(manifest.version, pick.version)) {
        note(Line().add("Tsuchi ").add(offered_text).add(" is released, but its signed file is another release's: it is left alone"));
        unchecked(kNotBelieved);
        return;
    }
    by_hand = false;
    switch (found) {
    case update::Read::ok: break;
    case update::Read::forged:
        note(Line().add("Tsuchi ").add(offered_text).add(" is released, but its file is not signed by Tsuchi's key: it is left alone"));
        unchecked(kNotBelieved);
        return;
    case update::Read::other_game:
        note(Line().add("Tsuchi ").add(offered_text).add(" is released, and has nothing for this build of the game"));
        nothing_newer();
        return;
    case update::Read::format:
        // Signed by the key, in a form a later copy reads: the row says where to get it.
        note(Line().add("Tsuchi ").add(offered_text).add(" is released, in a form this copy cannot install: install it by hand from ").add(kSite));
        by_hand = true;
        offer();
        return;
    case update::Read::malformed:
        note(Line().add("Tsuchi ").add(offered_text).add(" is released, but its signed file is not one: it is left alone"));
        unchecked(kNotBelieved);
        return;
    }
    // The release the card already holds, with an older one still running: writing it again would change nothing.
    if (kept.installed[0] && !strcmp(kept.installed, offered_text)) {
        by_player = false;
        phase = Phase::unloaded;
        show(Line().add(offered_text).add(" did not load"));
        return;
    }
    note(Line().add("Tsuchi ").add(offered_text).add(" is released: this is ").add(own_text).add(installs() ? ", which can install it from the Mods page" : ", which cannot install it itself"));
    offer();
}

void list_step() {
    const uint32_t state = job.state.load();
    if (state == https::HTTPS_QUEUED || state == https::HTTPS_RUNNING) return;
    if (state != https::HTTPS_SUCCEEDED) {
        Line line, plainly;
        line.add("Tsuchi did not look for a newer release: ");
        reason(line);
        plain_reason(plainly);
        note(line);
        drop_memory();
        unchecked(plainly.text);
        return;
    }
    const update::Found found = update::pick_release(memory.data, size_t(memory.used), mine, setup.asset, pick);
    if (found == update::Found::bad) {
        note(Line().add("Tsuchi did not look for a newer release: the list of releases was not understood"));
        drop_memory();
        unchecked("The server's answer wasn't understood.");
    } else if (found == update::Found::none) {
        // Asked again a day from now. A newer release that is not installed is looked for at every start.
        const int64_t now = setup.unix_seconds ? setup.unix_seconds() : -1;
        if (now > 0) { kept.checked = now; save_state(); }
        drop_memory();
        nothing_newer();
    } else {
        update::write_version(pick.version, offered_text);
        is_signed_file = true;
        memory.used = 0;
        if (queue(pick.url, kManifestMost, 60000, &memory_sink)) { phase = Phase::signed_file; return; }
        drop_memory();
        unchecked("The check couldn't start.");
    }
}

// Reads the list of releases: by itself a little after the game starts, and when the player chooses the row.
void begin_check(bool theirs) {
    by_player = theirs;
    up_to_date = false;
    memory.data = static_cast<char*>(allocate(kFeedMost));
    memory.room = kFeedMost;
    memory.used = 0;
    is_signed_file = false;
    if (memory.data && queue(setup.feed, kFeedMost, 60000, &memory_sink)) {
        phase = Phase::list;
        if (theirs) show(Line().add("Checking..."), true);
        return;
    }
    drop_memory();
    unchecked("The check couldn't start.");
}

// `"update_check": false` in the framework's settings file keeps it from asking by itself. The row still asks
// when the player chooses it.
bool asking_allowed() {
    char* data = nullptr;
    uint64_t size = 0;
    if (game::read_whole_file(kSettingsFile, data, size) != TSUCHI_OK) return true;
    bool allowed = true;
    if (size <= kSmallMost) {
        const Json* root = read_json(data, size_t(size));
        const Json* wanted = root && root->kind == Json::Kind::object ? root->find("update_check") : nullptr;
        if (wanted && wanted->kind != Json::Kind::boolean) mod_note(kFrameworkLogId, "settings.json: update_check is true or false");
        allowed = !wanted || wanted->kind != Json::Kind::boolean || wanted->boolean;
        release_json(root);
    }
    release(data);
    return allowed;
}

// The release the player unpacked into the mod folder says which it is. When it is newer than this copy, this
// copy is one an update wrote to the card, loaded in place of the newer one.
bool newer_in_mod_folder(char (&out)[80]) {
    char* data = nullptr;
    uint64_t size = 0;
    if (game::read_whole_file(kMarkerFile, data, size) != TSUCHI_OK) return false;
    Version there{};
    bool newer = false;
    if (size <= kSmallMost) {
        const Json* root = read_json(data, size_t(size));
        const Json* version = root && root->kind == Json::Kind::object ? root->find("version") : nullptr;
        newer = version && version->kind == Json::Kind::text && strlen(version->text) == version->bytes &&
                update::read_version(version->text, there) && update::compare(there, mine) > 0;
        release_json(root);
    }
    release(data);
    if (newer) update::write_version(there, out);
    return newer;
}
// Takes this copy's files off the card, when they are the ones an update wrote there.
bool stand_down() {
    if (kept.count != 2 || strcmp(kept.installed, own_text)) return false;
    chunk = static_cast<uint8_t*>(allocate(kChunk));
    if (!chunk) return false;
    bool gone = true;
    {
        SdScope scope;
        for (uint32_t i = 0; i < kept.count; ++i) {
            char file[160];
            place_of(file, kept.files[i].name, "");
            void* opened = nullptr;
            int64_t length = 0;
            if (t::fn::fs_open_file(&opened, file, int32_t(t::constant::fs_read))) { gone = gone && missing(file); continue; }
            const bool sized = !t::fn::fs_file_size(&length, opened) && length > 0;
            t::fn::fs_close_file(opened);
            uint8_t found[32];
            char text[65];
            if (!sized || !digest_of(file, uint64_t(length), found)) { gone = false; continue; }
            hex(found, 32, text);
            if (strcmp(text, kept.files[i].sha256) || t::fn::fs_delete_file(file)) gone = false;
        }
    }
    drop_chunk();
    if (gone) {
        const int64_t checked = kept.checked;
        kept = {};
        kept.checked = checked;
        save_state();
    }
    return gone;
}

bool card_ready() {
    return game::files_known() && t::bound(t::fn::fs_entry_kind) && t::bound(t::fn::fs_create_folder) && t::bound(t::fn::fs_create_file) &&
           t::bound(t::fn::fs_open_file) && t::bound(t::fn::fs_close_file) && t::bound(t::fn::fs_file_size) && t::bound(t::fn::fs_read_file) &&
           t::bound(t::fn::fs_write_file) && t::bound(t::fn::fs_set_file_size) && t::bound(t::fn::fs_delete_file) && sd_card_mounted();
}

// Once, a little after the game starts: what the last run left, then the list of releases.
void begin() {
    phase = Phase::quiet;
    if (!card_ready()) return;
    const uint64_t library = game::module_containing(game::global<uint64_t>(t::data::system_library_anchor));
    rename_file = reinterpret_cast<Rename>(game::module_symbol(library, "_ZN2nn2fs10RenameFileEPKcS2_"));
    read_state();
    // Whether this copy is the one an update wrote to the card: the record names this version and the file is there.
    bool from_card = kept.count == 2 && !strcmp(kept.installed, own_text);
    {
        // What a run that stopped part-way left.
        SdScope scope;
        char file[160];
        t::fn::fs_delete_file(name_of(kPayloadFile));
        place_of(file, kMetadataFile, ".new");
        t::fn::fs_delete_file(file);
        place_of(file, setup.module, ".new");
        t::fn::fs_delete_file(file);
        place_of(file, setup.module, "");
        from_card = from_card && !missing(file);
    }
    Version installed{};
    const bool wrote = kept.installed[0] && update::read_version(kept.installed, installed);
    if (wrote && !update::compare(installed, mine) && kept.from[0]) {
        note(Line().add("Tsuchi updated itself from ").add(kept.from).add(" to ").add(own_text));
        kept.from[0] = 0;
        save_state();
        updated = true;
    } else if (wrote && update::compare(installed, mine) > 0) {
        note(Line().add("Tsuchi ").add(kept.installed).add(" is on the SD card, but this is ").add(own_text)
                 .add(": what runs the game did not load it from there. In an emulator, turn on the SDMC add-on for the game, or install ")
                 .add(kept.installed).add(" by hand."));
    }
    if (from_card) note(Line().add("this is Tsuchi ").add(own_text).add(" from the game's folder on the SD card, where an update wrote it"));
    char newer[80];
    if (from_card && newer_in_mod_folder(newer)) {
        if (stand_down()) {
            note(Line().add("Tsuchi ").add(newer).add(" is installed in the mod folder, and ").add(own_text)
                     .add(", which an update wrote to the SD card, loaded in its place. Its files are taken off the card: ").add(newer).add(" loads the next time the game starts."));
            memcpy(offered_text, newer, sizeof offered_text);
            phase = Phase::standing_down;
            show(Line().add("Restart to use ").add(newer));
        } else {
            note(Line().add("Tsuchi ").add(newer).add(" is installed in the mod folder, but ").add(own_text)
                     .add(" loaded in its place from the SD card. Delete ").add(setup.module).add(" and main.npdm from atmosphere/contents/<the game's ID>/exefs on the SD card."));
        }
        return;
    }
    can_check = setup.feed[0] && setup.key && setup.verify;
    rest();
    if (!can_check || !asking_allowed()) return;
    const int64_t now = setup.unix_seconds ? setup.unix_seconds() : -1;
    if (now > 0 && kept.checked > 0 && now >= kept.checked && now - kept.checked < kCheckEvery) return;
    begin_check(false);
}

void tick() {
    switch (phase) {
    case Phase::waiting: if (++frames >= kFramesBefore) begin(); break;
    case Phase::list: list_step(); break;
    case Phase::signed_file: signed_file_step(); break;
    case Phase::downloading: download_step(); break;
    default: break;
    }
}

void chosen(void*, const TSUCHI_UiEntryChosen* event) {
    if (event->menu != TSUCHI_MENU_MODS || strcmp(event->entry, kEntry) || asked != Asked::nothing) return;
    switch (phase) {
    case Phase::quiet:
        if (can_check && !updated) begin_check(true);
        break;
    case Phase::list:
    case Phase::signed_file:
        // The check made by itself is under way: it is the player's from here, and says how it ends.
        by_player = true;
        show(Line().add("Checking..."), true);
        break;
    case Phase::offered:
        if (!installs()) {
            tell(Line().add("This copy of Tsuchi can't update itself.\nGet ").add(offered_text).add(" from ").add(kSite).add("\nand install it by hand."));
        } else {
            ask(Line().add("Update Tsuchi from ").add(own_text).add(" to ").add(offered_text).add("?\nThe download is ").megabytes(manifest.payload_bytes).add("."),
                "Download", "Not now", Asked::download);
        }
        break;
    case Phase::failed:
        begin_download(); // the player said yes to this download before it failed
        break;
    case Phase::installed:
        tell(ready());
        break;
    case Phase::standing_down:
        tell(Line().add("Tsuchi ").add(offered_text).add(" is in the mod folder.\nClose Pikmin 4 and open it again to use it."));
        break;
    case Phase::unloaded:
        tell(Line().add("Tsuchi ").add(offered_text).add(" is on the SD card, but the older copy still loads.\nIn an emulator, turn on the SDMC add-on for Pikmin 4,\nor get ")
                 .add(offered_text).add(" from ").add(kSite).add(" and install it by hand."));
        break;
    default: break;
    }
}

void answered(void*, const TSUCHI_DialogAnswered* event) {
    if (asked == Asked::nothing || event->dialog.id != question.id) return;
    const bool download = (asked == Asked::download && phase == Phase::offered) || (asked == Asked::again && phase == Phase::failed);
    asked = Asked::nothing;
    question = {};
    if (event->accepted && download) begin_download();
}

} // namespace

void update_start(const UpdateSetup& given) {
    if (started || !update::read_version(given.version, mine)) return;
    started = true;
    setup = given;
    update::write_version(mine, own_text);
    if (!each_engine_frame(tick)) return;
    if (!setup.framework) return;
    TSUCHI_Subscription subscription{};
    ui::table.on_entry_chosen(setup.framework, chosen, nullptr, &subscription);
    dialog::table.on_answered(setup.framework, answered, nullptr, &subscription);
}

} // namespace tsuchi
