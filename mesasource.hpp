#pragma once

#include "mesasource_backend.hpp"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <curl/curl.h>
#include <future>
#include <iostream>
#include <iterator>
#include <mutex>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace ms {

namespace detail {

struct CurlGlobal {
    CurlGlobal() { curl_global_init(CURL_GLOBAL_DEFAULT); }
    ~CurlGlobal() { curl_global_cleanup(); }
    CurlGlobal(const CurlGlobal&) = delete;
    CurlGlobal& operator=(const CurlGlobal&) = delete;
};

inline void ensure_curl_initialized() {
    static const CurlGlobal instance;
    (void)instance;
}

struct HttpResponse {
    CURLcode curl_code = CURLE_OK;
    long http_code = 0;
    std::string body;
};

inline HttpResponse http_get(
    const std::string& url,
    int timeout_ms = http_timeout_ms,
    const std::string& user_agent = "") {

    ensure_curl_initialized();

    HttpResponse response;
    CURL* curl = curl_easy_init();
    if (!curl) {
        response.curl_code = CURLE_FAILED_INIT;
        return response;
    }

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_to_string);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response.body);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, static_cast<long>(timeout_ms));
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, static_cast<long>(std::min(timeout_ms, 10000)));
    if (!user_agent.empty()) {
        curl_easy_setopt(curl, CURLOPT_USERAGENT, user_agent.c_str());
    }

    response.curl_code = curl_easy_perform(curl);
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &response.http_code);
    curl_easy_cleanup(curl);
    return response;
}

inline std::string describe_http_failure(const std::string& label, const HttpResponse& response) {
    return label + " request failed (curl=" + curl_easy_strerror(response.curl_code) +
           ", http=" + std::to_string(response.http_code) + ")";
}

inline std::string http_get_or_throw(const std::string& label, const std::string& url) {
    HttpResponse response = http_get(url);
    if (response.curl_code != CURLE_OK || response.http_code != 200) {
        throw std::runtime_error(describe_http_failure(label, response));
    }
    return std::move(response.body);
}

struct SourceOutcome {
    std::vector<SearchResult> results;
    SourceStatus status;
};

template <typename Fn>
std::future<SourceOutcome> launch_source(std::string name, Fn fn) {
    return std::async(std::launch::async, [name = std::move(name), fn = std::move(fn)]() {
        SourceOutcome outcome;
        outcome.status.source = name;
        const auto started = std::chrono::steady_clock::now();

        try {
            outcome.results = fn();
        } catch (const std::exception& e) {
            outcome.status.ok = false;
            outcome.status.error = e.what();
        } catch (...) {
            outcome.status.ok = false;
            outcome.status.error = "unknown error";
        }

        outcome.status.count = outcome.results.size();
        outcome.status.elapsed_ms = static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - started).count());
        return outcome;
    });
}

}

inline std::vector<SearchResult> search_youtube(
    const std::string& query,
    int limit = 5,
    int cover_size = default_cover_size) {

    std::vector<SearchResult> results;
    if (query.empty() || limit <= 0) {
        return results;
    }

    const std::string url = "https://music.youtube.com/search?q=" + url_encode(query);

    const std::string raw = run_process_capture({
        "yt-dlp", "--no-warnings", "--flat-playlist",
        "-I", "1:" + std::to_string(limit),
        "-J", url
    });
    const json root = parse_json(raw, "YouTube");

    if (!root.contains("entries") || !root["entries"].is_array()) {
        return results;
    }

    for (const auto& entry : root["entries"]) {
        if (!entry.is_object()) {
            continue;
        }

        SearchResult item;
        item.id     = safe_string(entry, "id");
        item.title  = safe_string(entry, "title");
        item.artist = extract_yt_artist(entry);
        item.url    = "https://music.youtube.com/watch?v=" + item.id;
        item.source = "youtube";
        item.score  = 0;

        item.cover_url = detail::resize_google_cover(detail::pick_thumbnail(entry), cover_size);
        if (item.cover_url.empty()) {
            item.cover_url = detail::youtube_fallback_cover(item.id, cover_size);
        }

        results.push_back(std::move(item));
    }

    return results;
}

inline std::vector<SearchResult> search_itunes(
    const std::string& query,
    int limit = 10,
    int cover_size = default_cover_size,
    const std::string& country = "US") {

    std::vector<SearchResult> results;
    if (query.empty() || limit <= 0) {
        return results;
    }

    const std::string url =
        "https://itunes.apple.com/search?term=" + url_encode(query) +
        "&media=music&entity=song&country=" + url_encode(country) +
        "&limit=" + std::to_string(limit);

    const std::string body = detail::http_get_or_throw("iTunes", url);
    const json root = parse_json(body, "iTunes");

    if (!root.contains("results") || !root["results"].is_array()) {
        return results;
    }

    for (const auto& entry : root["results"]) {
        if (!entry.is_object()) {
            continue;
        }

        const std::string kind = safe_string(entry, "kind");
        if (!kind.empty() && kind != "song") {
            continue;
        }

        SearchResult item;
        if (entry.contains("trackId") && entry["trackId"].is_number_integer()) {
            item.id = std::to_string(entry["trackId"].get<long long>());
        }
        item.title     = safe_string(entry, "trackName");
        item.artist    = safe_string(entry, "artistName");
        item.url       = safe_string(entry, "trackViewUrl", safe_string(entry, "previewUrl"));
        item.cover_url = detail::resize_itunes_cover(safe_string(entry, "artworkUrl100"), cover_size);
        item.source    = "itunes";
        item.score     = 0;

        if (!item.title.empty()) {
            results.push_back(std::move(item));
        }
    }

    return results;
}

inline std::vector<SearchResult> search_soundcloud(
    const std::string& query,
    int limit = 5,
    int cover_size = default_cover_size) {

    std::vector<SearchResult> results;
    if (query.empty() || limit <= 0) {
        return results;
    }

    const std::string raw = run_process_capture({
        "yt-dlp", "--no-warnings", "--flat-playlist",
        "-I", "1:" + std::to_string(limit),
        "-J", "scsearch" + std::to_string(limit) + ":" + query
    });
    const json root = parse_json(raw, "SoundCloud");

    if (!root.contains("entries") || !root["entries"].is_array()) {
        return results;
    }

    for (const auto& entry : root["entries"]) {
        if (!entry.is_object()) {
            continue;
        }

        SearchResult item;
        item.id        = safe_string(entry, "id");
        item.title     = safe_string(entry, "title");
        item.artist    = safe_string(entry, "uploader", safe_string(entry, "channel"));
        item.url       = safe_string(entry, "webpage_url", safe_string(entry, "url"));
        item.cover_url = detail::resize_soundcloud_cover(detail::pick_thumbnail(entry), cover_size);
        item.source    = "soundcloud";
        item.score     = 0;

        if (item.title.empty() || item.url.empty()) {
            continue;
        }

        results.push_back(std::move(item));
    }

    return results;
}

inline std::vector<SearchResult> search_deezer(
    const std::string& query,
    int limit = 10,
    int cover_size = default_cover_size) {

    std::vector<SearchResult> results;
    if (query.empty() || limit <= 0) {
        return results;
    }

    const std::string url =
        "https://api.deezer.com/search/track?q=" + url_encode(query) +
        "&limit=" + std::to_string(limit);

    const std::string body = detail::http_get_or_throw("Deezer", url);
    const json root = parse_json(body, "Deezer");

    if (root.contains("error") && root["error"].is_object()) {
        throw std::runtime_error("Deezer API error: " + safe_string(root["error"], "message"));
    }

    if (!root.contains("data") || !root["data"].is_array()) {
        return results;
    }

    for (const auto& track : root["data"]) {
        if (!track.is_object()) {
            continue;
        }

        SearchResult item;
        if (track.contains("id") && track["id"].is_number_integer()) {
            item.id = std::to_string(track["id"].get<long long>());
        }
        item.title  = safe_string(track, "title");
        item.url    = safe_string(track, "link");
        item.source = "deezer";

        if (track.contains("artist") && track["artist"].is_object()) {
            item.artist = safe_string(track["artist"], "name");
        }

        if (track.contains("album") && track["album"].is_object()) {
            item.cover_url = detail::pick_deezer_cover(track["album"], cover_size);
        }

        if (track.contains("rank") && track["rank"].is_number_integer()) {
            item.score = track["rank"].get<int>();
        }

        if (!item.title.empty()) {
            results.push_back(std::move(item));
        }
    }

    return results;
}

inline std::vector<SearchResult> search_musicbrainz(
    const std::string& query,
    int limit = 5,
    int cover_size = default_cover_size,
    const std::string& user_agent = "MesaSourcePlugin/0.1.0 ( contact@example.com )",
    int max_retries = 3) {

    std::vector<SearchResult> results;
    if (query.empty() || limit <= 0) {
        return results;
    }

    const std::string url =
        "https://musicbrainz.org/ws/2/recording/?query=" + url_encode(query) +
        "&limit=" + std::to_string(limit) + "&fmt=json";

    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(musicbrainz_deadline_ms);
    const int total_attempts = std::max(1, max_retries + 1);

    detail::HttpResponse response;
    bool succeeded = false;
    bool deadline_hit = false;

    for (int attempt = 0; attempt < total_attempts; ++attempt) {
        detail::wait_musicbrainz_rate_limit();

        if (std::chrono::steady_clock::now() >= deadline) {
            deadline_hit = true;
            break;
        }

        response = detail::http_get(url, http_timeout_ms, user_agent);

        if (response.curl_code == CURLE_OK && response.http_code == 200) {
            succeeded = true;
            break;
        }

        const bool retryable_http = (response.http_code == 503 || response.http_code == 429 ||
                                     response.http_code == 502 || response.http_code == 504);
        const bool retryable_curl = (response.curl_code == CURLE_OPERATION_TIMEDOUT ||
                                     response.curl_code == CURLE_COULDNT_CONNECT ||
                                     response.curl_code == CURLE_GOT_NOTHING);

        if ((retryable_http || retryable_curl) && attempt + 1 < total_attempts) {
            const int base_delay_ms = 1500 * (1 << attempt);
            const int jitter_ms = (attempt * 73) % 251;
            const auto delay = std::chrono::milliseconds(base_delay_ms + jitter_ms);
            if (std::chrono::steady_clock::now() + delay >= deadline) {
                deadline_hit = true;
                break;
            }
            std::this_thread::sleep_for(delay);
            continue;
        }

        break;
    }

    if (!succeeded) {
        if (deadline_hit) {
            throw std::runtime_error("MusicBrainz request gave up: time budget exhausted (" +
                                     detail::describe_http_failure("last", response) + ")");
        }
        throw std::runtime_error(detail::describe_http_failure("MusicBrainz", response));
    }

    const json root = parse_json(response.body, "MusicBrainz");
    if (!root.contains("recordings") || !root["recordings"].is_array()) {
        return results;
    }

    for (const auto& rec : root["recordings"]) {
        if (!rec.is_object()) {
            continue;
        }

        SearchResult item;
        item.id     = safe_string(rec, "id");
        item.title  = safe_string(rec, "title");
        item.score  = rec.contains("score") && rec["score"].is_number_integer()
                        ? rec["score"].get<int>()
                        : 0;
        item.url    = item.id.empty() ? "" : ("https://musicbrainz.org/recording/" + item.id);
        item.source = "musicbrainz";

        if (rec.contains("artist-credit") && rec["artist-credit"].is_array()) {
            for (const auto& credit : rec["artist-credit"]) {
                item.artist += safe_string(credit, "name");
                item.artist += safe_string(credit, "joinphrase");
            }
        }

        if (rec.contains("releases") && rec["releases"].is_array() && !rec["releases"].empty()) {
            item.cover_url = detail::musicbrainz_cover(safe_string(rec["releases"][0], "id"), cover_size);
        }

        results.push_back(std::move(item));
    }

    return results;
}

inline void rank_search_results(std::vector<SearchResult>& results, const std::string& query) {
    for (auto& item : results) {
        const double s = ms::detail::compute_match_score(item, query);
        item.score = static_cast<int>(std::round(s * 100.0));
    }

    std::stable_sort(results.begin(), results.end(), [](const SearchResult& a, const SearchResult& b) {
        return a.score > b.score;
    });
}

inline SearchResponse search_with_status(
    const std::string& query,
    int limit_per_source = 10,
    int cover_size = default_cover_size) {

    SearchResponse response;
    if (query.empty() || limit_per_source <= 0) {
        return response;
    }

    std::vector<std::future<detail::SourceOutcome>> futures;
    futures.reserve(5);

    futures.push_back(detail::launch_source("soundcloud", [query, limit_per_source, cover_size]() {
        return ms::search_soundcloud(query, limit_per_source, cover_size);
    }));
    futures.push_back(detail::launch_source("youtube", [query, limit_per_source, cover_size]() {
        return ms::search_youtube(query, limit_per_source, cover_size);
    }));
    futures.push_back(detail::launch_source("deezer", [query, limit_per_source, cover_size]() {
        return ms::search_deezer(query, limit_per_source, cover_size);
    }));
    futures.push_back(detail::launch_source("itunes", [query, limit_per_source, cover_size]() {
        return ms::search_itunes(query, limit_per_source, cover_size);
    }));
    futures.push_back(detail::launch_source("musicbrainz", [query, limit_per_source, cover_size]() {
        return ms::search_musicbrainz(query, limit_per_source, cover_size);
    }));

    std::vector<SearchResult> combined;

    for (auto& fut : futures) {
        detail::SourceOutcome outcome = fut.get();

        if (!outcome.status.ok) {
            std::cerr << outcome.status.source << " search failed: " << outcome.status.error << "\n";
        }

        combined.insert(combined.end(),
                        std::make_move_iterator(outcome.results.begin()),
                        std::make_move_iterator(outcome.results.end()));
        response.sources.push_back(std::move(outcome.status));
    }

    response.results = ms::filter_complete_results(combined);
    ms::unify_covers(response.results);
    ms::rank_search_results(response.results, query);
    return response;
}

inline std::vector<SearchResult> search(
    const std::string& query,
    int limit_per_source = 10,
    int cover_size = default_cover_size) {

    return search_with_status(query, limit_per_source, cover_size).results;
}

}
