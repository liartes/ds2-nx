// See ds2_game_files.h.
#include "ds2_game_files.h"

#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <set>
#include <system_error>

#include <rex/logging.h>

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
// Its folder, or an empty path.
fs::path CompatibilityPack(const fs::path& content_root) {
  std::error_code ec, ec2;
  for (fs::directory_iterator profile(content_root, ec), end; !ec && profile != end; profile.increment(ec)) {
    const fs::path title = profile->path() / "465307E4";
    for (fs::directory_iterator package(title / "00000002", ec2), last; !ec2 && package != last; package.increment(ec2)) {
      std::error_code e;
      if (fs::is_directory(package->path() / "Data" / "catalog", e) &&
          fs::is_regular_file(title / "Headers" / "00000002" / (package->path().filename().string() + ".header"), e))
        return package->path();
    }
  }
  return {};
}

struct Listed {
  bool package;  // in the Compatibility Pack, otherwise on disc 1
  const char* name;
  uint64_t size;
  const char* sha256;
};
constexpr Listed kList[] = {
#include "ds2_game_files_list.inc"
};

// files_checked.txt's line for a file: with its checksum, so that a list that changes has the file read again.
std::string CheckedLine(const Listed& f) { return std::string(f.sha256) + (f.package ? " pack/" : " game_root/") + f.name; }

#if defined(__SWITCH__)
// The SHA-256 of a file in hexadecimal, empty when it cannot be read to its end.
std::string Sha256(const fs::path& path, uint64_t size, std::vector<uint8_t>& buffer, const std::function<void(uint64_t)>& read_so_far) {
  const int fd = ::open(path.string().c_str(), O_RDONLY);
  if (fd < 0) return {};
  Sha256Context context;
  sha256ContextCreate(&context);
  uint64_t done = 0;
  while (done < size) {
    const auto n = ::read(fd, buffer.data(), size_t(std::min<uint64_t>(buffer.size(), size - done)));
    if (n <= 0) break;
    sha256ContextUpdate(&context, buffer.data(), size_t(n));
    done += uint64_t(n);
    read_so_far(done);
  }
  ::close(fd);
  if (done != size) return {};
  uint8_t hash[SHA256_HASH_SIZE];
  sha256ContextGetHash(&context, hash);
  std::string text;
  for (uint8_t b : hash) {
    text += "0123456789abcdef"[b >> 4];
    text += "0123456789abcdef"[b & 15];
  }
  return text;
}
#endif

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
  if (CompatibilityPack(content_root).empty())
    return {"The Compatibility Pack of disc 2 was not found.\n\nWithout it the game stops at its title screen. Copy what "
            "tools/install_dlc.py makes (a folder 0000000000000000) to\n" +
                Shown(content_root) + kHelp,
            false};  // the game says it too, in case it is somewhere else
  return {};
}

Verification::Verification(fs::path game_root, fs::path content_root, fs::path checked) : checked_(std::move(checked)) {
#if defined(__SWITCH__)
  std::set<std::string> right;
  if (std::FILE* f = std::fopen(checked_.string().c_str(), "r")) {
    char line[512];
    while (std::fgets(line, sizeof(line), f)) {
      std::string s(line);
      while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
      right.insert(std::move(s));
    }
    std::fclose(f);
  }
  std::vector<size_t> left;
  for (size_t i = 0; i < std::size(kList); ++i)
    if (!right.count(CheckedLine(kList[i]))) left.push_back(i);
  if (left.empty()) return;  // every start but the first: nothing else is looked at
  std::error_code ec;
  fs::path pack = game_root;
  pack += ".nxpack";
  const bool no_disc_files = fs::is_regular_file(pack, ec);  // the asset cache is read in their place
  const fs::path package = CompatibilityPack(content_root);  // without it: Check has said so
  for (size_t i : left) {
    if (kList[i].package ? package.empty() : no_disc_files) continue;
    todo_.push_back({i, (kList[i].package ? package : game_root) / kList[i].name});
  }
#endif
}

Problem Verification::Run(const std::function<void(uint64_t, uint64_t, const char*)>& progress) {
#if defined(__SWITCH__)
  uint64_t total = 0, before = 0;
  for (const Item& item : todo_) total += kList[item.index].size;
  std::vector<uint8_t> buffer(4u << 20);
  std::vector<std::string> wrong;
  std::FILE* checked = std::fopen(checked_.string().c_str(), "a");
  for (const Item& item : todo_) {
    const Listed& f = kList[item.index];
    progress(before, total, f.name);
    std::error_code ec;
    const auto size = fs::file_size(item.path, ec);
    const char* what = nullptr;
    if (ec) {
      what = "missing";
      REXLOG_WARN("[game files] {}: missing", Shown(item.path));
    } else if (size != f.size) {
      what = "wrong size";
      REXLOG_WARN("[game files] {}: {} bytes, {} on the disc", Shown(item.path), uint64_t(size), f.size);
    } else {
      const std::string hash = Sha256(item.path, f.size, buffer, [&](uint64_t done) { progress(before + done, total, f.name); });
      if (hash.empty()) {
        what = "cannot be read";
        REXLOG_WARN("[game files] {}: cannot be read to its end", Shown(item.path));
      } else if (hash != f.sha256) {
        what = "damaged or different";
        REXLOG_WARN("[game files] {}: SHA-256 {}, {} on the disc", Shown(item.path), hash, f.sha256);
      }
    }
    before += f.size;
    if (what) {
      wrong.push_back(std::string(f.name) + " (" + what + ")");
    } else if (checked) {
      std::fprintf(checked, "%s\n", CheckedLine(f).c_str());
      std::fflush(checked);
    }
  }
  if (checked) std::fclose(checked);
  if (wrong.empty()) return {};
  constexpr size_t kShown = 5;
  std::string text = "Some game files are not the same as on the discs:\n\n";
  for (size_t i = 0; i < std::min(wrong.size(), kShown); ++i) text += wrong[i] + "\n";
  if (wrong.size() > kShown) text += "and " + std::to_string(wrong.size() - kShown) + " more (the list is in the log)\n";
  text += "\nThe game may crash. Copy these files to the SD card again. If this message comes back, extract them again from your disc "
          "image, or check the SD card.\n\nThe game starts after this message.";
  return {text + kHelp, false};
#else
  (void)progress;
  return {};
#endif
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
