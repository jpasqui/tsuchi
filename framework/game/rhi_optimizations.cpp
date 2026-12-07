// NVN1 RHI optimizations:
// - Deduplicates unchanged MultiFrame uniform buffer updates without triggering
//   write faults or redundant GPU command copies (handling uninitialized
//   BoxTransform padding in FReflectionCaptureShaderData).
// - Forwards CreateStructuredBuffer_RenderThread directly to the thread-safe
//   RHICreateStructuredBuffer implementation, avoiding FScopedRHIThreadStaller.
#include "rhi_optimizations.h"

#include <stdint.h>
#include <string.h>

#include "game.h"
#include "hooks.h"

namespace tsuchi {
namespace {

namespace t = game::table;

struct RhiObjRef {
    void* ptr;
    RhiObjRef() : ptr(nullptr) {}
    ~RhiObjRef() {}
};

using UpdateUbFn = void (*)(void*, void*, const void*);
using CreateSbRtFn = RhiObjRef (*)(void* rhi, void* cmdlist, uint32_t stride, uint32_t size, uint32_t usage, uint32_t state, void* create_info);
using CreateSbFn = RhiObjRef (*)(void* rhi, uint32_t stride, uint32_t size, uint32_t usage, uint32_t state, void* create_info);

UpdateUbFn next_update_ub = nullptr;
CreateSbRtFn next_create_sb_rt = nullptr;
CreateSbFn real_create_sb = nullptr;

// FReflectionCaptureShaderData (0xAA80 bytes = 341 captures) leaves unused
// FMatrix BoxTransform[N..340] (+0x3FF0..+0x9530) as uninitialized stack bytes.
// Compare all initialized arrays plus active BoxTransforms.
bool reflection_capture_ub_equal(const uint8_t* old_b, const uint8_t* new_b, uint32_t cb_size) {
    if (memcmp(old_b, new_b, 0x3FF0) != 0) return false;
    if (memcmp(old_b + 0x9530, new_b + 0x9530, cb_size - 0x9530) != 0) return false;
    static constexpr uint32_t kDefaultVec4[4] = {0u, 0u, 0u, 0x3F800000u};
    for (uint32_t i = 0; i < 341u; ++i) {
        if (memcmp(new_b + i * 16u, kDefaultVec4, 16) != 0 ||
            memcmp(new_b + 0x1550u + i * 16u, kDefaultVec4, 16) != 0) {
            if (memcmp(old_b + 0x3FF0u + i * 64u, new_b + 0x3FF0u + i * 64u, 64) != 0) return false;
        }
    }
    return true;
}

bool ub_resources_match(uint64_t u, uint64_t layout, const void* contents, uint32_t res_num) {
    if (res_num == 0) return true;
    namespace ub = t::nvn_uniform_buffer;
    namespace ly = t::rhi_uniform_buffer_layout;
    namespace rh = t::rhi_resource_holder;
    const uint64_t cur_buf = __atomic_load_n(reinterpret_cast<const uint64_t*>(u + ub::current_buffer), __ATOMIC_ACQUIRE);
    const uint64_t pending_buf = *reinterpret_cast<const uint64_t*>(u + ub::pending_buffer);
    if (cur_buf != pending_buf) return false;
    if (*reinterpret_cast<const uint32_t*>(u + ub::resource_count) != res_num) return false;
    const uint64_t* table = *reinterpret_cast<const uint64_t* const*>(u + ub::resource_table);
    if (!table) return false;
    const int64_t raw_ptr = *reinterpret_cast<const int64_t*>(layout + ly::resources);
    const uint8_t* res_arr = (raw_ptr & 1)
        ? reinterpret_cast<const uint8_t*>(layout + ly::resources + (raw_ptr >> 1))
        : reinterpret_cast<const uint8_t*>(raw_ptr);
    if (!res_arr) return false;
    const uint8_t* src = reinterpret_cast<const uint8_t*>(contents);
    for (uint32_t i = 0; i < res_num; ++i) {
        const uint8_t mtype = res_arr[i * 4 + 2];
        uint64_t expected = 0;
        const uint32_t shifted = uint32_t(mtype) - 10u;
        if (!(shifted < 12u && ((0xC91u >> shifted) & 1u))) {
            uint16_t moff = 0;
            memcpy(&moff, res_arr + i * 4, 2);
            uint64_t val = 0;
            memcpy(&val, src + moff, 8);
            if (mtype <= 16u && ((0x1BA00u >> mtype) & 1u)) {
                expected = val ? *reinterpret_cast<const uint64_t*>(val + rh::resource) : 0;
            } else {
                expected = val;
            }
        }
        if (table[i] != expected) return false;
    }
    return true;
}

void rhi_update_uniform_buffer(void* rhi, void* ub_ptr, const void* contents) {
    if (ub_ptr && contents) {
        namespace ub = t::nvn_uniform_buffer;
        namespace ly = t::rhi_uniform_buffer_layout;
        namespace nb = t::nvn_buffer;
        const uint64_t u = reinterpret_cast<uint64_t>(ub_ptr);
        if (*reinterpret_cast<const uint32_t*>(u + ub::usage) == 2) {
            const uint64_t layout = *reinterpret_cast<const uint64_t*>(u + ub::layout);
            if (layout) {
                const uint32_t res_num = *reinterpret_cast<const uint32_t*>(layout + ly::resource_count);
                const uint32_t cb_size = *reinterpret_cast<const uint32_t*>(layout + ly::constant_buffer_size);
                const uint64_t pending_buf = *reinterpret_cast<const uint64_t*>(u + ub::pending_buffer);
                const uint32_t pending_off = *reinterpret_cast<const uint32_t*>(u + ub::pending_offset);
                if (cb_size >= 4 && cb_size <= 65536 && pending_buf) {
                    const uint8_t* mapped = *reinterpret_cast<const uint8_t* const*>(pending_buf + nb::mapped_memory);
                    if (mapped && ub_resources_match(u, layout, contents, res_num)) {
                        const uint8_t* old_b = mapped + pending_off;
                        const uint8_t* new_b = reinterpret_cast<const uint8_t*>(contents);
                        const bool eq = (cb_size >= 0xAA80u && cb_size <= 0xAB00u)
                            ? reflection_capture_ub_equal(old_b, new_b, cb_size)
                            : (memcmp(old_b, new_b, cb_size) == 0);
                        if (eq) return;
                    }
                }
            }
        }
    }
    next_update_ub(rhi, ub_ptr, contents);
}

RhiObjRef rhi_create_sb_rt(void* rhi, void* /*cmdlist*/, uint32_t stride, uint32_t size, uint32_t usage, uint32_t state, void* create_info) {
    return real_create_sb(rhi, stride, size, usage, state, create_info);
}

bool ub_offsets_present() {
    namespace ub = t::nvn_uniform_buffer;
    namespace ly = t::rhi_uniform_buffer_layout;
    namespace nb = t::nvn_buffer;
    namespace rh = t::rhi_resource_holder;
    return t::present(ub::layout) && t::present(ub::resource_table) && t::present(ub::resource_count) &&
           t::present(ub::current_buffer) && t::present(ub::pending_buffer) && t::present(ub::pending_offset) &&
           t::present(ub::usage) && t::present(ly::constant_buffer_size) && t::present(ly::resources) &&
           t::present(ly::resource_count) && t::present(nb::mapped_memory) && t::present(rh::resource);
}

} // namespace

void rhi_optimizations_start(TSUCHI_Mod* owner) {
    const uint64_t main = game::main_base();
    if (!owner || !main) return;
    uint64_t id = 0;
    if (!next_update_ub && t::present(t::slot::rhi_update_uniform_buffer.table) && ub_offsets_present()) {
        next_update_ub = reinterpret_cast<UpdateUbFn>(main + t::slot::rhi_update_uniform_buffer.stock);
        if (hook_slot(owner, t::slot::rhi_update_uniform_buffer, &rhi_update_uniform_buffer, &next_update_ub,
                      kHookNeedsStock | kHookFast, &id) != TSUCHI_OK) {
            next_update_ub = nullptr;
        }
    }
    if (!next_create_sb_rt && t::present(t::slot::rhi_create_structured_buffer.table) &&
        t::present(t::slot::rhi_create_structured_buffer_rt.table)) {
        const t::Slot& direct = t::slot::rhi_create_structured_buffer;
        const t::Slot& rt = t::slot::rhi_create_structured_buffer_rt;
        if (game::read_or<uint64_t>(main + direct.table + direct.offset) == main + direct.stock) {
            real_create_sb = reinterpret_cast<CreateSbFn>(main + direct.stock);
            void* orig = nullptr;
            if (hook_wrap(owner, main + rt.table + rt.offset, main + rt.stock, reinterpret_cast<void*>(&rhi_create_sb_rt),
                          kHookNeedsStock | kHookFast, &id, &orig) == TSUCHI_OK) {
                next_create_sb_rt = reinterpret_cast<CreateSbRtFn>(orig);
            }
        }
    }
}

} // namespace tsuchi
