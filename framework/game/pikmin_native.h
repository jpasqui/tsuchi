// Native reflected containers shared by added Pikmin admission and presentation.
#pragma once
#include <stdint.h>
#include "reflect.h"
#include "tsuchi/core.h"
namespace tsuchi {
TSUCHI_Result native_map_put(uint64_t object, const char* path, const void* key, uint32_t key_bytes,
                            const void* value, uint32_t value_bytes);
TSUCHI_Result native_map_get(uint64_t object, const char* path, const void* key, uint32_t key_bytes,
                            void* value, uint32_t value_bytes);
// The same for a map field already found, such as one inside a struct of another map.
TSUCHI_Result native_map_put_at(const game::Place& at, const void* key, uint32_t key_bytes,
                               const void* value, uint32_t value_bytes);
// Where the map keeps the value stored under `key`. TSUCHI_NOT_FOUND when nothing is.
TSUCHI_Result native_map_value(const game::Place& at, const void* key, uint32_t key_bytes, uint32_t value_bytes,
                              uint64_t& value);
TSUCHI_Result native_pikmin_enum(uint64_t object);
}
