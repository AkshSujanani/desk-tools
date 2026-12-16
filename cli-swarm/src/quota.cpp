#include "quota.hpp"

#include <algorithm>
#include <fstream>

fs::path codex_home() {
    const char *set = getenv("CODEX_HOME"), *home = getenv("HOME");
    return set && *set ? fs::path(set) : fs::path(home ? home : "/") / ".codex";
}

// Codex exec omits rate limits from its normal JSON output. Look for the
// newest account snapshot in recent session tails, including resumed threads.
Json codex_quota() {
    using File = std::pair<fs::file_time_type, fs::path>;
    std::vector<File> files;
    std::error_code ec;
    fs::recursive_directory_iterator it(codex_home() / "sessions", fs::directory_options::skip_permission_denied, ec);
    for (; !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (it->path().extension() != ".jsonl" || !it->is_regular_file(ec)) continue;
        auto time = it->last_write_time(ec);
        if (!ec) files.emplace_back(time, it->path());
    }
    size_t count = std::min<size_t>(8, files.size());
    std::partial_sort(files.begin(), files.begin() + count, files.end(), std::greater<File>());
    Json best;
    std::string latest;
    for (size_t i = 0; i < count; ++i) {
        std::ifstream in(files[i].second, std::ios::ate | std::ios::binary);
        if (!in) continue;
        in.seekg(std::max<std::streamoff>(0, std::streamoff(in.tellg()) - 512 * 1024));
        for (std::string line; std::getline(in, line);) {
            if (line.find("\"rate_limits\"") == line.npos) continue;
            Json event;
            try { event = Json::parse(line); } catch (const std::exception &) { continue; }
            const Json &p = event["payload"], &limits = p["rate_limits"];
            if (p["type"].str() != "token_count" || limits["limit_id"].str("codex") != "codex") continue;
            std::string stamp = event["timestamp"].str();
            if (stamp < latest || (stamp.empty() && i && !best.is_null())) continue;
            Json windows;
            for (auto key : {"primary", "secondary"}) {
                const Json &w = limits[key];
                double used = w["used_percent"].num(-1);
                double minutes = w["window_minutes"].num(key == std::string("primary") ? 300 : 10080);
                if (used < 0 || used > 100 || (minutes != 300 && minutes != 10080)) continue;
                windows.set(minutes == 300 ? "five_hour" : "seven_day",
                            Json::object().set("utilization", used / 100).set("resets_at", w["resets_at"]));
            }
            if (!windows.is_null()) { best = windows; latest = stamp; }
        }
    }
    return best;
}
