# ds2-nx (2026-12-04): app/ds2_switch.toml (its comment lines left out) and app/ds2_player.toml as strings in the NRO (src/ds2_app.h).
set(_ds2_config_dir "${CMAKE_BINARY_DIR}/ds2_builtin_config")
file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/ds2_switch.toml" _ds2_lines REGEX "^[A-Za-z0-9_]+ *=" ENCODING UTF-8)
set(_ds2_built_in "")
foreach(_ds2_line IN LISTS _ds2_lines)
    string(APPEND _ds2_built_in "${_ds2_line}\n")
endforeach()
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/ds2_player.toml" _ds2_player)
file(CONFIGURE OUTPUT "${_ds2_config_dir}/ds2_builtin_config.h" CONTENT [=[
#pragma once
#include <string_view>
namespace ds2::config {
inline constexpr std::string_view kBuiltIn = R"DS2TOML(@_ds2_built_in@)DS2TOML";
inline constexpr std::string_view kPlayerFile = R"DS2TOML(@_ds2_player@)DS2TOML";
}  // namespace ds2::config
]=] @ONLY)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/ds2_switch.toml"
    "${CMAKE_CURRENT_SOURCE_DIR}/ds2_player.toml")
target_include_directories(ds2 PRIVATE "${_ds2_config_dir}")
