// See ds2_game_files.h.
#include "ds2_game_files.h"

#include <cstdint>
#include <cstdio>
#include <system_error>

#if defined(__SWITCH__)
#include <switch.h>
#endif

namespace ds2::game_files {
namespace {
namespace fs = std::filesystem;

// Scholar of the First Sin's Default.xex, the one the code was recompiled from: another has its code elsewhere.
constexpr uint32_t kTitle = 0x465307E4, kEntry = 0x829C3DE0, kVersion = 0x00000016;  // 0.0.0.22 (the game of 2014: 0.0.0.8)
constexpr const char* kHelp = "\n\nHow to install the game files:\ngithub.com/liartes/ds2-nx";

std::string Shown(const fs::path& path) {
  std::string s = path.string();
  return s.rfind("sdmc:", 0) == 0 || s.empty() || s[0] != '/' ? s : "sdmc:" + s;
}

uint32_t Be32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }

// The XEX2 header's entry point (key 10100) and execution info (key 40006: media, version, base version, title).
bool IsTheGame(const fs::path& xex) {
  std::FILE* f = std::fopen(xex.string().c_str(), "rb");
  if (!f) return false;
  uint8_t head[0x18] = {}, pair[8], info[16] = {};
  uint32_t entry = 0, info_at = 0;
  bool ok = std::fread(head, 1, sizeof(head), f) == sizeof(head) && Be32(head) == 0x58455832;  // "XEX2"
  for (uint32_t i = 0, n = ok ? Be32(head + 0x14) : 0; ok && i < n && i < 256; ++i) {
    ok = std::fread(pair, 1, sizeof(pair), f) == sizeof(pair);
    if (Be32(pair) == 0x00010100) entry = Be32(pair + 4);
    if (Be32(pair) == 0x00040006) info_at = Be32(pair + 4);
  }
  ok = ok && info_at && std::fseek(f, long(info_at), SEEK_SET) == 0 && std::fread(info, 1, sizeof(info), f) == sizeof(info);
  std::fclose(f);
  return ok && entry == kEntry && Be32(info + 4) == kVersion && Be32(info + 12) == kTitle;
}

// A marketplace package of the game with its header file, for any profile (tools/install_dlc.py puts it under 0000000000000000).
bool HasCompatibilityPack(const fs::path& content_root) {
  std::error_code ec, ec2;
  for (fs::directory_iterator profile(content_root, ec), end; !ec && profile != end; profile.increment(ec)) {
    const fs::path title = profile->path() / "465307E4";
    for (fs::directory_iterator package(title / "00000002", ec2), last; !ec2 && package != last; package.increment(ec2)) {
      std::error_code e;
      if (fs::is_directory(package->path() / "Data" / "catalog", e) &&
          fs::is_regular_file(title / "Headers" / "00000002" / (package->path().filename().string() + ".header"), e))
        return true;
    }
  }
  return false;
}

}  // namespace

Problem Check(const fs::path& game_root, const fs::path& content_root) {
  std::error_code ec;
  fs::path pack = game_root;
  pack += ".nxpack";
  if (!fs::is_regular_file(pack, ec)) {
    if (!fs::is_regular_file(game_root / "Default.xex", ec)) {
      std::string text = "The game files are missing.\n\nCopy the files of disc 1 of Dark Souls II: Scholar of the First Sin (Xbox 360) to\n" +
                         Shown(game_root) + "\nso that Default.xex is directly in that folder.";
      if (fs::is_regular_file(game_root / "game_root" / "Default.xex", ec))
        text = "The game files are one folder too deep.\n\nMove what is in\n" + Shown(game_root / "game_root") + "\nto\n" + Shown(game_root);
      return {text + kHelp, true};
    }
    if (!IsTheGame(game_root / "Default.xex"))
      return {"These are not the files of the right game.\n\nThis port only runs Dark Souls II: Scholar of the First Sin for Xbox 360 (2015). "
              "The Dark Souls II of 2014 and the other platforms' versions do not work.\n\nLooked at:\n" +
                  Shown(game_root / "Default.xex") + kHelp,
              true};
    for (const char* name : {"GameData1.bdt", "GameData1.bhd", "GameData2.bdt", "GameData2.bhd", "regulation.bnd.dcx"}) {
      const auto size = fs::file_size(game_root / name, ec);
      if (ec || size == 0)
        return {std::string("A game file is missing or empty: ") + name + "\n\nCopy all the files of disc 1 again to\n" + Shown(game_root) + kHelp, true};
    }
  }
  if (!HasCompatibilityPack(content_root))
    return {"The Compatibility Pack of disc 2 was not found.\n\nWithout it the game stops at its title screen. Copy what "
            "tools/install_dlc.py makes (a folder 0000000000000000) to\n" +
                Shown(content_root) + kHelp,
            false};  // the game says it too, in case it is somewhere else
  return {};
}

void Show(const Problem& problem) {
  if (problem.message.empty()) return;
  std::fprintf(stderr, "[game files] %s\n", problem.message.c_str());
  std::fflush(stderr);
#if defined(__SWITCH__)
  ErrorApplicationConfig config;
  if (R_SUCCEEDED(errorApplicationCreate(&config, problem.message.c_str(), nullptr))) errorApplicationShow(&config);
#endif
}

}  // namespace ds2::game_files
