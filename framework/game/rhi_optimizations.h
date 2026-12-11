// NVN1 RHI optimizations: uniform buffer update deduplication and stall-free
// RenderThread structured buffer creation. Independent of frame-rate pacing so
// stock 30 FPS runs benefit alongside higher frame rates.
#pragma once

struct TSUCHI_Mod;

namespace tsuchi {

void rhi_optimizations_enable(bool enabled);
void rhi_optimizations_start(TSUCHI_Mod* owner);

} // namespace tsuchi
