// ds2-nx (2026-11-18, from operation-darkness-nx's od_shader_cache_vide.cpp): Renut's shader table without any of the
// game's shaders, for an NRO with no game data (DS2_RENUT_NO_GAME_DATA, cmake/ds2_renut_gpu.cmake): the console makes
// its own at the first start (renut_fiches.bin and deko3d_glsl.bin beside the NRO, shader_install/ds2_install.cpp).
// The same symbols as tools/renut_switch_shader_cache.py writes.
#include <cstddef>
#include <cstdint>

#include "renut_engine/gpu/shaders/shader_cache.h"

ShaderCacheEntry g_shaderCacheEntries[1] = {};
extern const size_t g_shaderCacheEntryCount = 0;
ShaderVertexInput g_shaderVertexInputs[1] = {};
ShaderLiteral g_shaderLiterals[1] = {};
extern const uint32_t g_shaderCacheLayout = kShaderCacheLayout;

extern const uint8_t g_compressedDxilCache[] = {0};
extern const size_t g_dxilCacheCompressedSize = 0;
extern const size_t g_dxilCacheDecompressedSize = 0;
extern const uint8_t g_compressedSpirvCache[] = {0};
extern const size_t g_spirvCacheCompressedSize = 0;
extern const size_t g_spirvCacheDecompressedSize = 0;
