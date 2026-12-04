// ds2-nx (2026-11-18): Dark Souls II's shader containers, found by the console itself for the first start's shader
// install (docs/linux-build.md "Roadmap"). The same search as the PC's tools/extract_shaders.py and
// tools/ds2_dump_shaders.py, with the interface of operation-darkness-nx's od_conteneurs.h (whose install code uses it):
//   - the game's data: every entry of shader/*.bnd (BND4 archives, big-endian, 36-byte entries; each a zlib stream
//     holding one container, or a container stored as it is), shader/Simple/*.fxo and font/*.fxo (one container each),
//     checked as Renut checks a container at offset 0;
//   - the executable: Direct3D's own containers in default.xex's loaded image, found with Renut's check.
// Names: vs_ / ps_ and the XXH3-64 of the container's bytes (the PC's out/renut_shader_dump names: 1,484 shaders).
#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace ds2::conteneurs {

struct Conteneur {
  bool vertex = false;
  std::vector<uint8_t> donnees;  // the whole container: header, virtual part and physical part
  std::string fichier;           // where it was first seen ("default.xex" or a path relative to the game's root)
};

// By the XXH3-64 of the container.
using Liste = std::map<uint64_t, Conteneur>;

// The containers of an executable image (Renut's check at every 4-aligned 0x102A110x word); returns how many were new.
size_t Chercher(const uint8_t* donnees, size_t taille, const std::string& fichier, Liste& liste);

struct Reglages {
  int fils = 1;                     // kept for operation-darkness-nx's interface: the search runs on the caller's thread
  bool placer = false;
  bool allocateur_par_fil = false;
};

struct Bilan {
  size_t fichiers = 0;    // game files read (.bnd and .fxo)
  size_t compresses = 0;  // zlib entries inflated
  size_t echecs = 0;      // unreadable files, bad archives, entries that do not inflate
  uint64_t octets = 0;    // read from the card
  double ms_lecture = 0, ms_lzx = 0, ms_recherche = 0;  // reading, inflating ("lzx" in OD's interface), checking
  double ms_total = 0;
};

// default.xex's image (`image`, `taille_image`; null: skipped), then the game's files under `racine`.
// `progression(done, total)` after each file (total = the game files to read).
Bilan ChercherDansLeJeu(const uint8_t* image, size_t taille_image, const std::filesystem::path& racine, Liste& liste,
                        const Reglages& reglages = {}, const std::function<void(size_t, size_t)>& progression = {});

// vs_<hash> or ps_<hash> (16 lower-case hex digits).
std::string Nom(uint64_t empreinte, const Conteneur& c);

}  // namespace ds2::conteneurs
