#pragma once

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstring>
#include <mutex>
#include <nlohmann/json.hpp>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __APPLE__
#include <crt_externs.h>
#else
extern char** environ;
#endif
#endif

namespace ms {

using json = nlohmann::json;

inline constexpr int default_cover_size = 600;
inline constexpr int http_timeout_ms = 15000;
inline constexpr int process_timeout_ms = 30000;
inline constexpr int musicbrainz_deadline_ms = 30000;

struct SearchResult {
    std::string id;
    std::string title;
    std::string artist;
    std::string url;
    std::string cover_url;
    std::string source;
    int score = 0;
};

struct SourceStatus {
    std::string source;
    bool ok = true;
    std::string error;
    std::size_t count = 0;
    int elapsed_ms = 0;
};

struct SearchResponse {
    std::vector<SearchResult> results;
    std::vector<SourceStatus> sources;
};

inline std::string safe_string(const json& obj, const std::string& key, const std::string& fallback = "") {
    if (!obj.is_object() || !obj.contains(key) || obj[key].is_null() || !obj[key].is_string()) {
        return fallback;
    }
    return obj[key].get<std::string>();
}

inline json parse_json(const std::string& raw, const std::string& label) {
    try {
        return json::parse(raw);
    } catch (const std::exception& e) {
        throw std::runtime_error(label + " JSON parse error: " + e.what());
    }
}

namespace detail {

inline std::string fold_common_diacritics(const std::string& input) {
    struct Replacement {
        const char* utf8;
        const char* ascii;
    };
    static constexpr Replacement table[] = {
        {"\xC3\xA8", "e"}, {"\xC3\xA9", "e"}, {"\xC3\xAA", "e"}, {"\xC3\xAB", "e"},
        {"\xC3\xA0", "a"}, {"\xC3\xA1", "a"}, {"\xC3\xA2", "a"}, {"\xC3\xA3", "a"}, {"\xC3\xA4", "a"}, {"\xC3\xA5", "a"},
        {"\xC3\xAC", "i"}, {"\xC3\xAD", "i"}, {"\xC3\xAE", "i"}, {"\xC3\xAF", "i"},
        {"\xC3\xB2", "o"}, {"\xC3\xB3", "o"}, {"\xC3\xB4", "o"}, {"\xC3\xB5", "o"}, {"\xC3\xB6", "o"},
        {"\xC3\xB9", "u"}, {"\xC3\xBA", "u"}, {"\xC3\xBB", "u"}, {"\xC3\xBC", "u"},
        {"\xC3\xB1", "n"}, {"\xC3\xA7", "c"},
        {"\xC4\x85", "a"}, {"\xC4\x87", "c"}, {"\xC4\x99", "e"}, {"\xC5\x82", "l"},
        {"\xC5\x84", "n"}, {"\xC5\x9B", "s"}, {"\xC5\xBA", "z"}, {"\xC5\xBC", "z"}
    };

    std::string out = input;
    for (const auto& r : table) {
        std::size_t pos = 0;
        const std::string target(r.utf8);
        while ((pos = out.find(target, pos)) != std::string::npos) {
            out.replace(pos, target.size(), r.ascii);
            pos += std::char_traits<char>::length(r.ascii);
        }
    }
    return out;
}

inline std::string normalize_for_matching(const std::string& raw) {
    const std::string folded = fold_common_diacritics(raw);
    std::string cleaned;
    cleaned.reserve(folded.size());

    bool prev_space = true;
    for (unsigned char c : folded) {
        if (std::isalnum(c)) {
            cleaned.push_back(static_cast<char>(std::tolower(c)));
            prev_space = false;
        } else if (!prev_space) {
            cleaned.push_back(' ');
            prev_space = true;
        }
    }

    if (!cleaned.empty() && cleaned.back() == ' ') {
        cleaned.pop_back();
    }
    return cleaned;
}

inline std::vector<std::string> tokenize(const std::string& normalized) {
    std::istringstream iss(normalized);
    std::vector<std::string> tokens;
    std::string word;
    while (iss >> word) {
        tokens.push_back(word);
    }
    return tokens;
}

inline int levenshtein_distance(const std::string& a, const std::string& b) {
    const std::size_t m = a.size();
    const std::size_t n = b.size();
    if (m == 0) return static_cast<int>(n);
    if (n == 0) return static_cast<int>(m);

    std::vector<int> prev(n + 1), curr(n + 1);
    for (std::size_t j = 0; j <= n; ++j) prev[j] = static_cast<int>(j);

    for (std::size_t i = 1; i <= m; ++i) {
        curr[0] = static_cast<int>(i);
        for (std::size_t j = 1; j <= n; ++j) {
            const int cost = (a[i - 1] == b[j - 1]) ? 0 : 1;
            curr[j] = std::min({
                prev[j] + 1,
                curr[j - 1] + 1,
                prev[j - 1] + cost
            });
        }
        prev.swap(curr);
    }
    return prev[n];
}

inline double string_similarity(const std::string& a, const std::string& b) {
    if (a.empty() || b.empty()) return 0.0;
    if (a == b) return 1.0;

    const int dist = levenshtein_distance(a, b);
    const int max_len = static_cast<int>(std::max(a.size(), b.size()));
    return 1.0 - (static_cast<double>(dist) / static_cast<double>(max_len));
}

inline double compute_match_score(const SearchResult& item, const std::string& query) {
    const std::string norm_q = detail::normalize_for_matching(query);
    const std::string norm_t = detail::normalize_for_matching(item.title);
    const std::string norm_a = detail::normalize_for_matching(item.artist);
    const std::string combined = norm_t + " " + norm_a;

    if (norm_q.empty() || norm_t.empty()) {
        return 0.0;
    }

    const auto q_tokens = detail::tokenize(norm_q);
    const auto c_tokens = detail::tokenize(combined);
    const std::set<std::string> c_set(c_tokens.begin(), c_tokens.end());

    int matched_tokens = 0;
    for (const auto& qt : q_tokens) {
        if (c_set.count(qt) > 0 || combined.find(qt) != std::string::npos) {
            ++matched_tokens;
        }
    }
    const double coverage = q_tokens.empty()
        ? 0.0
        : static_cast<double>(matched_tokens) / static_cast<double>(q_tokens.size());

    const double title_sim = detail::string_similarity(norm_q, norm_t);
    const double artist_title_sim = detail::string_similarity(
        norm_q, detail::normalize_for_matching(item.artist + " " + item.title));
    const double best_direct_sim = std::max(title_sim, artist_title_sim);

    const auto a_tokens = detail::tokenize(norm_a);
    const std::set<std::string> a_set(a_tokens.begin(), a_tokens.end());
    int artist_hits = 0;
    for (const auto& qt : q_tokens) {
        if (a_set.count(qt) > 0) {
            ++artist_hits;
        }
    }
    double artist_adjustment = 0.0;
    if (artist_hits > 0) {
        artist_adjustment += std::min(0.15, 0.05 * artist_hits);
    } else if (!norm_a.empty() && q_tokens.size() >= 3) {
        artist_adjustment -= 0.12;
    }

    double title_bonus = 0.0;
    if (norm_t == norm_q) {
        title_bonus += 0.20;
    } else if (!norm_t.empty() &&
               (norm_q.find(norm_t) != std::string::npos || norm_t.find(norm_q) != std::string::npos)) {
        title_bonus += 0.10;
    }

    static constexpr const char* noisy_markers[] = {
        "8 bit", "16 bit", "emulation", "instrumental", "karaoke",
        "cover", "originally performed", "slowed", "reverb",
        "sped up", "speed up", "bass boosted", "bassboosted",
        "nightcore", "livestream", "medley", "mashup", "remix"
    };
    double noise_penalty = 0.0;
    for (const char* marker : noisy_markers) {
        const std::string m(marker);
        if (combined.find(m) != std::string::npos && norm_q.find(m) == std::string::npos) {
            noise_penalty += 0.25;
        }
    }

    double source_tiebreak = 0.0;
    if (item.source == "musicbrainz" && item.score > 0) {
        source_tiebreak = std::min(item.score, 100) / 2500.0;
    }

    const double score = (0.50 * coverage) + (0.25 * best_direct_sim) +
                         title_bonus + artist_adjustment + source_tiebreak - noise_penalty;
    return std::clamp(score, 0.0, 1.0);
}

inline size_t curl_write_to_string(char* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* out = static_cast<std::string*>(userdata);
    out->append(ptr, size * nmemb);
    return size * nmemb;
}

inline void wait_musicbrainz_rate_limit() {
    static std::mutex mtx;
    static std::chrono::steady_clock::time_point last_request{};
    static bool has_previous = false;

    std::lock_guard<std::mutex> lock(mtx);
    const auto now = std::chrono::steady_clock::now();
    if (has_previous) {
        const auto elapsed = now - last_request;
        const auto min_interval = std::chrono::milliseconds(1100);
        if (elapsed < min_interval) {
            std::this_thread::sleep_for(min_interval - elapsed);
        }
    }
    last_request = std::chrono::steady_clock::now();
    has_previous = true;
}

inline std::string size_pair(int size) {
    const std::string s = std::to_string(size);
    return s + "x" + s;
}

inline std::string resize_itunes_cover(std::string url, int size) {
    if (url.empty()) {
        return url;
    }
    const std::string from = "100x100";
    const std::size_t pos = url.rfind(from);
    if (pos != std::string::npos) {
        url.replace(pos, from.size(), size_pair(size));
    }
    return url;
}

inline std::string pick_deezer_cover(const json& album, int size) {
    const char* preferred =
        size <= 56  ? "cover_small"  :
        size <= 250 ? "cover_medium" :
        size <= 500 ? "cover_big"    : "cover_xl";

    std::string value = safe_string(album, preferred);
    if (!value.empty()) {
        return value;
    }
    for (const char* key : {"cover_xl", "cover_big", "cover_medium", "cover_small", "cover"}) {
        value = safe_string(album, key);
        if (!value.empty()) {
            return value;
        }
    }
    return "";
}

inline std::string pick_thumbnail(const json& entry) {
    std::string best;
    int best_width = -1;

    if (entry.contains("thumbnails") && entry["thumbnails"].is_array()) {
        for (const auto& t : entry["thumbnails"]) {
            const std::string url = safe_string(t, "url");
            if (url.empty()) {
                continue;
            }
            int width = 0;
            if (t.is_object() && t.contains("width") && t["width"].is_number_integer()) {
                width = t["width"].get<int>();
            }
            if (width >= best_width) {
                best = url;
                best_width = width;
            }
        }
    }

    if (!best.empty()) {
        return best;
    }
    return safe_string(entry, "thumbnail");
}

inline std::string resize_soundcloud_cover(std::string url, int size) {
    if (url.empty()) {
        return url;
    }

    const char* variant =
        size > 500 ? "original" :
        size > 300 ? "t500x500" :
        size > 100 ? "t300x300" : "large";

    for (const char* known : {"-large.", "-original.", "-t500x500.", "-t300x300.",
                              "-crop.", "-badge.", "-small.", "-tiny.", "-mini."}) {
        const std::size_t pos = url.find(known);
        if (pos != std::string::npos) {
            url.replace(pos, std::strlen(known) - 1, std::string("-") + variant);
            return url;
        }
    }
    return url;
}

inline std::string resize_google_cover(const std::string& url, int size) {
    if (url.find("googleusercontent.com") == std::string::npos &&
        url.find("ggpht.com") == std::string::npos) {
        return url;
    }
    const std::size_t pos = url.rfind("=w");
    if (pos == std::string::npos) {
        return url;
    }
    const std::string s = std::to_string(size);
    return url.substr(0, pos) + "=w" + s + "-h" + s + "-l90-rj";
}

inline std::string youtube_fallback_cover(const std::string& id, int size) {
    if (id.empty()) {
        return "";
    }
    const char* file =
        size <= 120 ? "default.jpg"   :
        size <= 320 ? "mqdefault.jpg" :
        size <= 480 ? "hqdefault.jpg" : "sddefault.jpg";
    return "https://i.ytimg.com/vi/" + id + "/" + file;
}

inline std::string musicbrainz_cover(const std::string& release_id, int size) {
    if (release_id.empty()) {
        return "";
    }
    const char* variant =
        size <= 250 ? "front-250" :
        size <= 500 ? "front-500" : "front-1200";
    return "https://coverartarchive.org/release/" + release_id + "/" + variant;
}

inline int cover_source_priority(const std::string& source) {
    if (source == "itunes") return 0;
    if (source == "deezer") return 1;
    if (source == "musicbrainz") return 2;
    if (source == "soundcloud") return 3;
    if (source == "youtube") return 4;
    return 5;
}

inline std::mutex& spawn_mutex() {
    static std::mutex mtx;
    return mtx;
}

#ifdef _WIN32

inline std::string quote_windows_arg(const std::string& arg) {
    if (!arg.empty() && arg.find_first_of(" \t\n\v\"") == std::string::npos) {
        return arg;
    }
    std::string out = "\"";
    for (auto it = arg.begin();; ++it) {
        std::size_t backslashes = 0;
        while (it != arg.end() && *it == '\\') {
            ++it;
            ++backslashes;
        }
        if (it == arg.end()) {
            out.append(backslashes * 2, '\\');
            break;
        }
        if (*it == '"') {
            out.append(backslashes * 2 + 1, '\\');
            out.push_back('"');
        } else {
            out.append(backslashes, '\\');
            out.push_back(*it);
        }
    }
    out.push_back('"');
    return out;
}

inline std::wstring utf8_to_wide(const std::string& s) {
    if (s.empty()) {
        return std::wstring();
    }
    const int len = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<std::size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), len);
    return w;
}

#elif !defined(__APPLE__)

inline char** process_environ() {
    return environ;
}

#else

inline char** process_environ() {
    return *_NSGetEnviron();
}

#endif

}

inline std::string run_process_capture(const std::vector<std::string>& args, int timeout_ms = process_timeout_ms) {
    if (args.empty()) {
        throw std::invalid_argument("run_process_capture: empty argument list");
    }

    const std::string program = args.front();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    std::string output;
    bool timed_out = false;

#ifdef _WIN32

    std::string cmdline;
    for (std::size_t i = 0; i < args.size(); ++i) {
        if (i > 0) {
            cmdline += ' ';
        }
        cmdline += detail::quote_windows_arg(args[i]);
    }
    const std::wstring wide = detail::utf8_to_wide(cmdline);
    std::vector<wchar_t> command_line(wide.begin(), wide.end());
    command_line.push_back(L'\0');

    HANDLE read_handle = nullptr;
    HANDLE write_handle = nullptr;
    PROCESS_INFORMATION pi{};

    {
        std::lock_guard<std::mutex> lock(detail::spawn_mutex());

        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.bInheritHandle = TRUE;

        if (!CreatePipe(&read_handle, &write_handle, &sa, 0)) {
            throw std::runtime_error("CreatePipe failed");
        }
        SetHandleInformation(read_handle, HANDLE_FLAG_INHERIT, 0);

        HANDLE nul = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                                 OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);

        STARTUPINFOW si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput = nul;
        si.hStdOutput = write_handle;
        si.hStdError = nul;

        const BOOL started = CreateProcessW(nullptr, command_line.data(), nullptr, nullptr, TRUE,
                                            CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
        const DWORD start_error = started ? 0 : GetLastError();

        CloseHandle(write_handle);
        if (nul != INVALID_HANDLE_VALUE) {
            CloseHandle(nul);
        }

        if (!started) {
            CloseHandle(read_handle);
            throw std::runtime_error("failed to start '" + program + "' (error " +
                                     std::to_string(start_error) + ")");
        }
    }

    std::array<char, 4096> buffer{};
    bool exited = false;
    for (;;) {
        DWORD available = 0;
        if (!PeekNamedPipe(read_handle, nullptr, 0, nullptr, &available, nullptr)) {
            break;
        }
        if (available > 0) {
            DWORD got = 0;
            const DWORD to_read = std::min<DWORD>(available, static_cast<DWORD>(buffer.size()));
            if (!ReadFile(read_handle, buffer.data(), to_read, &got, nullptr) || got == 0) {
                break;
            }
            output.append(buffer.data(), got);
            continue;
        }
        if (exited) {
            break;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            timed_out = true;
            break;
        }
        exited = WaitForSingleObject(pi.hProcess, 10) == WAIT_OBJECT_0;
    }

    if (timed_out) {
        TerminateProcess(pi.hProcess, 1);
    }
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD exit_code = 0;
    GetExitCodeProcess(pi.hProcess, &exit_code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    CloseHandle(read_handle);

    if (timed_out) {
        throw std::runtime_error(program + " timed out after " + std::to_string(timeout_ms) + " ms");
    }
    if (exit_code != 0) {
        throw std::runtime_error(program + " exited with non-zero status: " + std::to_string(exit_code));
    }
    return output;

#else

    int fds[2] = {-1, -1};
    pid_t pid = 0;

    {
        std::lock_guard<std::mutex> lock(detail::spawn_mutex());

        if (pipe(fds) != 0) {
            throw std::runtime_error("pipe() failed");
        }
        fcntl(fds[0], F_SETFD, FD_CLOEXEC);
        fcntl(fds[1], F_SETFD, FD_CLOEXEC);

        posix_spawn_file_actions_t actions;
        posix_spawn_file_actions_init(&actions);
        posix_spawn_file_actions_adddup2(&actions, fds[1], STDOUT_FILENO);
        posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
        posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);

        std::vector<char*> argv;
        argv.reserve(args.size() + 1);
        for (const auto& a : args) {
            argv.push_back(const_cast<char*>(a.c_str()));
        }
        argv.push_back(nullptr);

        const int rc = posix_spawnp(&pid, argv[0], &actions, nullptr, argv.data(), detail::process_environ());
        posix_spawn_file_actions_destroy(&actions);
        close(fds[1]);

        if (rc != 0) {
            close(fds[0]);
            throw std::runtime_error("failed to start '" + program + "': " + std::strerror(rc));
        }
    }

    std::array<char, 4096> buffer{};
    bool eof = false;
    while (!eof) {
        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
            deadline - std::chrono::steady_clock::now()).count();
        if (remaining <= 0) {
            timed_out = true;
            break;
        }

        pollfd pfd{fds[0], POLLIN, 0};
        const int pr = poll(&pfd, 1, static_cast<int>(std::min<long long>(remaining, 1000000)));
        if (pr < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (pr == 0) {
            timed_out = true;
            break;
        }

        const ssize_t n = read(fds[0], buffer.data(), buffer.size());
        if (n > 0) {
            output.append(buffer.data(), static_cast<std::size_t>(n));
        } else if (n == 0) {
            eof = true;
        } else if (errno != EINTR) {
            break;
        }
    }

    close(fds[0]);
    if (!eof) {
        kill(pid, SIGKILL);
    }

    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }

    if (timed_out) {
        throw std::runtime_error(program + " timed out after " + std::to_string(timeout_ms) + " ms");
    }
    if (!eof) {
        throw std::runtime_error("failed reading output from " + program);
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        const int code = WIFEXITED(status) ? WEXITSTATUS(status) : status;
        throw std::runtime_error(program + " exited with non-zero status: " + std::to_string(code));
    }
    return output;

#endif
}

inline std::string extract_yt_artist(const json& entry) {
    if (entry.contains("artists") && entry["artists"].is_array()) {
        std::string joined;
        for (const auto& a : entry["artists"]) {
            if (a.is_string()) {
                if (!joined.empty()) {
                    joined += ", ";
                }
                joined += a.get<std::string>();
            }
        }
        if (!joined.empty()) {
            return joined;
        }
    }

    for (const char* key : {"artist", "creator", "uploader", "channel"}) {
        std::string val = safe_string(entry, key);
        if (!val.empty()) {
            return val;
        }
    }

    return "";
}

inline std::string url_encode(const std::string& s) {
    static constexpr char hex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size() * 3);

    for (unsigned char c : s) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out += static_cast<char>(c);
        } else {
            out += '%';
            out += hex[c >> 4];
            out += hex[c & 0x0F];
        }
    }
    return out;
}

inline bool has_title_and_artist(const SearchResult& item) {
    const std::string norm_t = detail::normalize_for_matching(item.title);
    const std::string norm_a = detail::normalize_for_matching(item.artist);
    return !norm_t.empty() && !norm_a.empty();
}

inline std::vector<SearchResult> filter_complete_results(const std::vector<SearchResult>& input) {
    std::vector<SearchResult> filtered;
    filtered.reserve(input.size());

    for (const auto& item : input) {
        if (has_title_and_artist(item)) {
            filtered.push_back(item);
        }
    }

    return filtered;
}

inline void unify_covers(std::vector<SearchResult>& results) {
    struct Best {
        int priority;
        std::string cover_url;
    };
    std::unordered_map<std::string, Best> best;

    auto make_key = [](const SearchResult& r) {
        return detail::normalize_for_matching(r.artist) + "|" + detail::normalize_for_matching(r.title);
    };

    for (const auto& r : results) {
        if (r.cover_url.empty()) {
            continue;
        }
        const int priority = detail::cover_source_priority(r.source);
        const std::string key = make_key(r);
        auto it = best.find(key);
        if (it == best.end() || priority < it->second.priority) {
            best[key] = Best{priority, r.cover_url};
        }
    }

    for (auto& r : results) {
        const auto it = best.find(make_key(r));
        if (it == best.end()) {
            continue;
        }
        if (r.cover_url.empty() || detail::cover_source_priority(r.source) > it->second.priority) {
            r.cover_url = it->second.cover_url;
        }
    }
}

}
