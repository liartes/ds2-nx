// ds2-nx (2026-12-02): Dark Souls II's occlusion queries (ds2_occlusion.cpp).
#pragma once

#include <cstdint>
#include <string>

namespace ds2::occlusion {

// ds2_occlusion_queries, read once: 0 = never answered (as before), 1 = always visible, 2 = the GPU's counts.
int Mode();

// After the game's D3DQuery_Issue (its thread): flags 2 = BEGIN, 1 = END.
void Issued(uint32_t query, uint32_t flags);

// What GetData says for an issued occlusion query (the game's threads).
enum class Answer { kPending, kIn };
Answer Read(uint32_t query, uint32_t& samples);

// The answers since the last call, by why (ds2_occlusion_census's 10 s line).
std::string Report();

// Render thread, inside a query only: a draw was recorded; 'ratio' = host samples a guest sample of its targets.
extern bool g_open;
void NoteDraw(float ratio);

// ds2_particle_low_res: the D3D surfaces of the game's smaller target for its particles. The layer of render/draw.cpp
// (BeginParticleLayerLocked) is made around the query issued while they are bound.
void SetParticleLayer(uint32_t color, uint32_t depth);

}  // namespace ds2::occlusion
