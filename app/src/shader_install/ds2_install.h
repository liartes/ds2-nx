// ds2-nx (2026-11-18): operation-darkness-nx's src/od_installation.h (comments in French).
//
// opdarkness - installation des shaders du jeu par la console, sans PC (docs/DEKO3D.md, « Prochaine session :
// installation sur la console sans PC », points 1 à 3) : conteneurs des fichiers du jeu (ds2_containers.h), traduits
// jusqu'au GLSL pour uam (ds2_shader_chain.h), puis deux fichiers à côté du .nro que reNut lit au lieu de ce qui est
// compilé dans l'exécutable :
//   renut_fiches.bin  la table des shaders (masques, entrées de sommets, littéraux : render/shader_library.h) ;
//   deko3d_glsl.bin   le paquet GLSL (format BDKG de banjo_renut_deko3d.cpp, trames zstd sans dictionnaire).
// Le DKSH (uam) reste fait au fil du jeu, par variante, comme avec le paquet intégré (cache deko3d_shaders.bin).
// Sans les retouches du paquet du PC (flou, ombres, early alpha, passes de banjo-nx : point 4, à venir).
#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>

namespace rex::ui {
class ImGuiDrawer;
}

namespace ds2::installation {

// Après le chargement de default.xex (OnPostLoadXexImage), avant le démarrage du jeu : l'installation si
// --ds2_install vaut « toujours » ou « si_absent » (un des deux fichiers manque ; essai : sans écran) ; avec ds2_install_verify, chaque fiche est comparée
// à la table compilée dans l'exécutable (journal « [installation] écart »). Le travail se fait sur un fil à lui ; le fil
// appelant (celui de l'interface) dessine pendant ce temps l'écran d'installation, une fenêtre de `imgui` présentée par
// `presenter` (renut::gpu::PresentOverlayNow) toutes les 33 ms ; sans eux, rien n'est affiché.
void AuChargement(const uint8_t* image, size_t taille_image, const std::filesystem::path& racine_jeu,
                  rex::ui::ImGuiDrawer* imgui = nullptr, const std::function<void()>& presenter = {});

// ds2-nx (2026-11-20, the user's wish: the variants met in earlier sessions compiled at start, a longer start for a
// smoother game): after AuChargement, every pipeline of pipeline_list.bin built with its shader variants compiled now
// (renut::gpu::PrecompileListedPipelines), the CPU boosted, the same screen. Variants already in deko3d_shaders.bin
// are only loaded (a few seconds for the whole list); the new ones (a new build, a lost cache) take ~50-80 ms each.
// --ds2_precompile_variants (on).
void PrecompilerVariantes(rex::ui::ImGuiDrawer* imgui = nullptr, const std::function<void()>& presenter = {});

// ds2-nx (2026-12-04): 'work' on a thread of its own behind the same screen, with the title and the line under it given. 'work' says where
// it is through the function it gets: per mille, and the step's text. The player's game files checked at the first start (ds2_app.h).
void BehindTheScreen(const char* title, const char* detail, const std::function<void(const std::function<void(int, const char*)>&)>& work,
                     rex::ui::ImGuiDrawer* imgui, const std::function<void()>& presenter);

}  // namespace ds2::installation
