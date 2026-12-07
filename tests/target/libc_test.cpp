// Host tests for framework/target/libc.cpp (memcpy, memmove, memset, memcmp, strlen, strcmp).
#include <cassert>
#include <cstdint>
#include <cstring>
#include <vector>

extern "C" {
void* tsuchi_test_memcpy(void* to, const void* from, size_t bytes);
void* tsuchi_test_memmove(void* to, const void* from, size_t bytes);
void* tsuchi_test_memset(void* to, int value, size_t bytes);
int tsuchi_test_memcmp(const void* a, const void* b, size_t bytes);
size_t tsuchi_test_strlen(const char* text);
int tsuchi_test_strcmp(const char* a, const char* b);
}

namespace {

void test_memcpy() {
    uint8_t src[320], dst[320], ref[320];
    for (size_t i = 0; i < sizeof src; ++i) src[i] = uint8_t((i * 37 + 13) & 0xff);
    for (size_t align_s = 0; align_s < 16; ++align_s) {
        for (size_t align_d = 0; align_d < 16; ++align_d) {
            for (size_t len : {size_t(0), size_t(1), size_t(3), size_t(4), size_t(7), size_t(8), size_t(15), size_t(16),
                               size_t(31), size_t(32), size_t(33), size_t(63), size_t(64), size_t(95), size_t(128), size_t(257)}) {
                std::memset(dst, 0xA5, sizeof dst);
                std::memset(ref, 0xA5, sizeof ref);
                void* ret = tsuchi_test_memcpy(dst + align_d, src + align_s, len);
                assert(ret == dst + align_d);
                if (len) std::memcpy(ref + align_d, src + align_s, len);
                assert(std::memcmp(dst, ref, sizeof dst) == 0);
            }
        }
    }
}

void test_memmove() {
    uint8_t buf[320], ref[320];
    for (size_t len : {size_t(0), size_t(1), size_t(7), size_t(8), size_t(15), size_t(31), size_t(32), size_t(33), size_t(64), size_t(131)}) {
        for (int delta : {-40, -17, -8, -1, 0, 1, 7, 8, 17, 40}) {
            const size_t base = 64;
            for (size_t i = 0; i < sizeof buf; ++i) buf[i] = ref[i] = uint8_t((i * 53 + 7) & 0xff);
            void* ret = tsuchi_test_memmove(buf + base + delta, buf + base, len);
            assert(ret == buf + base + delta);
            if (len) std::memmove(ref + base + delta, ref + base, len);
            assert(std::memcmp(buf, ref, sizeof buf) == 0);
        }
    }
}

void test_memset() {
    uint8_t dst[320], ref[320];
    for (size_t align = 0; align < 16; ++align) {
        for (size_t len : {size_t(0), size_t(1), size_t(3), size_t(7), size_t(8), size_t(15), size_t(31), size_t(32), size_t(33), size_t(65), size_t(257)}) {
            std::memset(dst, 0x5A, sizeof dst);
            std::memset(ref, 0x5A, sizeof ref);
            void* ret = tsuchi_test_memset(dst + align, 0xE3, len);
            assert(ret == dst + align);
            if (len) std::memset(ref + align, 0xE3, len);
            assert(std::memcmp(dst, ref, sizeof dst) == 0);
        }
    }
}

void test_memcmp() {
    uint8_t a[320], b[320];
    for (size_t i = 0; i < sizeof a; ++i) a[i] = b[i] = uint8_t((i * 29 + 3) & 0xff);
    for (size_t len : {size_t(0), size_t(1), size_t(7), size_t(8), size_t(31), size_t(32), size_t(33), size_t(97), size_t(257)}) {
        assert(tsuchi_test_memcmp(a + 3, b + 3, len) == 0);
    }
    // Check mismatch at every byte offset across 0..99, including unsigned > 127 sign checks.
    for (size_t pos = 0; pos < 100; ++pos) {
        for (size_t align : {size_t(0), size_t(3)}) {
            std::memcpy(b, a, sizeof b);
            b[align + pos] = uint8_t(a[align + pos] ^ 0x80);
            const int expected = int(a[align + pos]) - int(b[align + pos]);
            const int got = tsuchi_test_memcmp(a + align, b + align, 128);
            assert(got == expected);
        }
    }
}

void test_strings() {
    assert(tsuchi_test_strlen("") == 0);
    assert(tsuchi_test_strlen("tsuchi") == 6);
    assert(tsuchi_test_strcmp("", "") == 0);
    assert(tsuchi_test_strcmp("abc", "abc") == 0);
    assert(tsuchi_test_strcmp("abc", "abd") < 0);
    assert(tsuchi_test_strcmp("abd", "abc") > 0);
    assert(tsuchi_test_strcmp("\x7f", "\x80") < 0);
}

} // namespace

int main() {
    test_memcpy();
    test_memmove();
    test_memset();
    test_memcmp();
    test_strings();
    return 0;
}
