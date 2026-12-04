// ds2-nx (2026-12-04): the player's game files looked at before anything starts, and what is wrong said on the screen (the
// Switch's own error window) instead of a game that closes at once.
#pragma once

#include <filesystem>
#include <string>

namespace ds2::game_files {

struct Problem {
  std::string message;  // empty: nothing wrong
  bool fatal = false;   // the game cannot start
};

// 'game_root': the folder with disc 1's files, or where it is expected; 'content_root': the one with the saves and disc 2's
// Compatibility Pack.
Problem Check(const std::filesystem::path& game_root, const std::filesystem::path& content_root);

// Shows it and waits for the player (nothing on the PC but the log's lines).
void Show(const Problem& problem);

}  // namespace ds2::game_files
