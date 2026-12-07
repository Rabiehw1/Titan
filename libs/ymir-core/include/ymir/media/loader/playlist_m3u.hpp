#pragma once

/**
@file
@brief M3U disc playlists for multi-disc games.
*/

#include <filesystem>
#include <string>
#include <vector>

namespace ymir::media::playlist {

/// @brief Determines if the path has an .m3u or .m3u8 extension (case-insensitive).
bool IsPlaylistPath(const std::filesystem::path &path);

/// @brief Parses an M3U playlist from text.
///
/// One entry per line, in disc order. Blank lines and lines starting with `#` (comments and extended M3U tags) are
/// skipped. A UTF-8 byte order mark, CR/LF line endings, surrounding whitespace and surrounding double quotes are
/// removed. Relative entries are resolved against `baseDir`; `file://` URLs are not supported.
///
/// @param[in] text the playlist contents
/// @param[in] baseDir the directory relative entries are resolved against (normally the playlist's directory)
/// @return the disc image paths, in order
std::vector<std::filesystem::path> ParseM3U(std::string_view text, const std::filesystem::path &baseDir);

/// @brief Reads and parses an M3U playlist file.
/// @param[in] path the playlist file
/// @param[out] error set to a message if the file cannot be read or has no entries
/// @return the disc image paths, in order; empty on error
std::vector<std::filesystem::path> LoadM3U(const std::filesystem::path &path, std::string &error);

} // namespace ymir::media::playlist
