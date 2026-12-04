// ds2-nx (2026-11-18): Dark Souls II's shader containers found by the console (ds2_containers.h).

#include "ds2_containers.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <system_error>

#include <fmt/format.h>
#include <zlib.h>

#define XXH_INLINE_ALL
#include <xxhash.h>

namespace ds2::conteneurs {
namespace {

using Clock = std::chrono::steady_clock;

double MsSince(Clock::time_point& t) {
  const auto now = Clock::now();
  const double ms = std::chrono::duration<double, std::milli>(now - t).count();
  t = now;
  return ms;
}

uint32_t Be32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }
uint64_t Be64(const uint8_t* p) { return uint64_t(Be32(p)) << 32 | Be32(p + 4); }

bool IsMagic(const uint8_t* p, size_t size) {
  return size >= 4 && p[0] == 0x10 && p[1] == 0x2A && p[2] == 0x11 && (p[3] == 0x00 || p[3] == 0x01);
}

// Renut's check (tools/ds2_dump_shaders.py find_shader_headers): a container's sizes, tables and its physical part's
// (offset, size) agree. Returns the container's size (virtual + physical), 0 when the check fails.
size_t CheckedSize(const uint8_t* data, size_t size, size_t o) {
  if (o % 4 || o + 0x24 > size || !IsMagic(data + o, size - o)) return 0;
  const uint32_t virt = Be32(data + o + 4), phys = Be32(data + o + 8);
  if (!(0x24 <= virt && virt < 0x10000 && 0 < phys && phys < 0x100000 && o + virt + phys <= size)) return 0;
  const uint32_t ct = Be32(data + o + 0x10), dt = Be32(data + o + 0x14), so = Be32(data + o + 0x18);
  if (ct >= virt || dt >= virt || !(0x24 <= so && so < virt - 8)) return 0;
  const uint32_t poff = Be32(data + o + so), psize = Be32(data + o + so + 4);
  if (uint64_t(poff) + psize != phys) return 0;
  return size_t(virt) + phys;
}

bool Add(const uint8_t* data, size_t size, const std::string& file, Liste& liste) {
  const uint64_t hash = XXH3_64bits(data, size);
  if (liste.count(hash)) return false;
  Conteneur c;
  c.vertex = (data[3] & 1) != 0;
  c.donnees.assign(data, data + size);
  c.fichier = file;
  liste.emplace(hash, std::move(c));
  return true;
}

// A game file's blob (a .fxo, or a .bnd entry): a container from offset 0, as the PC dump takes it (the whole blob,
// when Renut's check passes at 0).
void AddBlob(const std::vector<uint8_t>& blob, const std::string& label, Liste& liste) {
  if (blob.size() < 0x24 || !IsMagic(blob.data(), blob.size())) return;  // not a container (one in FlverShader.bnd)
  if (!CheckedSize(blob.data(), blob.size(), 0)) return;
  Add(blob.data(), blob.size(), label, liste);
}

bool ReadFile(const std::filesystem::path& path, std::vector<uint8_t>& out) {
  FILE* f = std::fopen(path.string().c_str(), "rb");
  if (!f) return false;
  std::fseek(f, 0, SEEK_END);
  const long size = std::ftell(f);
  std::fseek(f, 0, SEEK_SET);
  out.resize(size > 0 ? size_t(size) : 0);
  const bool ok = size >= 0 && std::fread(out.data(), 1, out.size(), f) == out.size();
  std::fclose(f);
  return ok;
}

// The files the search reads, in the PC dump's order: shader/*.bnd, shader/Simple/*.fxo, font/*.fxo, each sorted.
std::vector<std::filesystem::path> GameFiles(const std::filesystem::path& root) {
  std::vector<std::filesystem::path> out;
  const auto add = [&](const std::filesystem::path& dir, const char* ext) {
    std::error_code ec;
    std::vector<std::filesystem::path> found;
    for (const auto& e : std::filesystem::directory_iterator(root / dir, ec)) {
      if (!e.is_regular_file(ec)) continue;
      std::string x = e.path().extension().string();
      std::transform(x.begin(), x.end(), x.begin(), [](unsigned char ch) { return char(std::tolower(ch)); });
      if (x == ext) found.push_back(e.path());
    }
    std::sort(found.begin(), found.end());
    out.insert(out.end(), found.begin(), found.end());
  };
  add("shader", ".bnd");
  add(std::filesystem::path("shader") / "Simple", ".fxo");
  add("font", ".fxo");
  return out;
}

}  // namespace

size_t Chercher(const uint8_t* donnees, size_t taille, const std::string& fichier, Liste& liste) {
  size_t added = 0;
  for (size_t o = 0; o + 0x24 <= taille; o += 4) {
    if (donnees[o] != 0x10 || donnees[o + 1] != 0x2A) continue;
    if (const size_t n = CheckedSize(donnees, taille, o)) added += Add(donnees + o, n, fichier, liste);
  }
  return added;
}

Bilan ChercherDansLeJeu(const uint8_t* image, size_t taille_image, const std::filesystem::path& racine, Liste& liste,
                        const Reglages&, const std::function<void(size_t, size_t)>& progression) {
  Bilan b;
  const auto start = Clock::now();
  auto t = start;
  const std::vector<std::filesystem::path> files = GameFiles(racine);
  std::vector<uint8_t> data, blob;
  for (size_t k = 0; k < files.size(); ++k) {
    const std::filesystem::path& path = files[k];
    const std::string rel = std::filesystem::relative(path, racine).generic_string();
    MsSince(t);
    const bool read = ReadFile(path, data);
    b.ms_lecture += MsSince(t);
    ++b.fichiers;
    if (!read) {
      ++b.echecs;
    } else {
      b.octets += data.size();
      if (path.extension() == ".bnd" || path.extension() == ".BND") {
        // BND4: "BND4", the entry count at 0x0C, the header size at 0x10 and the entry size (36) at 0x20 (64-bit).
        if (data.size() < 0x40 || std::memcmp(data.data(), "BND4", 4) != 0 || Be64(data.data() + 0x20) != 36) {
          ++b.echecs;
        } else {
          const uint32_t count = Be32(data.data() + 0x0C);
          const uint64_t header = Be64(data.data() + 0x10);
          for (uint32_t i = 0; i < count; ++i) {
            const uint64_t e = header + uint64_t(i) * 36;
            if (e + 36 > data.size()) {
              ++b.echecs;
              break;
            }
            const uint8_t* p = data.data() + e;
            const uint64_t packed = Be64(p + 8), size = Be64(p + 16);
            const uint32_t offset = Be32(p + 24);
            if (uint64_t(offset) + packed > data.size() || size > (64u << 20)) {
              ++b.echecs;
              continue;
            }
            const uint8_t* raw = data.data() + offset;
            const std::string label = fmt::format("{}#{}", rel, i);
            if (IsMagic(raw, size_t(packed))) {  // stored as it is
              blob.assign(raw, raw + packed);
            } else {
              blob.resize(size_t(size));
              uLongf out = uLongf(size);
              const int z = uncompress(blob.data(), &out, raw, uLong(packed));
              ++b.compresses;
              if (z != Z_OK || out != size) {
                ++b.echecs;
                continue;
              }
            }
            b.ms_lzx += MsSince(t);
            AddBlob(blob, label, liste);
            b.ms_recherche += MsSince(t);
          }
        }
      } else {
        AddBlob(data, rel, liste);
        b.ms_recherche += MsSince(t);
      }
    }
    if (progression) progression(k + 1, files.size());
  }
  if (image && taille_image) {
    MsSince(t);
    Chercher(image, taille_image, "default.xex", liste);
    b.ms_recherche += MsSince(t);
  }
  b.ms_total = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
  return b;
}

std::string Nom(uint64_t empreinte, const Conteneur& c) {
  return fmt::format("{}_{:016x}", c.vertex ? "vs" : "ps", empreinte);
}

}  // namespace ds2::conteneurs
