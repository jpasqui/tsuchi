// The C library routines declared in include/string.h. Marked no_builtin so
// clang never lowers the word/byte loops back into recursive calls to themselves.
#include <stdint.h>
#include <string.h>

#if defined(__clang__)
#define TSUCHI_NO_BUILTIN __attribute__((no_builtin("memcpy", "memmove", "memset", "memcmp")))
#else
#define TSUCHI_NO_BUILTIN
#endif

namespace {

// Unaligned load/store helpers that compile to single AArch64 ldr/str instructions
// without violating strict aliasing.
struct __attribute__((packed, may_alias)) U64 { uint64_t v; };
struct __attribute__((packed, may_alias)) U32 { uint32_t v; };

inline uint64_t load64(const unsigned char* p) { return reinterpret_cast<const U64*>(p)->v; }
inline void store64(unsigned char* p, uint64_t v) { reinterpret_cast<U64*>(p)->v = v; }
inline uint32_t load32(const unsigned char* p) { return reinterpret_cast<const U32*>(p)->v; }
inline void store32(unsigned char* p, uint32_t v) { reinterpret_cast<U32*>(p)->v = v; }

} // namespace

extern "C" {

TSUCHI_NO_BUILTIN void* memcpy(void* to, const void* from, size_t bytes) {
    auto* out = static_cast<unsigned char*>(to);
    auto* in = static_cast<const unsigned char*>(from);
    while (bytes >= 32) {
        const uint64_t a = load64(in);
        const uint64_t b = load64(in + 8);
        const uint64_t c = load64(in + 16);
        const uint64_t d = load64(in + 24);
        store64(out, a);
        store64(out + 8, b);
        store64(out + 16, c);
        store64(out + 24, d);
        in += 32;
        out += 32;
        bytes -= 32;
    }
    while (bytes >= 8) {
        store64(out, load64(in));
        in += 8;
        out += 8;
        bytes -= 8;
    }
    if (bytes >= 4) {
        store32(out, load32(in));
        in += 4;
        out += 4;
        bytes -= 4;
    }
    while (bytes--) *out++ = *in++;
    return to;
}

TSUCHI_NO_BUILTIN void* memmove(void* to, const void* from, size_t bytes) {
    auto* out = static_cast<unsigned char*>(to);
    auto* in = static_cast<const unsigned char*>(from);
    if (out == in || !bytes) return to;
    if (out < in || out >= in + bytes) {
        while (bytes >= 32) {
            const uint64_t a = load64(in);
            const uint64_t b = load64(in + 8);
            const uint64_t c = load64(in + 16);
            const uint64_t d = load64(in + 24);
            store64(out, a);
            store64(out + 8, b);
            store64(out + 16, c);
            store64(out + 24, d);
            in += 32;
            out += 32;
            bytes -= 32;
        }
        while (bytes >= 8) {
            store64(out, load64(in));
            in += 8;
            out += 8;
            bytes -= 8;
        }
        while (bytes--) *out++ = *in++;
    } else {
        out += bytes;
        in += bytes;
        while (bytes >= 8) {
            out -= 8;
            in -= 8;
            store64(out, load64(in));
            bytes -= 8;
        }
        while (bytes--) *--out = *--in;
    }
    return to;
}

TSUCHI_NO_BUILTIN void* memset(void* to, int value, size_t bytes) {
    auto* out = static_cast<unsigned char*>(to);
    const unsigned char b = static_cast<unsigned char>(value);
    const uint64_t w = uint64_t(b) * 0x0101010101010101ull;
    while (bytes >= 32) {
        store64(out, w);
        store64(out + 8, w);
        store64(out + 16, w);
        store64(out + 24, w);
        out += 32;
        bytes -= 32;
    }
    while (bytes >= 8) {
        store64(out, w);
        out += 8;
        bytes -= 8;
    }
    while (bytes--) *out++ = b;
    return to;
}

TSUCHI_NO_BUILTIN int memcmp(const void* a, const void* b, size_t bytes) {
    auto* x = static_cast<const unsigned char*>(a);
    auto* y = static_cast<const unsigned char*>(b);
    while (bytes >= 32) {
        if ((load64(x) ^ load64(y)) | (load64(x + 8) ^ load64(y + 8)) |
            (load64(x + 16) ^ load64(y + 16)) | (load64(x + 24) ^ load64(y + 24)))
            break;
        x += 32;
        y += 32;
        bytes -= 32;
    }
    while (bytes >= 8) {
        if (load64(x) != load64(y)) break;
        x += 8;
        y += 8;
        bytes -= 8;
    }
    while (bytes--) {
        const int difference = int(*x++) - int(*y++);
        if (difference) return difference;
    }
    return 0;
}

size_t strlen(const char* text) {
    auto* at = static_cast<const volatile char*>(text);
    size_t length = 0;
    while (at[length]) ++length;
    return length;
}

int strcmp(const char* a, const char* b) {
    auto* x = static_cast<const volatile unsigned char*>(static_cast<const void*>(a));
    auto* y = static_cast<const volatile unsigned char*>(static_cast<const void*>(b));
    size_t i = 0;
    while (x[i] && x[i] == y[i]) ++i;
    return int(x[i]) - int(y[i]);
}

} // extern "C"
