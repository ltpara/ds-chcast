#include "display_layout.h"

#include <shlobj.h>

#include <algorithm>
#include <charconv>
#include <fstream>
#include <tuple>
#include <vector>

namespace chast {
namespace {

struct Entry {
    std::string peer;
    uint32_t display = 0;
    RECT bounds{};
};

struct LocalLayout {
    std::vector<LocalDisplayArea> areas;
    std::vector<RECT> work_areas;
};

BOOL CALLBACK collect_local_monitor(HMONITOR monitor, HDC, LPRECT, LPARAM data) {
    auto* layout = reinterpret_cast<LocalLayout*>(data);
    MONITORINFO info{};
    info.cbSize = sizeof(info);
    if (!GetMonitorInfoW(monitor, &info)) return TRUE;
    layout->areas.push_back({info.rcMonitor, info.rcWork,
                            (info.dwFlags & MONITORINFOF_PRIMARY) != 0});
    layout->work_areas.push_back(info.rcWork);
    return TRUE;
}

bool valid_bounds(const RECT& bounds) {
    const long long width = static_cast<long long>(bounds.right) - bounds.left;
    const long long height = static_cast<long long>(bounds.bottom) - bounds.top;
    return width >= kMinDisplayWindowWidth && height >= kMinDisplayWindowHeight &&
           width <= 16384 && height <= 16384 &&
           bounds.left >= -32768 && bounds.left <= 32768 &&
           bounds.top >= -32768 && bounds.top <= 32768;
}

std::string encode_peer(const std::string& peer) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string encoded;
    encoded.reserve(peer.size() * 2);
    for (const char raw : peer) {
        const unsigned char value = static_cast<unsigned char>(raw);
        encoded.push_back(kHex[value >> 4]);
        encoded.push_back(kHex[value & 0x0f]);
    }
    return encoded;
}

bool parse_int(const std::string& text, long long* value) {
    if (text.empty()) return false;
    const char* begin = text.data();
    const char* end = begin + text.size();
    const auto result = std::from_chars(begin, end, *value);
    return result.ec == std::errc() && result.ptr == end;
}

std::vector<Entry> read_entries(const std::filesystem::path& file) {
    std::vector<Entry> entries;
    if (file.empty()) return entries;
    std::error_code code;
    if (!std::filesystem::is_regular_file(file, code)) return entries;
    std::ifstream input(file, std::ios::binary);
    std::string line;
    while (std::getline(input, line)) {
        if (line.size() > 2048) continue;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        std::vector<std::string> fields;
        size_t start = 0;
        while (true) {
            const size_t tab = line.find('\t', start);
            if (tab == std::string::npos) {
                fields.push_back(line.substr(start));
                break;
            }
            fields.push_back(line.substr(start, tab - start));
            start = tab + 1;
            if (fields.size() > 6) break;
        }
        if (fields.size() != 6 || fields[0].empty() || fields[0].size() > 512) {
            continue;
        }
        long long display = 0, left = 0, top = 0, width = 0, height = 0;
        if (!parse_int(fields[1], &display) || display < 0 ||
            display > UINT32_MAX ||
            !parse_int(fields[2], &left) || !parse_int(fields[3], &top) ||
            !parse_int(fields[4], &width) || !parse_int(fields[5], &height)) {
            continue;
        }
        if (left < INT32_MIN || left > INT32_MAX || top < INT32_MIN ||
            top > INT32_MAX || width < INT32_MIN || width > INT32_MAX ||
            height < INT32_MIN || height > INT32_MAX) {
            continue;
        }
        Entry entry;
        entry.peer = fields[0];
        entry.display = static_cast<uint32_t>(display);
        entry.bounds = RECT{static_cast<LONG>(left), static_cast<LONG>(top),
                            static_cast<LONG>(left + width),
                            static_cast<LONG>(top + height)};
        if (!valid_bounds(entry.bounds)) continue;
        entries.push_back(std::move(entry));
        if (entries.size() >= kMaxDisplayLayoutEntries) break;
    }
    return entries;
}

void write_entries(const std::filesystem::path& file,
                   const std::vector<Entry>& entries) {
    if (file.empty()) return;
    std::error_code code;
    std::filesystem::create_directories(file.parent_path(), code);
    if (code) return;
    std::ofstream output(file, std::ios::binary | std::ios::trunc);
    if (!output) return;
    for (const Entry& entry : entries) {
        const long long width =
            static_cast<long long>(entry.bounds.right) - entry.bounds.left;
        const long long height =
            static_cast<long long>(entry.bounds.bottom) - entry.bounds.top;
        output << entry.peer << '\t' << entry.display << '\t'
               << entry.bounds.left << '\t' << entry.bounds.top << '\t'
               << width << '\t' << height << '\n';
    }
}

}  // namespace

std::optional<RECT> FitDisplayBoundsToWorkAreas(
    const RECT& preferred, const std::vector<RECT>& work_areas) {
    const long long width = static_cast<long long>(preferred.right) - preferred.left;
    const long long height = static_cast<long long>(preferred.bottom) - preferred.top;
    if (width <= 0 || height <= 0) return std::nullopt;
    if (HasUsableDisplayIntersection(preferred, work_areas)) return preferred;

    std::optional<RECT> best;
    long double best_overlap = -1, best_distance = 0;
    for (const RECT& work : work_areas) {
        const long long work_width = static_cast<long long>(work.right) - work.left;
        const long long work_height = static_cast<long long>(work.bottom) - work.top;
        if (work_width < kMinDisplayWindowWidth || work_height < kMinDisplayWindowHeight) continue;
        const long long fitted_width = std::clamp(width, static_cast<long long>(kMinDisplayWindowWidth), work_width);
        const long long fitted_height = std::clamp(height, static_cast<long long>(kMinDisplayWindowHeight), work_height);
        const long long left = std::clamp(static_cast<long long>(preferred.left),
                                         static_cast<long long>(work.left), work.right - fitted_width);
        const long long top = std::clamp(static_cast<long long>(preferred.top),
                                        static_cast<long long>(work.top), work.bottom - fitted_height);
        const RECT candidate{static_cast<LONG>(left), static_cast<LONG>(top),
                             static_cast<LONG>(left + fitted_width), static_cast<LONG>(top + fitted_height)};
        const long long overlap_width = std::max(0LL,
            static_cast<long long>(std::min(preferred.right, work.right)) - std::max(preferred.left, work.left));
        const long long overlap_height = std::max(0LL,
            static_cast<long long>(std::min(preferred.bottom, work.bottom)) - std::max(preferred.top, work.top));
        const long double overlap = static_cast<long double>(overlap_width) * overlap_height;
        const long double dx = static_cast<long double>(left) - preferred.left;
        const long double dy = static_cast<long double>(top) - preferred.top;
        const long double distance = dx * dx + dy * dy;
        // Prefer the screen containing most of the old window, then the least
        // movement. Coordinate ordering makes exact ties independent of the
        // monitor enumeration order.
        if (!best || overlap > best_overlap ||
            (overlap == best_overlap && (distance < best_distance ||
             (distance == best_distance &&
              std::tie(candidate.left, candidate.top, candidate.right, candidate.bottom) <
              std::tie(best->left, best->top, best->right, best->bottom))))) {
            best = candidate;
            best_overlap = overlap;
            best_distance = distance;
        }
    }
    return best;
}

std::optional<RECT> AutoDisplayBoundsForLayout(
    const RECT& remote_display, const RECT& remote_desktop,
    uint32_t remote_display_count, const std::vector<LocalDisplayArea>& layout) {
    std::optional<RECT> desktop;
    std::optional<RECT> primary;
    std::vector<RECT> works;
    for (const auto& area : layout) {
        if (area.monitor.right <= area.monitor.left || area.monitor.bottom <= area.monitor.top ||
            area.work.left < area.monitor.left || area.work.top < area.monitor.top ||
            area.work.right > area.monitor.right || area.work.bottom > area.monitor.bottom ||
            static_cast<long long>(area.work.right) - area.work.left < kMinDisplayWindowWidth ||
            static_cast<long long>(area.work.bottom) - area.work.top < kMinDisplayWindowHeight) continue;
        if (!desktop) desktop = area.monitor;
        desktop->left = std::min(desktop->left, area.monitor.left);
        desktop->top = std::min(desktop->top, area.monitor.top);
        desktop->right = std::max(desktop->right, area.monitor.right);
        desktop->bottom = std::max(desktop->bottom, area.monitor.bottom);
        if (area.primary) primary = area.work;
        works.push_back(area.work);
    }
    if (!desktop) return std::nullopt;
    if (remote_display_count <= 1 && primary) desktop = *primary;
    const auto mapped = MapRemoteDisplayBounds(remote_display, remote_desktop, *desktop);
    return mapped ? FitDisplayBoundsToWorkAreas(*mapped, works) : std::nullopt;
}

std::optional<RECT> RecoverDisplayBounds(const RECT& preferred) {
    LocalLayout layout;
    if (!EnumDisplayMonitors(nullptr, nullptr, collect_local_monitor,
                             reinterpret_cast<LPARAM>(&layout))) return std::nullopt;
    return FitDisplayBoundsToWorkAreas(preferred, layout.work_areas);
}

std::filesystem::path DisplayLayoutPath() {
    PWSTR raw = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, KF_FLAG_CREATE,
                                    nullptr, &raw))) {
        return {};
    }
    const std::filesystem::path path(raw);
    CoTaskMemFree(raw);
    return path / L"chast" / L"display-windows.tsv";
}

std::optional<RECT> AutoDisplayBounds(const RECT& remote_display,
                                     const RECT& remote_desktop,
                                     uint32_t remote_display_count) {
    LocalLayout layout;
    if (!EnumDisplayMonitors(nullptr, nullptr, collect_local_monitor,
                             reinterpret_cast<LPARAM>(&layout)) ||
        layout.areas.empty()) {
        return std::nullopt;
    }

    const auto mapped =
        AutoDisplayBoundsForLayout(remote_display, remote_desktop, remote_display_count, layout.areas);
    if (!mapped || !valid_bounds(*mapped)) return std::nullopt;
    return mapped;
}

bool DisplayBoundsHaveUsableVisibility(const RECT& bounds) {
    LocalLayout layout;
    if (!EnumDisplayMonitors(nullptr, nullptr, collect_local_monitor,
                             reinterpret_cast<LPARAM>(&layout))) {
        return false;
    }
    return HasUsableDisplayIntersection(bounds, layout.work_areas);
}

std::optional<RECT> LoadDisplayBounds(const std::filesystem::path& file,
                                      const std::string& peer_id,
                                      uint32_t display_index) {
    const std::string peer = encode_peer(peer_id);
    std::optional<RECT> found;
    for (const Entry& entry : read_entries(file)) {
        if (entry.peer == peer && entry.display == display_index) {
            found = entry.bounds;
        }
    }
    return found ? RecoverDisplayBounds(*found) : std::nullopt;
}

void SaveDisplayBounds(const std::filesystem::path& file,
                       const std::string& peer_id, uint32_t display_index,
                       const RECT& bounds) {
    if (file.empty() || !valid_bounds(bounds) || !DisplayBoundsVisible(bounds)) {
        return;
    }
    const std::string peer = encode_peer(peer_id);
    std::vector<Entry> entries = read_entries(file);
    entries.erase(std::remove_if(entries.begin(), entries.end(),
                                 [&](const Entry& entry) {
                                     return entry.peer == peer &&
                                            entry.display == display_index;
                                 }),
                  entries.end());
    while (entries.size() >= kMaxDisplayLayoutEntries) {
        entries.erase(entries.begin());
    }
    entries.push_back(Entry{peer, display_index, bounds});
    write_entries(file, entries);
}

bool DisplayBoundsVisible(const RECT& bounds) {
    return DisplayBoundsHaveUsableVisibility(bounds);
}

}  // namespace chast
