// Checks of what the framework reads when it looks for a newer release of itself.
//
// With no arguments: the reader on its own, with a stand-in for the signature check. Exits with the number of
// failures. With a key, a signed file, a program ID and a build's key: reads the file with the signature check the
// module uses, prints what it names, and exits with what the reader found (0 when it is believed).
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "https_tls.h"
#include "registry.h"
#include "sha256.h"
#include "update_manifest.h"

extern "C" bool tsuchi_https_verify_p256(const uint8_t* key, const uint8_t* hash, const uint8_t* signature);

namespace {

using namespace tsuchi::update;

int failures = 0;
#define CHECK(condition) \
    do { \
        if (!(condition)) { \
            std::printf("%s:%d: %s\n", __FILE__, __LINE__, #condition); \
            ++failures; \
        } \
    } while (0)

std::string hex(const uint8_t* bytes, size_t size) {
    std::string out;
    for (size_t i = 0; i < size; ++i) {
        char pair[3];
        std::snprintf(pair, sizeof pair, "%02x", bytes[i]);
        out += pair;
    }
    return out;
}

// A stand-in signature: the hash twice. The key's first byte says whether it is this stand-in's key.
bool stand_in(const uint8_t key[64], const uint8_t hash[32], const uint8_t signature[64]) {
    return key[0] == 7 && !std::memcmp(signature, hash, 32) && !std::memcmp(signature + 32, hash, 32);
}
std::string stand_in_signed(const std::string& body) {
    uint8_t hash[32];
    tsuchi::sha256(body.data(), body.size(), hash);
    return hex(hash, 32) + hex(hash, 32) + "\n" + body;
}
const uint8_t kKey[64] = {7};
const uint8_t kOtherKey[64] = {8};
constexpr uint64_t kProgram = 0x0100B7C00933A000ull;
const std::string kDigest(64, 'a');

std::string body(const std::string& version = "0.5.0", const std::string& format = "1", const std::string& module = R"({"name":"subsdk9","offset":0,"bytes":1000,"sha256":")" + kDigest + R"("})",
                 const std::string& payload = R"({"name":"Tsuchi-update-0.5.0.bin","bytes":1200,"sha256":")" + kDigest + R"("})",
                 const std::string& metadata = R"({"0100B7C00933A000":{"offset":1000,"bytes":200,"sha256":")" + kDigest + R"("}})") {
    return "{\"format\":" + format + ",\"version\":\"" + version + "\",\"payload\":" + payload + ",\"module\":" + module +
           ",\"builds\":[\"1.1.1\",\"2.0.0\"],\"metadata\":" + metadata + "}\n";
}
Read read(const std::string& text, Manifest& out, const uint8_t* key = kKey, uint64_t program = kProgram, const char* build = "1.1.1") {
    return read_manifest(text.data(), text.size(), key, stand_in, program, build, out);
}

void versions() {
    Version v{};
    CHECK(read_version("0.4.1", v) && v.major == 0 && v.minor == 4 && v.patch == 1 && !v.pre[0]);
    CHECK(read_version("v12.0.345", v) && v.major == 12 && v.minor == 0 && v.patch == 345);
    CHECK(read_version("0.5.0-rc.1", v) && !std::strcmp(v.pre, "rc.1"));
    CHECK(read_version("1.0.0-x-y.0.z7", v) && !std::strcmp(v.pre, "x-y.0.z7"));
    for (const char* bad : {"", "v", "1", "1.2", "1.2.3.4", "01.2.3", "1.02.3", "1.2.03", "1.2.3-", "1.2.3-a..b", "1.2.3-01", "1.2.3-a_b",
                            "1.2.3+build", "1.2.3 ", " 1.2.3", "1.2.x", "1234567.0.0", "-1.2.3", "1.2.3-aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"})
        CHECK(!read_version(bad, v));
    CHECK(!read_version(nullptr, v));
    // SemVer's own example of the order, with releases around it.
    const char* order[] = {"0.4.1", "0.5.0-alpha", "0.5.0-alpha.1", "0.5.0-alpha.beta", "0.5.0-beta", "0.5.0-beta.2", "0.5.0-beta.11",
                           "0.5.0-rc.1", "0.5.0", "0.5.1", "0.10.0", "1.0.0-0", "1.0.0"};
    const size_t count = sizeof order / sizeof *order;
    for (size_t i = 0; i < count; ++i)
        for (size_t j = 0; j < count; ++j) {
            Version a{}, b{};
            CHECK(read_version(order[i], a) && read_version(order[j], b));
            const int found = compare(a, b);
            if ((found < 0) != (i < j) || (found > 0) != (i > j)) {
                std::printf("  %s against %s gave %d\n", order[i], order[j], found);
                ++failures;
            }
            char text[80];
            write_version(a, text);
            CHECK(!std::strcmp(text, order[i]));
        }
}

std::string release(const char* tag, const char* asset, bool draft = false, const char* url = nullptr) {
    std::string out = std::string("{\"tag_name\":\"") + tag + "\",\"draft\":" + (draft ? "true" : "false") + ",\"prerelease\":true,\"body\":\"notes \\\"quoted\\\"\",\"assets\":[";
    out += "{\"name\":\"Tsuchi-0.0.0.zip\",\"browser_download_url\":\"https://example.test/zip\"}";
    if (asset) out += std::string(",{\"name\":\"") + asset + "\",\"size\":900,\"browser_download_url\":\"" + (url ? url : (std::string("https://example.test/download/") + tag + "/" + asset).c_str()) + "\"}";
    return out + "]}";
}
Found pick(const std::string& list, const char* own_text, Pick& out) {
    Version own{};
    CHECK(read_version(own_text, own));
    return pick_release(list.data(), list.size(), own, "Tsuchi-update.txt", out);
}

void lists() {
    Pick out{};
    char text[80];
    // The newest with the file, whatever the order: not a draft, not one without the file, not an older one.
    const std::string list = "[" + release("v0.4.1", "Tsuchi-update.txt") + "," + release("v0.6.0", "Tsuchi-update.txt", true) + "," +
                             release("v0.5.1", nullptr) + "," + release("v0.4.2", "Tsuchi-update.txt") + "," + release("v0.5.0", "Tsuchi-update.txt") + "," +
                             release("nightly", "Tsuchi-update.txt") + "," + release("v0.7.0-rc.1", "Tsuchi-update.txt") + ",7]";
    CHECK(pick(list, "0.4.1", out) == Found::newer);
    write_version(out.version, text);
    CHECK(!std::strcmp(text, "0.5.0") && !std::strcmp(out.url, "https://example.test/download/v0.5.0/Tsuchi-update.txt"));
    // A trial of a release is offered to a copy that is one.
    CHECK(pick(list, "0.5.0-rc.2", out) == Found::newer);
    write_version(out.version, text);
    CHECK(!std::strcmp(text, "0.7.0-rc.1"));
    CHECK(pick(list, "0.5.0", out) == Found::none);
    CHECK(pick(list, "0.9.0", out) == Found::none);
    CHECK(pick("[]", "0.4.1", out) == Found::none);
    // An address that is not https is not taken.
    CHECK(pick("[" + release("v0.5.0", "Tsuchi-update.txt", false, "http://example.test/x") + "]", "0.4.1", out) == Found::none);
    for (const char* bad : {"", "{}", "null", "[", "{\"message\":\"API rate limit exceeded\"}", "<html>"})
        CHECK(pick(bad, "0.4.1", out) == Found::bad);
}

void manifests() {
    Manifest out{};
    char text[80];
    CHECK(read(stand_in_signed(body()), out) == Read::ok);
    write_version(out.version, text);
    CHECK(!std::strcmp(text, "0.5.0") && !std::strcmp(out.payload, "Tsuchi-update-0.5.0.bin") && out.payload_bytes == 1200);
    CHECK(!std::strcmp(out.module_name, "subsdk9") && out.module.offset == 0 && out.module.bytes == 1000 && out.module.sha256[0] == 0xaa && out.module.sha256[31] == 0xaa);
    CHECK(out.metadata.offset == 1000 && out.metadata.bytes == 200 && out.payload_sha256[5] == 0xaa);
    // The signature is checked before anything is read, over every byte after the first line.
    std::string changed = stand_in_signed(body());
    changed[changed.size() - 3] = ' ';
    CHECK(read(changed, out) == Read::forged);
    CHECK(read(stand_in_signed(body()), out, kOtherKey) == Read::forged);
    CHECK(read(std::string(128, '0') + "\n" + body(), out) == Read::forged);
    CHECK(read(stand_in_signed(body()).substr(0, 100), out) == Read::malformed);
    CHECK(read(std::string(128, 'g') + "\n" + body(), out) == Read::malformed);
    CHECK(read(stand_in_signed(body()).replace(128, 1, " "), out) == Read::malformed);
    CHECK(read_manifest(nullptr, 500, kKey, stand_in, kProgram, "1.1.1", out) == Read::malformed);
    // Signed, and not something to install here.
    CHECK(read(stand_in_signed(body("0.5.0", "2")), out) == Read::format);
    CHECK(read(stand_in_signed(body()), out, kKey, 0x0400B7C00933A000ull) == Read::other_game);
    CHECK(read(stand_in_signed(body()), out, kKey, kProgram, "sw2") == Read::other_game);
    // Signed, and wrong.
    const std::string module_start = R"({"name":"subsdk9","offset":)";
    const std::string digest = R"(,"sha256":")" + kDigest + R"("})";
    for (const std::string& bad : {
             body("0.5"), body("0.5.0", "\"1\""), body("0.5.0", "1.5"),
             body("0.5.0", "1", module_start + "300,\"bytes\":1000" + digest),             // past the end of the download
             body("0.5.0", "1", module_start + "0,\"bytes\":0" + digest),
             body("0.5.0", "1", module_start + "-1,\"bytes\":10" + digest),
             body("0.5.0", "1", module_start + "0,\"bytes\":10,\"sha256\":\"abc\"}"),
             body("0.5.0", "1", R"({"name":"../subsdk9","offset":0,"bytes":10)" + digest),
             body("0.5.0", "1", R"({"name":"a-very-long-module-name","offset":0,"bytes":10)" + digest),
             body("0.5.0", "1", R"({"offset":0,"bytes":10)" + digest),
             body("0.5.0", "1", "7"),
             body("0.5.0", "1", module_start + "0,\"bytes\":1000" + digest, R"({"name":"a/b.bin","bytes":1200)" + digest),
             body("0.5.0", "1", module_start + "0,\"bytes\":1000" + digest, R"({"name":".hidden","bytes":1200)" + digest),
             body("0.5.0", "1", module_start + "0,\"bytes\":1000" + digest, R"({"name":"x.bin","bytes":0)" + digest),
             body("0.5.0", "1", module_start + "0,\"bytes\":1000" + digest, R"({"name":"x.bin","bytes":99999999999)" + digest),
             body("0.5.0", "1", module_start + "0,\"bytes\":1000" + digest, R"({"name":"x.bin","bytes":1200)" + digest,
                  R"({"0100B7C00933A000":{"offset":1100,"bytes":200)" + digest + "}"),
             std::string("[1]\n"), std::string("not json\n")})
        CHECK(read(stand_in_signed(bad), out) == Read::malformed);
}

void addresses() {
    char out[kUrlBytes];
    CHECK(sibling_url("https://github.com/o/r/releases/download/v0.5.0/Tsuchi-update.txt", "Tsuchi-update-0.5.0.bin", out) &&
          !std::strcmp(out, "https://github.com/o/r/releases/download/v0.5.0/Tsuchi-update-0.5.0.bin"));
    CHECK(sibling_url("https://localhost:8443/a", "b.bin", out) && !std::strcmp(out, "https://localhost:8443/b.bin"));
    CHECK(!sibling_url("http://example.test/a", "b.bin", out));
    CHECK(!sibling_url("https://example.test", "b.bin", out));
    CHECK(!sibling_url("https://example.test/a?x=1", "b.bin", out));
    CHECK(!sibling_url("https://example.test/a#x", "b.bin", out));
    CHECK(!sibling_url("https://example.test/a", "../b.bin", out));
    CHECK(!sibling_url("https://example.test/a", "", out));
    CHECK(!sibling_url(("https://example.test/" + std::string(kUrlBytes, 'a') + "/x").c_str(), "b.bin", out));
    uint8_t bytes[4];
    CHECK(hex_bytes("00ff7Fa0", 4, bytes) && bytes[0] == 0 && bytes[1] == 0xff && bytes[2] == 0x7f && bytes[3] == 0xa0);
    CHECK(!hex_bytes("00ff7g", 3, bytes));
}

// The module's signature check needs only memory from the platform.
void* heap_allocate(uint64_t bytes) { return std::malloc(size_t(bytes)); }
void heap_free(void* block) { std::free(block); }
bool no_random(void*, uint64_t) { return false; }
int64_t no_time() { return -1; }
uint64_t no_clock() { return 0; }
void no_sleep(uint32_t) {}
int no_open(const tsuchi::https::HttpsJob&, const char*, uint16_t, uint64_t, int*) { return -1; }
int32_t no_read(int, void*, uint32_t) { return -1; }
int32_t no_write(int, const void*, uint32_t) { return -1; }
void no_close(int) {}
const unsigned char kNoRoots[] = "";

int with_the_real_check(char** args) {
    static const tsuchi::https::HttpsPlatform platform{heap_allocate, heap_free, heap_allocate, heap_free, no_random, no_time, no_clock, no_sleep,
                                                       no_open, no_read, no_write, no_close, nullptr, nullptr, nullptr, nullptr, kNoRoots, 1};
    if (!tsuchi::https::set_https_tls_platform(&platform)) return 90;
    uint8_t key[64];
    if (std::strlen(args[1]) != 128 || !hex_bytes(args[1], 64, key)) return 91;
    FILE* file = std::fopen(args[2], "rb");
    if (!file) return 92;
    std::vector<char> text(1 << 20);
    const size_t size = std::fread(text.data(), 1, text.size(), file);
    std::fclose(file);
    Manifest out{};
    const Read found = read_manifest(text.data(), size, key, tsuchi_https_verify_p256, std::strtoull(args[3], nullptr, 16), args[4], out);
    if (found == Read::ok) {
        char version[80];
        write_version(out.version, version);
        std::printf("%s %s %" PRIu64 " %s %s %" PRIu64 " %" PRIu64 " %s %" PRIu64 " %" PRIu64 " %s\n", version, out.payload, out.payload_bytes,
                    hex(out.payload_sha256, 32).c_str(), out.module_name, out.module.offset, out.module.bytes, hex(out.module.sha256, 32).c_str(),
                    out.metadata.offset, out.metadata.bytes, hex(out.metadata.sha256, 32).c_str());
    }
    return int(found);
}

} // namespace

int main(int count, char** args) {
    tsuchi::set_allocator({[](size_t bytes) { return std::malloc(bytes); }, [](void* block) { std::free(block); }});
    if (count == 5) return with_the_real_check(args);
    versions();
    lists();
    manifests();
    addresses();
    if (!failures) std::printf("PASS update manifest\n");
    return failures;
}
