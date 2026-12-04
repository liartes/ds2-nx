// ds2-nx (2026-11-18, from operation-darkness-nx's src/outils/od_chaine_deko3d.cpp): a PC tool that runs the console's
// deko3d shader chain (shader_install/ds2_shader_chain.cpp) on a folder of shader containers, to compare it with the
// scripts' chain (tools/ds2_deko3d_shaders.sh) and with what the console makes.
//   ds2_shader_chain <containers folder> <output> [--no-uam] [--threads N] [--thread-alloc]
// The containers are tools/ds2_dump_shaders.py's out/renut_shader_dump ({vs,ps}_<xxh3>.bin).
//   ds2_shader_chain --containers <default_image.bin> <game root> <output>
// The console's container search (ds2_containers.cpp): <output>/{vs,ps}_<xxh3>.bin and sources.csv, to compare with
// out/renut_shader_dump.

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <fstream>
#include <iterator>

#include "ds2_containers.h"
#include "ds2_shader_chain.h"

namespace {

int Containers(const char* image, const char* root, const char* output) {
  namespace dc = ds2::conteneurs;
  std::ifstream f(image, std::ios::binary);
  const std::vector<uint8_t> img((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
  dc::Liste liste;
  const dc::Bilan b = dc::ChercherDansLeJeu(img.data(), img.size(), root, liste);
  std::filesystem::create_directories(output);
  std::ofstream csv(std::filesystem::path(output) / "sources.csv");
  csv << "shader,file\n";
  size_t vs = 0;
  for (const auto& [hash, c] : liste) {
    const std::string name = dc::Nom(hash, c);
    csv << name << ',' << c.fichier << '\n';
    std::ofstream(std::filesystem::path(output) / (name + ".bin"), std::ios::binary)
        .write(reinterpret_cast<const char*>(c.donnees.data()), std::streamsize(c.donnees.size()));
    vs += c.vertex;
  }
  std::printf("%zu game files read (%zu entries inflated, %zu failures, %.1f MB); %zu shaders (%zu vs); reading %.0f ms, "
              "inflating %.0f ms, checking %.0f ms, total %.0f ms\n",
              b.fichiers, b.compresses, b.echecs, b.octets / 1e6, liste.size(), vs, b.ms_lecture, b.ms_lzx,
              b.ms_recherche, b.ms_total);
  return b.echecs ? 2 : 0;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc >= 5 && std::strcmp(argv[1], "--containers") == 0) return Containers(argv[2], argv[3], argv[4]);
  if (argc < 3) {
    std::fprintf(stderr, "usage: %s <containers folder> <output> [--no-uam] [--threads N] [--thread-alloc]\n", argv[0]);
    return 1;
  }
  ds2::chaine_deko3d::Reglages reglages;
  for (int i = 3; i < argc; ++i) {
    if (std::strcmp(argv[i], "--no-uam") == 0) reglages.uam = false;
    if (std::strcmp(argv[i], "--threads") == 0 && i + 1 < argc) reglages.fils = std::atoi(argv[++i]);
    if (std::strcmp(argv[i], "--thread-alloc") == 0) reglages.allocateur_par_fil = true;
  }
  return ds2::chaine_deko3d::Essai(argv[1], argv[2], reglages) > 0 ? 0 : 2;
}
