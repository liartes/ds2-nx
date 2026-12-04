// ds2-nx (2026-12-02): pixel shaders whose options are switched by constants that do nothing (ds2_const_fold.cpp).
#pragma once

#include <cstdint>
#include <cstring>
#include <string>

namespace ds2::const_fold {

struct Reg {
  uint16_t index;
  float value[4];
  uint8_t known = 15;  // the components compared and folded (bit 0 = x)
};
// A part of a variant's GLSL (from a text to the next place of another, not included) written again.
struct Patch {
  const char *from, *to, *text;
  // 2026-12-04: the same place in the text the console's own translation makes (shader_install, an NRO without game data: glslang, not
  // DXC, so other names), and the names of 'text' that are others there: "_565=_1908 _30=_2003.yx".
  const char *console_from, *console_to, *console_names;
};

struct Entry {
  uint64_t ps_hash;
  const Reg* regs;
  uint32_t count;
  // Optional: a register whose x, y and z must be within 0..1, and the parts of the GLSL written again.
  uint32_t unit_rgb = 0;
  const Patch* patches = nullptr;
  uint32_t patch_count = 0;
  // Optional: the 2D texture word 0 must be a 7e3 code read with exp_adjust 3, the words of 'plain' without any adjustment.
  bool hdr = false;
  uint32_t plain = 0;
};

bool On();
// A pixel shader's first entry (from 1; 0: none, or ds2_const_fold off), the entries, how many there are.
uint32_t First(uint64_t ps_hash);
const Entry& At(uint32_t entry);
uint32_t Size();
void Count(uint32_t entry, bool matched);
// An entry's register as the guest's bytes are compared, and an entry's first one.
struct Packed {
  uint64_t want[2], mask[2];  // big-endian words
};
const Packed* PackedOf(uint32_t entry);
// The groups of four registers (bit 63 - group) that a shader's entries read, from its first entry; 0: the texture words count too.
uint64_t GroupsOf(uint32_t first);
// The registers of the entry as literals in a variant's GLSL (plume, SetDeko3DSourceFold).
void Apply(uint32_t entry, std::string& glsl);

// ds2_const_fold = 4: each answer kept from the draw before against the one made again.
bool Verifying();
void Verified(uint64_t ps_hash, uint32_t quick, uint32_t full);

// The entry whose values the draw's constants are (0: none). 'reg' gives a register's 16 guest bytes; 'words' are
// the draw's 2D texture words (the shared constants' first 32). 'written' gathers the groups whose bytes changed since the
// last call: the same shader with none of its groups among them has the same answer (measured without: the render thread
// +0.6 ms for 600 draws, the castle, the guest's copy of the registers read for each draw).
template <typename Register>
uint32_t Match(uint64_t ps_hash, const uint32_t* words, uint64_t& written, const Register& reg) {
  static uint64_t last_hash = 0, last_groups = 0;  // render thread
  static uint32_t last_first = 0, last_entry = 0;
  if (ps_hash == last_hash) {
    if (last_first == 0) return 0;
    if (last_groups && (written & last_groups) == 0 && Verifying()) [[unlikely]] {
      written = ~uint64_t(0);
      const uint32_t quick = last_entry, full = Match(ps_hash, words, written, reg);
      Verified(ps_hash, quick, full);
      return full;
    }
    if (last_groups && (written & last_groups) == 0) {
      Count(last_entry ? last_entry : last_first, last_entry != 0);
      return last_entry;
    }
  } else {
    last_hash = ps_hash;
    last_first = First(ps_hash);
    if (last_first == 0) return 0;
    last_groups = GroupsOf(last_first);
  }
  written = 0;
  uint32_t entry = last_first;
  for (; entry <= Size() && At(entry).ps_hash == ps_hash; ++entry) {
    const Entry& e = At(entry);
    bool same = !e.hdr || (words[0] >> 20) == 0x203u;
    for (uint32_t i = 0; same && e.plain >> i; ++i) same = !((e.plain >> i) & 1) || (words[i] >> 20) == 0;
    const Packed* packed = PackedOf(entry);
    for (uint32_t i = 0; same && i < e.count; ++i) {
      uint64_t have[2];
      std::memcpy(have, reg(e.regs[i].index), 16);
      same = (((have[0] ^ packed[i].want[0]) & packed[i].mask[0]) | ((have[1] ^ packed[i].want[1]) & packed[i].mask[1])) == 0;
    }
    if (same && e.unit_rgb) {
      uint32_t bits[4];
      std::memcpy(bits, reg(e.unit_rgb), 16);
      for (int k = 0; k < 3; ++k) same &= __builtin_bswap32(bits[k]) <= 0x3F800000u;  // +0 to 1
    }
    if (same) {
      last_entry = entry;
      Count(entry, true);
      return entry;
    }
  }
  last_entry = 0;
  Count(last_first, false);
  return 0;
}

}  // namespace ds2::const_fold
