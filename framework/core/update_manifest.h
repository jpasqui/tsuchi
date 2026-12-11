// What a release says to a copy of the framework that looks for a newer one: the list of releases it is found
// in, and the signed file that names what to download. Nothing here touches the game, a file or the network.
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace tsuchi::update {

// A release's number, as SemVer orders them: 0.4.1, or 0.4.1-rc.1, which comes before 0.4.1.
struct Version {
    uint32_t major, minor, patch;
    char pre[40]; // the part after the hyphen, or empty
};
// Reads "0.4.1", "0.4.1-rc.1" or either after a "v". False for anything else.
bool read_version(const char* text, Version& out);
// Below zero when `a` is the older, zero when they are the same release, above zero when `a` is the newer.
int compare(const Version& a, const Version& b);
// "0.4.1-rc.1". `out` holds 80 bytes.
void write_version(const Version& version, char* out);

constexpr size_t kUrlBytes = 2048, kNameBytes = 96;

// A release in the list that is newer than the one asking.
struct Pick {
    Version version;
    char url[kUrlBytes]; // where its signed file is
};
enum class Found { newer, none, bad };
// The newest published release in a list of releases, as api.github.com gives one, that is newer than `own` and has
// a file named `asset`. `none` when there is no such release, `bad` when the text is not such a list.
Found pick_release(const char* json, size_t bytes, const Version& own, const char* asset, Pick& out);

// A file inside the one that is downloaded.
struct Part {
    uint64_t offset, bytes;
    uint8_t sha256[32];
};
struct Manifest {
    Version version;
    char payload[kNameBytes]; // the downloaded file's name, beside the signed file
    uint64_t payload_bytes;
    uint8_t payload_sha256[32];
    char module_name[16]; // the module's file name, such as subsdk9
    Part module;   // the framework's module
    Part metadata; // the process metadata for the program that asked
};
enum class Read {
    ok,
    malformed,  // not a signed file of this kind
    forged,     // the signature is not the key's
    format,     // signed, and of a kind this copy does not read: a later one
    other_game, // signed, and with nothing for this program or this build of the game
};
// True when `signature` (r then s, 32 bytes each) is the key's over `hash`.
using Verify = bool (*)(const uint8_t key[64], const uint8_t hash[32], const uint8_t signature[64]);
// Reads a signed file: a line of 128 hexadecimal digits, the signature of everything after it, then JSON.
// Nothing of the JSON is believed before the signature is found to be `key`'s (x then y, 32 bytes each).
// `program` is the running program's ID and `build` the key of the running build of the game, such as "1.1.1".
Read read_manifest(const char* text, size_t bytes, const uint8_t key[64], Verify verify, uint64_t program,
                   const char* build, Manifest& out);

// The address of `name` beside the file at `url`: the same address with its last part replaced. False when
// either is not what it has to be, or the result does not fit kUrlBytes.
bool sibling_url(const char* url, const char* name, char* out);

// Hexadecimal digits to bytes: `count` bytes from 2 * `count` digits. False for any other character.
bool hex_bytes(const char* text, size_t count, uint8_t* out);

} // namespace tsuchi::update
