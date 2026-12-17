#ifndef HOME_TF_STORY_CATALOG_H_
#define HOME_TF_STORY_CATALOG_H_

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

inline constexpr size_t kHomeTfMaxSubdirDepth = 4;
inline constexpr size_t kHomeTfMaxTracks = 500;
inline constexpr size_t kHomeTfMaxRelativePathBytes = 240;
inline constexpr int kHomeTfMaxEpisodesPerSession = 3;
inline constexpr uint64_t kHomeTfMaxSessionElapsedMs = 30ULL * 60 * 1000;
inline constexpr uint64_t kHomeTfSingleTrackCeilingMs = 45ULL * 60 * 1000;

struct HomeTfTrackEntry {
    std::string relative_path;  // Relative to /sdcard/, UTF-8, 1..240 bytes.
    std::string category;       // Immediate parent directory name, or "根目录".
    std::string title;          // Filename without ".mp3" extension.
};

enum class HomeTfStorageState : uint8_t {
    Absent = 0,
    UsbBusy = 1,
    Local = 2,
};

struct HomeTfPlayResolution {
    bool ok = false;
    int index = -1;
    const char* reason = "";  // "" | "usb_busy" | "no_tracks" | "not_found" | "invalid_index"
};

namespace home_tf_detail {

inline char AsciiLower(char c) {
    if (c >= 'A' && c <= 'Z') {
        return static_cast<char>(c - 'A' + 'a');
    }
    return c;
}

inline std::string AsciiLowerCopy(std::string_view input) {
    std::string out;
    out.reserve(input.size());
    for (char c : input) {
        out.push_back(AsciiLower(c));
    }
    return out;
}

inline bool AsciiEqualsIgnoreCase(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        if (AsciiLower(a[i]) != AsciiLower(b[i])) {
            return false;
        }
    }
    return true;
}

inline std::string_view TrimAsciiWhitespace(std::string_view s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) {
        s.remove_prefix(1);
    }
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) {
        s.remove_suffix(1);
    }
    return s;
}

inline size_t Utf8CharLen(unsigned char lead) {
    if ((lead & 0x80u) == 0x00u) {
        return 1;
    }
    if ((lead & 0xE0u) == 0xC0u) {
        return 2;
    }
    if ((lead & 0xF0u) == 0xE0u) {
        return 3;
    }
    if ((lead & 0xF8u) == 0xF0u) {
        return 4;
    }
    return 1;
}

inline bool IsUtf8PunctuationOrSpace(std::string_view ch) {
    if (ch.size() == 1) {
        const unsigned char c = static_cast<unsigned char>(ch[0]);
        return std::isspace(c) != 0 || c == '/' || c == '\\' || c == '-' || c == '_' ||
               c == '.' || c == ',' || c == ':' || c == ';' || c == '"' || c == '\'' ||
               c == '(' || c == ')' || c == '[' || c == ']' || c == '<' || c == '>' ||
               c == '!' || c == '?';
    }
    return ch == "《" || ch == "》" || ch == "“" || ch == "”" || ch == "‘" || ch == "’" ||
           ch == "（" || ch == "）" || ch == "【" || ch == "】" || ch == "，" || ch == "。" ||
           ch == "、" || ch == "：" || ch == "；" || ch == "！" || ch == "？" || ch == "　";
}

inline std::vector<std::string> ExtractNormalizedCodepoints(std::string_view input) {
    std::vector<std::string> cps;
    size_t pos = 0;
    while (pos < input.size()) {
        size_t len = Utf8CharLen(static_cast<unsigned char>(input[pos]));
        if (pos + len > input.size()) {
            len = input.size() - pos;
        }
        std::string_view ch = input.substr(pos, len);
        pos += len;
        if (IsUtf8PunctuationOrSpace(ch)) {
            continue;
        }
        if (ch.size() == 1) {
            cps.emplace_back(1, AsciiLower(ch[0]));
        } else {
            cps.emplace_back(ch);
        }
    }
    return cps;
}

inline std::string JoinCodepoints(const std::vector<std::string>& cps) {
    std::string out;
    for (const auto& cp : cps) {
        out += cp;
    }
    return out;
}

inline std::vector<std::string> SplitQueryTokens(std::string_view input) {
    std::vector<std::string> tokens;
    std::string current;
    size_t pos = 0;
    while (pos < input.size()) {
        size_t len = Utf8CharLen(static_cast<unsigned char>(input[pos]));
        if (pos + len > input.size()) {
            len = input.size() - pos;
        }
        std::string_view ch = input.substr(pos, len);
        pos += len;
        if (IsUtf8PunctuationOrSpace(ch)) {
            if (!current.empty()) {
                tokens.push_back(std::move(current));
                current.clear();
            }
            continue;
        }
        if (ch.size() == 1) {
            current.push_back(AsciiLower(ch[0]));
        } else {
            current.append(ch.data(), ch.size());
        }
    }
    if (!current.empty()) {
        tokens.push_back(std::move(current));
    }
    return tokens;
}

inline std::string_view TrimPunctuationAndSpace(std::string_view input) {
    while (!input.empty()) {
        size_t len = Utf8CharLen(static_cast<unsigned char>(input[0]));
        if (len > input.size()) {
            len = input.size();
        }
        if (!IsUtf8PunctuationOrSpace(input.substr(0, len))) {
            break;
        }
        input.remove_prefix(len);
    }
    while (!input.empty()) {
        size_t end = input.size();
        size_t start = end - 1;
        while (start > 0 && (static_cast<unsigned char>(input[start]) & 0xC0u) == 0x80u) {
            --start;
        }
        if (!IsUtf8PunctuationOrSpace(input.substr(start, end - start))) {
            break;
        }
        input.remove_suffix(end - start);
    }
    return input;
}

inline std::string_view StripStoryQueryAffixes(std::string_view raw_query) {
    static constexpr std::string_view kPrefixes[] = {
        "给我讲一个", "给我讲个", "给我讲", "我想听", "我要听", "给我放",
        "播放",       "讲一个",   "讲个",   "听一个", "听个",   "放一个",
        "放个",       "继续讲",   "继续听", "讲",     "听",     "放",
    };
    static constexpr std::string_view kSuffixes[] = {
        "的绘本故事", "的儿童故事", "的睡前故事", "的故事", "绘本故事",
        "儿童故事",   "睡前故事",   "绘本",       "故事",
    };

    std::string_view s = TrimPunctuationAndSpace(raw_query);
    for (std::string_view prefix : kPrefixes) {
        if (s.size() >= prefix.size() && s.substr(0, prefix.size()) == prefix) {
            s.remove_prefix(prefix.size());
            s = TrimPunctuationAndSpace(s);
            break;
        }
    }
    for (std::string_view suffix : kSuffixes) {
        if (s.size() >= suffix.size() && s.substr(s.size() - suffix.size()) == suffix) {
            s.remove_suffix(suffix.size());
            s = TrimPunctuationAndSpace(s);
            break;
        }
    }
    return s;
}

inline int ScoreTrackForSingleQuery(const HomeTfTrackEntry& track, std::string_view trimmed) {
    if (trimmed.empty()) {
        return 0;
    }

    const std::string q_lower = AsciiLowerCopy(trimmed);
    const std::string title_lower = AsciiLowerCopy(track.title);
    const std::string path_lower = AsciiLowerCopy(track.relative_path);

    const auto q_cps = ExtractNormalizedCodepoints(trimmed);
    const std::string q_norm = JoinCodepoints(q_cps);
    const auto title_cps = ExtractNormalizedCodepoints(track.title);
    const std::string title_norm = JoinCodepoints(title_cps);
    const auto path_cps = ExtractNormalizedCodepoints(track.relative_path);
    const std::string path_norm = JoinCodepoints(path_cps);

    // Tier 4: exact title match (raw or punctuation-stripped).
    if (title_lower == q_lower || (!q_norm.empty() && title_norm == q_norm)) {
        return 4000;
    }

    // Tier 3: title substring match (raw or punctuation-stripped).
    if (title_lower.find(q_lower) != std::string::npos ||
        (!q_norm.empty() && title_norm.find(q_norm) != std::string::npos)) {
        return 3000;
    }

    // Tier 2: relative_path substring match.
    if (path_lower.find(q_lower) != std::string::npos ||
        (!q_norm.empty() && path_norm.find(q_norm) != std::string::npos)) {
        return 2000;
    }

    // Tier 1a: multi-token overlap (all tokens present in normalized path).
    const auto tokens = SplitQueryTokens(trimmed);
    if (tokens.size() >= 2) {
        size_t matched_tokens = 0;
        for (const auto& tok : tokens) {
            if (!tok.empty() && path_norm.find(tok) != std::string::npos) {
                ++matched_tokens;
            }
        }
        if (matched_tokens == tokens.size()) {
            return 1500 + static_cast<int>(matched_tokens * 10);
        }
    }

    // Tier 1b: UTF-8 codepoint bigram overlap (handles queries like "小猪佩奇冰淇淋"
    // against "小猪佩奇绘本故事《冰淇淋》", requiring >=2 matched bigrams and >=2/3 ratio).
    if (q_cps.size() >= 3) {
        const size_t total_bigrams = q_cps.size() - 1;
        size_t matched_bigrams = 0;
        for (size_t i = 0; i < total_bigrams; ++i) {
            const std::string bg = q_cps[i] + q_cps[i + 1];
            if (path_norm.find(bg) != std::string::npos) {
                ++matched_bigrams;
            }
        }
        if (matched_bigrams >= 2 && matched_bigrams * 3 >= total_bigrams * 2) {
            return 1000 + static_cast<int>(matched_bigrams * 10);
        }
    }

    return 0;
}

inline int ScoreTrackForQuery(const HomeTfTrackEntry& track, std::string_view raw_query) {
    const std::string_view trimmed = TrimAsciiWhitespace(raw_query);
    if (trimmed.empty()) {
        return 0;
    }
    int best = ScoreTrackForSingleQuery(track, trimmed);
    const std::string_view stripped = StripStoryQueryAffixes(trimmed);
    if (!stripped.empty() && stripped != trimmed) {
        best = std::max(best, ScoreTrackForSingleQuery(track, stripped));
    }
    return best;
}

}  // namespace home_tf_detail

inline bool HomeTfShouldSkipEntry(std::string_view name) {
    if (name.empty() || name.front() == '.') {
        return true;
    }
    return home_tf_detail::AsciiEqualsIgnoreCase(name, "System Volume Information");
}

inline bool HomeTfIsMp3Filename(std::string_view name) {
    if (name.size() <= 4 || HomeTfShouldSkipEntry(name)) {
        return false;
    }
    return home_tf_detail::AsciiEqualsIgnoreCase(name.substr(name.size() - 4), ".mp3");
}

inline bool HomeTfNormalizeTrack(std::string_view relative_path, HomeTfTrackEntry& out) {
    while (!relative_path.empty() && relative_path.front() == '/') {
        relative_path.remove_prefix(1);
    }
    if (relative_path.empty() || relative_path.size() > kHomeTfMaxRelativePathBytes) {
        return false;
    }

    std::vector<std::string_view> segments;
    size_t start = 0;
    while (start <= relative_path.size()) {
        size_t slash = relative_path.find('/', start);
        std::string_view seg = (slash == std::string_view::npos)
                                   ? relative_path.substr(start)
                                   : relative_path.substr(start, slash - start);
        if (seg.empty() || HomeTfShouldSkipEntry(seg)) {
            return false;
        }
        segments.push_back(seg);
        if (slash == std::string_view::npos) {
            break;
        }
        start = slash + 1;
    }

    // Number of parent subdirectories must be <= kHomeTfMaxSubdirDepth (4).
    if (segments.empty() || (segments.size() - 1) > kHomeTfMaxSubdirDepth) {
        return false;
    }

    const std::string_view filename = segments.back();
    if (!HomeTfIsMp3Filename(filename)) {
        return false;
    }

    out.relative_path.assign(relative_path.data(), relative_path.size());
    if (segments.size() >= 2) {
        const std::string_view parent = segments[segments.size() - 2];
        out.category.assign(parent.data(), parent.size());
    } else {
        out.category = "根目录";
    }
    out.title.assign(filename.data(), filename.size() - 4);
    return true;
}

inline void HomeTfSortAndCapTracks(std::vector<HomeTfTrackEntry>& tracks,
                                   size_t max_tracks = kHomeTfMaxTracks) {
    std::sort(tracks.begin(), tracks.end(),
              [](const HomeTfTrackEntry& a, const HomeTfTrackEntry& b) {
                  return a.relative_path < b.relative_path;
              });
    tracks.erase(std::unique(tracks.begin(), tracks.end(),
                             [](const HomeTfTrackEntry& a, const HomeTfTrackEntry& b) {
                                 return a.relative_path == b.relative_path;
                             }),
                 tracks.end());
    if (tracks.size() > max_tracks) {
        tracks.resize(max_tracks);
    }
}

inline std::vector<int> HomeTfFilterTrackIndices(const std::vector<HomeTfTrackEntry>& tracks,
                                                 std::string_view query) {
    std::vector<int> result;
    const std::string_view trimmed = home_tf_detail::TrimAsciiWhitespace(query);
    if (trimmed.empty()) {
        result.reserve(tracks.size());
        for (size_t i = 0; i < tracks.size(); ++i) {
            result.push_back(static_cast<int>(i));
        }
        return result;
    }

    const std::string q_lower = home_tf_detail::AsciiLowerCopy(trimmed);
    for (size_t i = 0; i < tracks.size(); ++i) {
        const std::string path_lower = home_tf_detail::AsciiLowerCopy(tracks[i].relative_path);
        if (path_lower.find(q_lower) != std::string::npos ||
            home_tf_detail::ScoreTrackForQuery(tracks[i], trimmed) > 0) {
            result.push_back(static_cast<int>(i));
        }
    }
    return result;
}

inline int HomeTfResolveResumeIndex(const std::vector<HomeTfTrackEntry>& tracks,
                                    std::string_view last_path, bool last_done) {
    if (tracks.empty()) {
        return -1;
    }
    if (last_path.empty()) {
        return 0;
    }
    for (size_t i = 0; i < tracks.size(); ++i) {
        if (tracks[i].relative_path == last_path) {
            if (!last_done) {
                return static_cast<int>(i);
            }
            return static_cast<int>((i + 1) % tracks.size());
        }
    }
    for (size_t i = 0; i < tracks.size(); ++i) {
        if (tracks[i].relative_path > last_path) {
            return static_cast<int>(i);
        }
    }
    return 0;
}

inline HomeTfPlayResolution HomeTfResolvePlayRequest(HomeTfStorageState storage_state,
                                                     const std::vector<HomeTfTrackEntry>& tracks,
                                                     int explicit_index, std::string_view query,
                                                     std::string_view action, int current_index,
                                                     std::string_view last_path, bool last_done) {
    if (storage_state == HomeTfStorageState::UsbBusy) {
        return {false, -1, "usb_busy"};
    }
    if (storage_state == HomeTfStorageState::Absent || tracks.empty()) {
        return {false, -1, "no_tracks"};
    }

    const int count = static_cast<int>(tracks.size());
    if (explicit_index != -1) {
        if (explicit_index < 0 || explicit_index >= count) {
            return {false, -1, "invalid_index"};
        }
        return {true, explicit_index, ""};
    }

    const std::string_view trimmed_query = home_tf_detail::TrimAsciiWhitespace(query);
    if (!trimmed_query.empty() && !home_tf_detail::StripStoryQueryAffixes(trimmed_query).empty()) {
        int best_idx = -1;
        int best_score = 0;
        for (int i = 0; i < count; ++i) {
            const int score = home_tf_detail::ScoreTrackForQuery(tracks[i], trimmed_query);
            if (score > best_score ||
                (score > 0 && score == best_score && best_idx >= 0 &&
                 tracks[i].title.size() < tracks[best_idx].title.size())) {
                best_score = score;
                best_idx = i;
            }
        }
        if (best_idx < 0) {
            return {false, -1, "not_found"};
        }
        return {true, best_idx, ""};
    }

    const std::string act = home_tf_detail::AsciiLowerCopy(home_tf_detail::TrimAsciiWhitespace(action));
    auto find_anchor = [&]() -> int {
        if (current_index >= 0 && current_index < count) {
            return current_index;
        }
        if (!last_path.empty()) {
            for (int i = 0; i < count; ++i) {
                if (tracks[i].relative_path == last_path) {
                    return i;
                }
            }
        }
        return -1;
    };

    if (act == "next") {
        const int anchor = find_anchor();
        if (anchor >= 0) {
            return {true, (anchor + 1) % count, ""};
        }
        return {true, HomeTfResolveResumeIndex(tracks, last_path, last_done), ""};
    }
    if (act == "previous") {
        const int anchor = find_anchor();
        if (anchor >= 0) {
            return {true, (anchor + count - 1) % count, ""};
        }
        return {true, count - 1, ""};
    }

    return {true, HomeTfResolveResumeIndex(tracks, last_path, last_done), ""};
}

inline size_t HomeTfParseId3v2SkipBytes(const uint8_t header[10]) {
    if (header == nullptr || header[0] != 'I' || header[1] != 'D' || header[2] != '3') {
        return 0;
    }
    if (header[3] == 0xFF || header[4] == 0xFF) {
        return 0;
    }
    if ((header[6] & 0x80u) != 0 || (header[7] & 0x80u) != 0 || (header[8] & 0x80u) != 0 ||
        (header[9] & 0x80u) != 0) {
        return 0;
    }
    const size_t tag_size = (static_cast<size_t>(header[6]) << 21) |
                            (static_cast<size_t>(header[7]) << 14) |
                            (static_cast<size_t>(header[8]) << 7) |
                            static_cast<size_t>(header[9]);
    const size_t footer = (header[5] & 0x10u) != 0 ? 10u : 0u;
    return 10u + tag_size + footer;
}

inline void HomeTfDownmixStereoToMono(const int16_t* stereo, size_t frame_count,
                                      int16_t* mono_out) {
    if (stereo == nullptr || mono_out == nullptr) {
        return;
    }
    for (size_t i = 0; i < frame_count; ++i) {
        const int32_t left = static_cast<int32_t>(stereo[i * 2]);
        const int32_t right = static_cast<int32_t>(stereo[i * 2 + 1]);
        mono_out[i] = static_cast<int16_t>((left + right) / 2);
    }
}

inline bool HomeTfShouldStopAtEpisodeEnd(int episodes_played, uint64_t session_elapsed_ms) {
    return episodes_played >= kHomeTfMaxEpisodesPerSession ||
           session_elapsed_ms >= kHomeTfMaxSessionElapsedMs;
}

inline bool HomeTfExceedsSingleTrackCeiling(uint64_t track_elapsed_ms) {
    return track_elapsed_ms >= kHomeTfSingleTrackCeilingMs;
}

#endif  // HOME_TF_STORY_CATALOG_H_
