#include <ymir/media/loader/playlist_m3u.hpp>

#include <algorithm>
#include <cctype>
#include <fstream>
#include <iterator>
#include <sstream>

namespace ymir::media::playlist {

bool IsPlaylistPath(const std::filesystem::path &path) {
    std::string ext = path.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return std::tolower(c); });
    return ext == ".m3u" || ext == ".m3u8";
}

static std::string_view Trim(std::string_view s) {
    const auto isSpace = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
    while (!s.empty() && isSpace(s.front())) {
        s.remove_prefix(1);
    }
    while (!s.empty() && isSpace(s.back())) {
        s.remove_suffix(1);
    }
    return s;
}

std::vector<std::filesystem::path> ParseM3U(std::string_view text, const std::filesystem::path &baseDir) {
    // UTF-8 byte order mark
    if (text.starts_with("\xEF\xBB\xBF")) {
        text.remove_prefix(3);
    }

    std::vector<std::filesystem::path> entries;
    while (!text.empty()) {
        const size_t eol = text.find_first_of("\r\n");
        std::string_view line = Trim(text.substr(0, eol));
        text = eol == std::string_view::npos ? std::string_view{} : text.substr(eol + 1);

        if (line.empty() || line.front() == '#') {
            continue;
        }
        if (line.size() >= 2 && line.front() == '"' && line.back() == '"') {
            line = Trim(line.substr(1, line.size() - 2));
            if (line.empty()) {
                continue;
            }
        }

        // Entries are UTF-8
        const std::u8string u8{line.begin(), line.end()};
        std::filesystem::path entry{u8};
        if (entry.is_relative()) {
            entry = baseDir / entry;
        }
        entries.push_back(entry.lexically_normal());
    }
    return entries;
}

std::vector<std::filesystem::path> LoadM3U(const std::filesystem::path &path, std::string &error) {
    std::ifstream in{path, std::ios::binary};
    if (!in) {
        error = "Could not open the playlist file";
        return {};
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    const std::string text = ss.str();

    auto entries = ParseM3U(text, path.parent_path());
    if (entries.empty()) {
        error = "The playlist has no disc images";
    }
    return entries;
}

} // namespace ymir::media::playlist
