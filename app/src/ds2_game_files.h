// ds2-nx (2026-12-04): the player's game files looked at before anything starts, and what is wrong said on the screen (the
// Switch's own error window) instead of a game that closes at once.
#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace ds2::game_files {

struct Problem {
  std::string message;  // empty: nothing wrong
  bool fatal = false;   // the game cannot start
};

// 'game_root': the folder with disc 1's files, or where it is expected; 'content_root': the one with the saves and disc 2's
// Compatibility Pack.
Problem Check(const std::filesystem::path& game_root, const std::filesystem::path& content_root);

// The first start: every file compared with the discs' own (size and SHA-256, ds2_game_files_list.inc), which the checks above do not see:
// a bad copy, a failing card, a damaged image. 'checked' (files_checked.txt, next to the NRO) has a line for each file found right, so
// that it is read once, and a start cut short goes on from there; the wrong ones are read again at each start, until they are right.
class Verification {
 public:
  Verification(std::filesystem::path game_root, std::filesystem::path content_root, std::filesystem::path checked);
  bool Needed() const { return !todo_.empty(); }
  // Slow (6.5 GB): on a thread of its own. 'progress': the bytes read, of how many, and the file.
  Problem Run(const std::function<void(uint64_t, uint64_t, const char*)>& progress);

 private:
  struct Item {
    size_t index;  // in the list
    std::filesystem::path path;
  };
  std::filesystem::path checked_;
  std::vector<Item> todo_;
};

// Shows it and waits for the player (nothing on the PC but the log's lines).
void Show(const Problem& problem);

}  // namespace ds2::game_files
