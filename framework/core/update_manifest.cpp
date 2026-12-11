#include "update_manifest.h"

#include <string.h>

#include "json.h"
#include "sha256.h"

namespace tsuchi::update {

namespace {

constexpr uint64_t kMostPayload = 64ull << 20, kMostModule = 32ull << 20, kMostMetadata = 64ull << 10;

bool digit(char c) { return c >= '0' && c <= '9'; }
bool letter(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }

// One of a version's three numbers: no sign, no leading zero, at most six digits.
bool number(const char*& at, uint32_t& out) {
    if (!digit(*at) || (*at == '0' && digit(at[1]))) return false;
    uint32_t value = 0, digits = 0;
    for (; digit(*at); ++at) {
        if (++digits > 6) return false;
        value = value * 10 + uint32_t(*at - '0');
    }
    out = value;
    return true;
}

// The part of a prerelease up to the next dot, and whether it is all digits.
size_t identifier(const char* at, bool& numeric) {
    size_t length = 0;
    numeric = true;
    for (; at[length] && at[length] != '.'; ++length) numeric = numeric && digit(at[length]);
    return length;
}

int order(uint64_t a, uint64_t b) { return a < b ? -1 : a > b ? 1 : 0; }

// SemVer's order for the parts after the hyphen. Neither is empty.
int compare_pre(const char* a, const char* b) {
    for (;;) {
        bool a_numeric = false, b_numeric = false;
        const size_t a_length = identifier(a, a_numeric), b_length = identifier(b, b_numeric);
        if (a_numeric != b_numeric) return a_numeric ? -1 : 1; // a number comes before a word
        int found = 0;
        if (a_numeric) {
            // Without leading zeros, the longer number is the larger.
            found = order(a_length, b_length);
            if (!found) found = memcmp(a, b, a_length);
        } else {
            found = memcmp(a, b, a_length < b_length ? a_length : b_length);
            if (!found) found = order(a_length, b_length);
        }
        if (found) return found < 0 ? -1 : 1;
        a += a_length, b += b_length;
        if (!*a || !*b) return *a ? 1 : *b ? -1 : 0; // the one with more parts is the later
        ++a, ++b;
    }
}

bool name_valid(const char* name, size_t bytes) {
    if (!bytes || bytes >= kNameBytes || name[0] == '.' || strlen(name) != bytes) return false;
    for (size_t i = 0; i < bytes; ++i)
        if (!digit(name[i]) && !letter(name[i]) && name[i] != '.' && name[i] != '-' && name[i] != '_') return false;
    return true;
}

// The module's own C library is small: no strncmp, strrchr or strpbrk.
bool secure(const char* url) { return strlen(url) >= 8 && !memcmp(url, "https://", 8); }

bool text_of(const Json* value, const char*& out) {
    if (!value || value->kind != Json::Kind::text || strlen(value->text) != value->bytes) return false;
    out = value->text;
    return true;
}

bool size_of(const Json* value, uint64_t most, uint64_t& out) {
    if (!value || value->kind != Json::Kind::number || !value->whole || value->integer < 0 || uint64_t(value->integer) > most) return false;
    out = uint64_t(value->integer);
    return true;
}

bool digest_of(const Json* value, uint8_t out[32]) {
    const char* text = nullptr;
    return text_of(value, text) && strlen(text) == 64 && hex_bytes(text, 32, out);
}

// A file inside the downloaded one: where it starts, how long it is, and its SHA-256.
bool part_of(const Json* value, uint64_t payload, uint64_t most, Part& out) {
    if (!value || value->kind != Json::Kind::object) return false;
    return size_of(value->find("offset"), payload, out.offset) && size_of(value->find("bytes"), most, out.bytes) && out.bytes &&
           out.bytes <= payload - out.offset && digest_of(value->find("sha256"), out.sha256);
}

Read read_body(const Json* root, uint64_t program, const char* build, Manifest& out) {
    if (!root || root->kind != Json::Kind::object) return Read::malformed;
    uint64_t format = 0;
    if (!size_of(root->find("format"), UINT32_MAX, format)) return Read::malformed;
    if (format != 1) return Read::format;
    const char* version = nullptr;
    if (!text_of(root->find("version"), version) || !read_version(version, out.version)) return Read::malformed;
    const Json* payload = root->find("payload");
    const char* name = nullptr;
    if (!payload || payload->kind != Json::Kind::object || !text_of(payload->find("name"), name) || !name_valid(name, strlen(name)) ||
        !size_of(payload->find("bytes"), kMostPayload, out.payload_bytes) || !out.payload_bytes ||
        !digest_of(payload->find("sha256"), out.payload_sha256)) return Read::malformed;
    memcpy(out.payload, name, strlen(name) + 1);
    if (!part_of(root->find("module"), out.payload_bytes, kMostModule, out.module)) return Read::malformed;
    const char* module = nullptr;
    if (!text_of(root->find("module")->find("name"), module) || !name_valid(module, strlen(module)) || strlen(module) >= sizeof out.module_name)
        return Read::malformed;
    memcpy(out.module_name, module, strlen(module) + 1);
    const Json* builds = root->find("builds");
    const Json* metadata = root->find("metadata");
    if (!builds || builds->kind != Json::Kind::list || !metadata || metadata->kind != Json::Kind::object) return Read::malformed;
    bool served = false;
    for (const Json* each = builds->first; each; each = each->next) {
        const char* key = nullptr;
        if (!text_of(each, key)) return Read::malformed;
        served = served || !strcmp(key, build);
    }
    char id[17];
    for (int i = 0; i < 16; ++i) id[i] = "0123456789ABCDEF"[(program >> (60 - 4 * i)) & 15];
    id[16] = 0;
    const Json* own = metadata->find(id);
    if (!served || !own) return Read::other_game;
    return part_of(own, out.payload_bytes, kMostMetadata, out.metadata) ? Read::ok : Read::malformed;
}

} // namespace

bool read_version(const char* text, Version& out) {
    if (!text) return false;
    out = {};
    const char* at = text + (*text == 'v');
    if (!number(at, out.major) || *at++ != '.' || !number(at, out.minor) || *at++ != '.' || !number(at, out.patch)) return false;
    if (!*at) return true;
    if (*at++ != '-') return false;
    const size_t length = strlen(at);
    if (!length || length >= sizeof out.pre) return false;
    for (const char* part = at;;) {
        bool numeric = false;
        const size_t size = identifier(part, numeric);
        if (!size || (numeric && size > 1 && *part == '0')) return false;
        for (size_t i = 0; i < size; ++i) if (!digit(part[i]) && !letter(part[i]) && part[i] != '-') return false;
        part += size;
        if (!*part) break;
        ++part;
    }
    memcpy(out.pre, at, length + 1);
    return true;
}

int compare(const Version& a, const Version& b) {
    if (const int found = order(a.major, b.major)) return found;
    if (const int found = order(a.minor, b.minor)) return found;
    if (const int found = order(a.patch, b.patch)) return found;
    if (!a.pre[0] || !b.pre[0]) return a.pre[0] ? -1 : b.pre[0] ? 1 : 0; // the one without the part is the release itself
    return compare_pre(a.pre, b.pre);
}

void write_version(const Version& version, char* out) {
    char* at = out;
    const uint32_t numbers[] = {version.major, version.minor, version.patch};
    for (int i = 0; i < 3; ++i) {
        char digits[11];
        int used = 0;
        uint32_t value = numbers[i];
        do { digits[used++] = char('0' + value % 10); value /= 10; } while (value);
        while (used) *at++ = digits[--used];
        *at++ = '.';
    }
    --at;
    if (version.pre[0]) {
        *at++ = '-';
        const size_t length = strlen(version.pre);
        memcpy(at, version.pre, length);
        at += length;
    }
    *at = 0;
}

Found pick_release(const char* json, size_t bytes, const Version& own, const char* asset, Pick& out) {
    const Json* root = read_json(json, bytes);
    if (!root || root->kind != Json::Kind::list) {
        release_json(root);
        return Found::bad;
    }
    Found found = Found::none;
    for (const Json* each = root->first; each; each = each->next) {
        if (each->kind != Json::Kind::object) continue;
        const Json* draft = each->find("draft");
        const Json* assets = each->find("assets");
        const char* tag = nullptr;
        Version version{};
        if ((draft && (draft->kind != Json::Kind::boolean || draft->boolean)) || !text_of(each->find("tag_name"), tag) ||
            !read_version(tag, version) || !assets || assets->kind != Json::Kind::list) continue;
        // A trial of a release is for the players who already run one.
        if (compare(version, own) <= 0 || (version.pre[0] && !own.pre[0])) continue;
        if (found == Found::newer && compare(version, out.version) <= 0) continue;
        for (const Json* file = assets->first; file; file = file->next) {
            const char* name = nullptr;
            const char* url = nullptr;
            if (file->kind != Json::Kind::object || !text_of(file->find("name"), name) || strcmp(name, asset) ||
                !text_of(file->find("browser_download_url"), url) || strlen(url) >= kUrlBytes || !secure(url)) continue;
            out.version = version;
            memcpy(out.url, url, strlen(url) + 1);
            found = Found::newer;
            break;
        }
    }
    release_json(root);
    return found;
}

Read read_manifest(const char* text, size_t bytes, const uint8_t key[64], Verify verify, uint64_t program,
                   const char* build, Manifest& out) {
    out = {};
    uint8_t signature[64], hash[32];
    if (!text || !key || !verify || !build || bytes < 130 || text[128] != '\n' || !hex_bytes(text, 64, signature)) return Read::malformed;
    const char* body = text + 129;
    const size_t size = bytes - 129;
    sha256(body, size, hash);
    if (!verify(key, hash, signature)) return Read::forged;
    const Json* root = read_json(body, size);
    const Read result = read_body(root, program, build, out);
    release_json(root);
    return result;
}

bool sibling_url(const char* url, const char* name, char* out) {
    if (!url || !name || !out || !secure(url) || !name_valid(name, strlen(name))) return false;
    const char* last = nullptr;
    for (const char* at = url + 8; *at; ++at) {
        if (*at == '?' || *at == '#') return false;
        if (*at == '/') last = at;
    }
    if (!last) return false;
    const size_t folder = size_t(last - url) + 1, length = strlen(name);
    if (folder + length >= kUrlBytes) return false;
    memcpy(out, url, folder);
    memcpy(out + folder, name, length + 1);
    return true;
}

bool hex_bytes(const char* text, size_t count, uint8_t* out) {
    for (size_t i = 0; i < 2 * count; ++i) {
        const char c = text[i];
        const int value = digit(c) ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        if (value < 0) return false;
        if (i & 1) out[i / 2] = uint8_t(out[i / 2] | value);
        else out[i / 2] = uint8_t(value << 4);
    }
    return true;
}

} // namespace tsuchi::update
