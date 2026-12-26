#include "mortalsc/markers.h"
#include "mortalsc/app_paths.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <sstream>

namespace mortalsc {

namespace {

std::string CurrentIsoTimestamp() {
    std::time_t now = std::time(nullptr);
    std::tm tmVal{};
    localtime_s(&tmVal, &now);
    char buf[64];
    std::snprintf(
        buf,
        sizeof(buf),
        "%04d-%02d-%02dT%02d:%02d:%02d",
        tmVal.tm_year + 1900,
        tmVal.tm_mon + 1,
        tmVal.tm_mday,
        tmVal.tm_hour,
        tmVal.tm_min,
        tmVal.tm_sec);
    return std::string(buf);
}

std::string EscapeJson(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '\"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    return out;
}

bool ExtractStringField(const std::string& obj, const std::string& key, std::string& out) {
    const std::string needle = "\"" + key + "\"";
    size_t pos = obj.find(needle);
    if (pos == std::string::npos) return false;
    pos = obj.find(':', pos + needle.size());
    if (pos == std::string::npos) return false;
    ++pos;
    while (pos < obj.size() && std::isspace(static_cast<unsigned char>(obj[pos]))) ++pos;
    if (pos >= obj.size() || obj[pos] != '\"') return false;
    ++pos;
    std::string val;
    while (pos < obj.size()) {
        char c = obj[pos++];
        if (c == '\"') {
            out = std::move(val);
            return true;
        }
        if (c == '\\' && pos < obj.size()) {
            char esc = obj[pos++];
            switch (esc) {
                case '\"': val.push_back('\"'); break;
                case '\\': val.push_back('\\'); break;
                case 'n':  val.push_back('\n'); break;
                case 'r':  val.push_back('\r'); break;
                case 't':  val.push_back('\t'); break;
                default:   val.push_back(esc); break;
            }
        } else {
            val.push_back(c);
        }
    }
    return false;
}

bool ExtractNumberField(const std::string& obj, const std::string& key, double& out) {
    const std::string needle = "\"" + key + "\"";
    size_t pos = obj.find(needle);
    if (pos == std::string::npos) return false;
    pos = obj.find(':', pos + needle.size());
    if (pos == std::string::npos) return false;
    ++pos;
    while (pos < obj.size() && std::isspace(static_cast<unsigned char>(obj[pos]))) ++pos;
    size_t start = pos;
    while (pos < obj.size() && (std::isdigit(static_cast<unsigned char>(obj[pos])) || obj[pos] == '-' ||
                                obj[pos] == '.' || obj[pos] == '+' || obj[pos] == 'e' || obj[pos] == 'E')) {
        ++pos;
    }
    if (pos == start) return false;
    try {
        out = std::stod(obj.substr(start, pos - start));
        return true;
    } catch (...) {
        return false;
    }
}

} // namespace

std::string BuildMarkersSidecarPath(const std::string& mp4PathUtf8) {
    std::filesystem::path p = PathFromUtf8(mp4PathUtf8);
    std::filesystem::path dir = p.parent_path();
    std::wstring stem = p.stem().wstring();
    std::filesystem::path sidecar = dir / (stem + L".markers.json");
    return PathToUtf8(sidecar);
}

void MarkerSession::Reset(const std::string& recordingFileUtf8) {
    std::lock_guard<std::mutex> lk(mutex_);
    recordingFileUtf8_ = recordingFileUtf8;
    sessionCreatedIso_ = CurrentIsoTimestamp();
    markers_.clear();
}

RecordingMarker MarkerSession::AddMarker(double activeTimestampSec, const std::string& label) {
    std::lock_guard<std::mutex> lk(mutex_);
    const double clampedSec = std::max(0.0, activeTimestampSec);
    const int64_t ms = static_cast<int64_t>(std::llround(clampedSec * 1000.0));

    RecordingMarker marker{};
    marker.index = static_cast<uint32_t>(markers_.size() + 1);
    marker.timestampMs = ms;
    marker.timestampSec = static_cast<double>(ms) / 1000.0;
    marker.createdAtIso = CurrentIsoTimestamp();
    marker.label = label.empty() ? ("标记 #" + std::to_string(marker.index)) : label;
    markers_.push_back(marker);
    return marker;
}

std::vector<RecordingMarker> MarkerSession::GetMarkers() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return markers_;
}

size_t MarkerSession::Count() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return markers_.size();
}

std::string MarkerSession::RecordingFile() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return recordingFileUtf8_;
}

ErrorInfo MarkerSession::SaveSidecar(const std::string& mp4PathUtf8, bool writeWhenEmpty) const {
    std::vector<RecordingMarker> snapshot;
    std::string createdAt;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        snapshot = markers_;
        createdAt = sessionCreatedIso_.empty() ? CurrentIsoTimestamp() : sessionCreatedIso_;
    }

    if (snapshot.empty() && !writeWhenEmpty) {
        return ErrorInfo::Success();
    }

    const std::string sidecarPathUtf8 = BuildMarkersSidecarPath(mp4PathUtf8);
    const std::filesystem::path sidecarPath = PathFromUtf8(sidecarPathUtf8);
    if (sidecarPath.has_parent_path()) {
        ErrorInfo dirErr = EnsureDirectoryExists(PathToUtf8(sidecarPath.parent_path()));
        if (!dirErr.Ok()) {
            return dirErr;
        }
    }

    const std::string fileNameOnly = PathToUtf8(PathFromUtf8(mp4PathUtf8).filename());

    std::ostringstream oss;
    oss << std::fixed << std::setprecision(3);
    oss << "{\n";
    oss << "  \"version\": 1,\n";
    oss << "  \"recordingFile\": \"" << EscapeJson(fileNameOnly) << "\",\n";
    oss << "  \"recordingPath\": \"" << EscapeJson(mp4PathUtf8) << "\",\n";
    oss << "  \"createdAt\": \"" << EscapeJson(createdAt) << "\",\n";
    oss << "  \"markers\": [\n";
    for (size_t i = 0; i < snapshot.size(); ++i) {
        const auto& m = snapshot[i];
        oss << "    {\n";
        oss << "      \"index\": " << m.index << ",\n";
        oss << "      \"timestampSec\": " << m.timestampSec << ",\n";
        oss << "      \"timestampMs\": " << m.timestampMs << ",\n";
        oss << "      \"createdAt\": \"" << EscapeJson(m.createdAtIso) << "\",\n";
        oss << "      \"label\": \"" << EscapeJson(m.label) << "\"\n";
        oss << "    }" << ((i + 1 < snapshot.size()) ? "," : "") << "\n";
    }
    oss << "  ]\n";
    oss << "}\n";

    std::ofstream ofs(sidecarPath, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) {
        return ErrorInfo::Make(ErrorCode::IoError, "Failed to write markers sidecar: " + sidecarPathUtf8);
    }
    const std::string content = oss.str();
    ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
    ofs.flush();
    if (!ofs.good()) {
        return ErrorInfo::Make(ErrorCode::IoError, "I/O error writing markers sidecar: " + sidecarPathUtf8);
    }
    return ErrorInfo::Success();
}

Result<std::vector<RecordingMarker>> MarkerSession::LoadSidecar(const std::string& markersPathUtf8) {
    const std::filesystem::path filePath = PathFromUtf8(markersPathUtf8);
    std::ifstream ifs(filePath, std::ios::binary);
    if (!ifs.is_open()) {
        return Result<std::vector<RecordingMarker>>::Failure(ErrorCode::IoError, "Failed to open markers file: " + markersPathUtf8);
    }
    std::ostringstream buf;
    buf << ifs.rdbuf();
    const std::string text = buf.str();

    size_t arrPos = text.find("\"markers\"");
    if (arrPos == std::string::npos) {
        return Result<std::vector<RecordingMarker>>::Success({});
    }
    arrPos = text.find('[', arrPos);
    if (arrPos == std::string::npos) {
        return Result<std::vector<RecordingMarker>>::Success({});
    }

    std::vector<RecordingMarker> out;
    size_t pos = arrPos + 1;
    while (pos < text.size()) {
        size_t objStart = text.find('{', pos);
        size_t arrEnd = text.find(']', pos);
        if (objStart == std::string::npos || (arrEnd != std::string::npos && arrEnd < objStart)) {
            break;
        }
        // Find matching closing brace while skipping string literals
        size_t p = objStart + 1;
        bool inStr = false;
        while (p < text.size()) {
            char c = text[p];
            if (inStr) {
                if (c == '\\' && p + 1 < text.size()) {
                    p += 2;
                    continue;
                }
                if (c == '\"') inStr = false;
            } else {
                if (c == '\"') inStr = true;
                else if (c == '}') break;
            }
            ++p;
        }
        if (p >= text.size()) break;

        const std::string obj = text.substr(objStart, p - objStart + 1);
        RecordingMarker m{};
        double numVal = 0.0;
        if (ExtractNumberField(obj, "index", numVal)) {
            m.index = static_cast<uint32_t>(std::llround(numVal));
        }
        if (ExtractNumberField(obj, "timestampSec", numVal)) {
            m.timestampSec = numVal;
        }
        if (ExtractNumberField(obj, "timestampMs", numVal)) {
            m.timestampMs = static_cast<int64_t>(std::llround(numVal));
        }
        ExtractStringField(obj, "createdAt", m.createdAtIso);
        ExtractStringField(obj, "label", m.label);
        out.push_back(std::move(m));
        pos = p + 1;
    }

    return Result<std::vector<RecordingMarker>>::Success(std::move(out));
}

Result<std::vector<RecordingMarker>> LoadSortedMarkersForVideo(const std::string& mp4PathUtf8) {
    if (mp4PathUtf8.empty()) {
        return Result<std::vector<RecordingMarker>>::Success({});
    }
    const std::string sidecarPath = BuildMarkersSidecarPath(mp4PathUtf8);
    std::error_code ec;
    if (!std::filesystem::exists(PathFromUtf8(sidecarPath), ec)) {
        return Result<std::vector<RecordingMarker>>::Success({});
    }
    auto loaded = MarkerSession::LoadSidecar(sidecarPath);
    if (!loaded.Ok()) {
        return loaded;
    }
    auto& markers = loaded.value;
    std::stable_sort(markers.begin(), markers.end(), [](const RecordingMarker& a, const RecordingMarker& b) {
        if (a.timestampSec != b.timestampSec) {
            return a.timestampSec < b.timestampSec;
        }
        return a.index < b.index;
    });
    return loaded;
}

bool IsMarkerInRange(
    const RecordingMarker& marker,
    double startSeconds,
    double endSeconds) noexcept
{
    constexpr double kEps = 1e-6;
    if (!std::isfinite(marker.timestampSec) || !std::isfinite(startSeconds) || !std::isfinite(endSeconds)) {
        return false;
    }
    if (endSeconds < startSeconds) {
        return false;
    }
    return marker.timestampSec + kEps >= startSeconds && marker.timestampSec - kEps <= endSeconds;
}

std::vector<RecordingMarker> FilterMarkersInRange(
    const std::vector<RecordingMarker>& markers,
    double startSeconds,
    double endSeconds)
{
    std::vector<RecordingMarker> out;
    for (const auto& m : markers) {
        if (IsMarkerInRange(m, startSeconds, endSeconds)) {
            out.push_back(m);
        }
    }
    return out;
}

MarkerClipSegment ComputeSegmentFromMarker(
    const std::vector<RecordingMarker>& sortedMarkers,
    size_t markerIndex,
    double sourceDurationSeconds,
    double fallbackSpanSeconds) noexcept
{
    MarkerClipSegment seg{};
    if (markerIndex >= sortedMarkers.size() || !std::isfinite(sourceDurationSeconds) || sourceDurationSeconds <= 0.0) {
        return seg;
    }
    const double start = std::clamp(sortedMarkers[markerIndex].timestampSec, 0.0, sourceDurationSeconds);
    double end = sourceDurationSeconds;
    if (markerIndex + 1 < sortedMarkers.size()) {
        end = std::clamp(sortedMarkers[markerIndex + 1].timestampSec, start, sourceDurationSeconds);
    } else if (std::isfinite(fallbackSpanSeconds) && fallbackSpanSeconds > 0.0) {
        end = std::min(sourceDurationSeconds, start + fallbackSpanSeconds);
    }
    seg.startSeconds = start;
    seg.endSeconds = end;
    seg.valid = (end > start);
    return seg;
}

} // namespace mortalsc
