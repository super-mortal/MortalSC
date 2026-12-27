#include "mortalsc/mp4_duration.h"

#include "mortalsc/app_paths.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <vector>

namespace mortalsc {

namespace {

constexpr uint64_t kMaxMoovBytes = 64ull * 1024ull * 1024ull;

uint32_t ReadBe32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

uint64_t ReadBe64(const uint8_t* p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v = (v << 8) | p[i];
    return v;
}

void WriteBe32(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>((v >> 24) & 0xFF);
    p[1] = static_cast<uint8_t>((v >> 16) & 0xFF);
    p[2] = static_cast<uint8_t>((v >> 8) & 0xFF);
    p[3] = static_cast<uint8_t>(v & 0xFF);
}

void WriteBe64(uint8_t* p, uint64_t v) {
    for (int i = 7; i >= 0; --i) {
        p[i] = static_cast<uint8_t>(v & 0xFF);
        v >>= 8;
    }
}

struct BoxRef {
    uint64_t relStart = 0;
    uint64_t payloadRel = 0;
    uint64_t headerSize = 0;
    uint64_t size = 0;
    uint64_t payloadSize = 0;
    char type[4]{};
};

bool IterateBoxes(
    const uint8_t* data,
    uint64_t size,
    uint64_t start,
    uint64_t end,
    const std::function<bool(const BoxRef&)>& cb)
{
    uint64_t pos = start;
    while (pos + 8 <= end && pos + 8 <= size) {
        BoxRef b{};
        b.relStart = pos;
        uint64_t boxSize = ReadBe32(data + pos);
        std::memcpy(b.type, data + pos + 4, 4);
        b.headerSize = 8;
        if (boxSize == 1) {
            if (pos + 16 > end || pos + 16 > size) return false;
            boxSize = ReadBe64(data + pos + 8);
            b.headerSize = 16;
        } else if (boxSize == 0) {
            boxSize = end - pos;
        }
        if (boxSize < b.headerSize || boxSize > end - pos) return false;
        b.size = boxSize;
        b.payloadRel = pos + b.headerSize;
        b.payloadSize = boxSize - b.headerSize;
        if (!cb(b)) return false;
        pos += boxSize;
    }
    return true;
}

struct ParsedMvhd {
    bool present = false;
    uint64_t fieldRel = 0;
    bool wide = false;
    uint32_t timescale = 0;
    uint64_t duration = 0;
};
struct ParsedTkhd {
    bool present = false;
    uint64_t fieldRel = 0;
    bool wide = false;
    uint64_t duration = 0;
};
struct ParsedMdhd {
    bool present = false;
    uint64_t fieldRel = 0;
    bool wide = false;
    uint32_t timescale = 0;
    uint64_t duration = 0;
};
struct ParsedMehd {
    bool present = false;
    uint64_t fieldRel = 0;
    bool wide = false;
    uint64_t duration = 0;
};
struct ParsedTrack {
    ParsedTkhd tkhd;
    ParsedMdhd mdhd;
};
struct ParsedMoov {
    ParsedMvhd mvhd;
    ParsedMehd mehd;
    std::vector<ParsedTrack> tracks;
};

bool ParseMoovBuffer(const uint8_t* data, size_t size, ParsedMoov& out) {
    if (size < 8 || std::memcmp(data + 4, "moov", 4) != 0) return false;
    uint64_t payloadStart = 8;
    if (ReadBe32(data) == 1) {
        if (size < 16) return false;
        payloadStart = 16;
    }
    bool ok = true;
    ok = IterateBoxes(data, size, payloadStart, size, [&](const BoxRef& b) {
        if (std::memcmp(b.type, "mvhd", 4) == 0) {
            const uint8_t* p = data + b.payloadRel;
            if (b.payloadSize < 20) return false;
            const uint8_t version = p[0];
            if (version == 1) {
                if (b.payloadSize < 32) return false;
                out.mvhd.timescale = ReadBe32(p + 20);
                out.mvhd.duration = ReadBe64(p + 24);
                out.mvhd.fieldRel = b.payloadRel + 24;
                out.mvhd.wide = true;
            } else {
                out.mvhd.timescale = ReadBe32(p + 12);
                out.mvhd.duration = ReadBe32(p + 16);
                out.mvhd.fieldRel = b.payloadRel + 16;
                out.mvhd.wide = false;
            }
            out.mvhd.present = true;
        } else if (std::memcmp(b.type, "trak", 4) == 0) {
            ParsedTrack track{};
            bool trackOk = IterateBoxes(data, size, b.payloadRel, b.payloadRel + b.payloadSize, [&](const BoxRef& tb) {
                if (std::memcmp(tb.type, "tkhd", 4) == 0) {
                    const uint8_t* p = data + tb.payloadRel;
                    if (tb.payloadSize < 4) return false;
                    const uint8_t version = p[0];
                    if (version == 1) {
                        if (tb.payloadSize < 36) return false;
                        track.tkhd.duration = ReadBe64(p + 28);
                        track.tkhd.fieldRel = tb.payloadRel + 28;
                        track.tkhd.wide = true;
                    } else {
                        if (tb.payloadSize < 24) return false;
                        track.tkhd.duration = ReadBe32(p + 20);
                        track.tkhd.fieldRel = tb.payloadRel + 20;
                        track.tkhd.wide = false;
                    }
                    track.tkhd.present = true;
                } else if (std::memcmp(tb.type, "mdia", 4) == 0) {
                    bool mdiaOk = IterateBoxes(data, size, tb.payloadRel, tb.payloadRel + tb.payloadSize, [&](const BoxRef& mb) {
                        if (std::memcmp(mb.type, "mdhd", 4) != 0) return true;
                        const uint8_t* p = data + mb.payloadRel;
                        if (mb.payloadSize < 4) return false;
                        const uint8_t version = p[0];
                        if (version == 1) {
                            if (mb.payloadSize < 32) return false;
                            track.mdhd.timescale = ReadBe32(p + 20);
                            track.mdhd.duration = ReadBe64(p + 24);
                            track.mdhd.fieldRel = mb.payloadRel + 24;
                            track.mdhd.wide = true;
                        } else {
                            if (mb.payloadSize < 20) return false;
                            track.mdhd.timescale = ReadBe32(p + 12);
                            track.mdhd.duration = ReadBe32(p + 16);
                            track.mdhd.fieldRel = mb.payloadRel + 16;
                            track.mdhd.wide = false;
                        }
                        track.mdhd.present = true;
                        return true;
                    });
                    return mdiaOk;
                }
                return true;
            });
            if (!trackOk) return false;
            out.tracks.push_back(track);
        } else if (std::memcmp(b.type, "mvex", 4) == 0) {
            bool mvexOk = IterateBoxes(data, size, b.payloadRel, b.payloadRel + b.payloadSize, [&](const BoxRef& mb) {
                if (std::memcmp(mb.type, "mehd", 4) != 0) return true;
                const uint8_t* p = data + mb.payloadRel;
                if (mb.payloadSize < 4) return false;
                const uint8_t version = p[0];
                if (version == 1) {
                    if (mb.payloadSize < 12) return false;
                    out.mehd.duration = ReadBe64(p + 8);
                    out.mehd.fieldRel = mb.payloadRel + 8;
                    out.mehd.wide = true;
                } else {
                    if (mb.payloadSize < 8) return false;
                    out.mehd.duration = ReadBe32(p + 4);
                    out.mehd.fieldRel = mb.payloadRel + 4;
                    out.mehd.wide = false;
                }
                out.mehd.present = true;
                return true;
            });
            return mvexOk;
        }
        return true;
    });
    return ok;
}

// Locates a trailing top-level `mfra` index box that ends exactly at EOF.
// Fragmented MP4 files written by the Media Foundation SinkWriter carry such
// an index whose fragment times can be stale relative to the final duration
// fields, causing MF to report a wrong container duration and shifted frame
// timestamps when the file is read back.
bool FindTrailingMfraStart(
    const std::string& pathUtf8,
    uint64_t fileSize,
    uint64_t& mfraStart)
{
    std::ifstream ifs(PathFromUtf8(pathUtf8), std::ios::binary);
    if (!ifs.is_open()) return false;
    uint64_t pos = 0;
    uint64_t lastStart = 0;
    bool lastIsMfra = false;
    while (pos + 8 <= fileSize) {
        uint8_t hdr[16]{};
        ifs.seekg(static_cast<std::streamoff>(pos));
        ifs.read(reinterpret_cast<char*>(hdr), 8);
        if (ifs.gcount() != 8) return false;
        uint64_t boxSize = ReadBe32(hdr);
        uint64_t headerSize = 8;
        if (boxSize == 1) {
            if (pos + 16 > fileSize) return false;
            ifs.read(reinterpret_cast<char*>(hdr + 8), 8);
            if (ifs.gcount() != 8) return false;
            boxSize = ReadBe64(hdr + 8);
            headerSize = 16;
        } else if (boxSize == 0) {
            boxSize = fileSize - pos;
        }
        if (boxSize < headerSize || boxSize > fileSize - pos) return false;
        lastStart = pos;
        lastIsMfra = (std::memcmp(hdr + 4, "mfra", 4) == 0);
        pos += boxSize;
    }
    if (pos == fileSize && lastIsMfra && lastStart > 0) {
        mfraStart = lastStart;
        return true;
    }
    return false;
}

bool ReadMoovBox(
    const std::string& pathUtf8,
    uint64_t& moovStart,
    std::vector<uint8_t>& moovBytes,
    std::string& error)
{
    const std::filesystem::path p = PathFromUtf8(pathUtf8);
    std::error_code ec;
    if (!std::filesystem::is_regular_file(p, ec)) {
        error = "MP4 file not found.";
        return false;
    }
    const uint64_t fileSize = static_cast<uint64_t>(std::filesystem::file_size(p, ec));
    if (ec || fileSize < 8) {
        error = "Unable to size MP4 file.";
        return false;
    }
    std::ifstream ifs(p, std::ios::binary);
    if (!ifs.is_open()) {
        error = "Unable to open MP4 file.";
        return false;
    }
    uint64_t pos = 0;
    while (pos + 8 <= fileSize) {
        uint8_t hdr[16]{};
        ifs.seekg(static_cast<std::streamoff>(pos));
        ifs.read(reinterpret_cast<char*>(hdr), 8);
        if (ifs.gcount() != 8) break;
        uint64_t boxSize = ReadBe32(hdr);
        uint64_t headerSize = 8;
        if (boxSize == 1) {
            if (pos + 16 > fileSize) break;
            ifs.read(reinterpret_cast<char*>(hdr + 8), 8);
            if (ifs.gcount() != 8) break;
            boxSize = ReadBe64(hdr + 8);
            headerSize = 16;
        } else if (boxSize == 0) {
            boxSize = fileSize - pos;
        }
        if (boxSize < headerSize || boxSize > fileSize - pos) {
            error = "Corrupt MP4 top-level box size.";
            return false;
        }
        if (std::memcmp(hdr + 4, "moov", 4) == 0) {
            if (boxSize > kMaxMoovBytes) {
                error = "moov box is unreasonably large.";
                return false;
            }
            moovStart = pos;
            moovBytes.resize(static_cast<size_t>(boxSize));
            ifs.seekg(static_cast<std::streamoff>(pos));
            ifs.read(reinterpret_cast<char*>(moovBytes.data()), static_cast<std::streamsize>(moovBytes.size()));
            if (ifs.gcount() != static_cast<std::streamsize>(moovBytes.size())) {
                error = "Failed to read moov box.";
                return false;
            }
            return true;
        }
        pos += boxSize;
    }
    error = "MP4 file has no moov box.";
    return false;
}

Mp4DurationInfo ToPublicInfo(const ParsedMoov& parsed) {
    Mp4DurationInfo info{};
    info.foundMoov = true;
    info.hasMvhd = parsed.mvhd.present;
    info.movieTimescale = parsed.mvhd.timescale;
    info.movieDurationTicks = parsed.mvhd.duration;
    info.hasMehd = parsed.mehd.present;
    info.mehdDurationTicks = parsed.mehd.duration;
    for (const auto& t : parsed.tracks) {
        Mp4TrackDurationInfo ti{};
        ti.hasTkhd = t.tkhd.present;
        ti.tkhdDurationTicks = t.tkhd.duration;
        ti.hasMdhd = t.mdhd.present;
        ti.mdhdTimescale = t.mdhd.timescale;
        ti.mdhdDurationTicks = t.mdhd.duration;
        info.tracks.push_back(ti);
    }
    return info;
}

bool LoadParsed(const std::string& pathUtf8, uint64_t& moovStart, ParsedMoov& parsed, std::string& error) {
    std::vector<uint8_t> moov;
    if (!ReadMoovBox(pathUtf8, moovStart, moov, error)) {
        return false;
    }
    if (!ParseMoovBuffer(moov.data(), moov.size(), parsed)) {
        error = "Failed to parse moov box children.";
        return false;
    }
    if (!parsed.mvhd.present) {
        error = "moov box has no mvhd.";
        return false;
    }
    return true;
}

struct PatchOp {
    uint64_t absOffset = 0;
    bool wide = false;
    uint64_t value = 0;
};

uint64_t ScaleTicks(uint64_t movieTicks, uint32_t movieTimescale, uint32_t mediaTimescale) {
    if (movieTimescale == 0 || mediaTimescale == 0) return 0;
    if (movieTicks == 0) return 0;
    const long double scaled =
        static_cast<long double>(movieTicks) * static_cast<long double>(mediaTimescale) /
        static_cast<long double>(movieTimescale);
    if (scaled < 1.0L) return 1;
    const long double maxTicks = static_cast<long double>(std::numeric_limits<uint64_t>::max());
    if (scaled >= maxTicks) return std::numeric_limits<uint64_t>::max();
    return static_cast<uint64_t>(std::llround(scaled));
}

uint64_t ClampToField(bool wide, uint64_t v) {
    if (!wide && v > 0xFFFFFFFFull) return 0xFFFFFFFFull;
    return v;
}

} // namespace

Mp4DurationInfo InspectMp4Durations(const std::string& mp4PathUtf8) {
    uint64_t moovStart = 0;
    ParsedMoov parsed{};
    std::string error;
    if (!LoadParsed(mp4PathUtf8, moovStart, parsed, error)) {
        return Mp4DurationInfo{};
    }
    return ToPublicInfo(parsed);
}

Mp4DurationFinalizeResult FinalizeMp4ContainerDurations(
    const std::string& mp4PathUtf8,
    double durationSec,
    bool onlyIfZero)
{
    Mp4DurationFinalizeResult result{};
    uint64_t moovStart = 0;
    ParsedMoov parsed{};
    std::string error;
    if (!LoadParsed(mp4PathUtf8, moovStart, parsed, error)) {
        result.error = error;
        return result;
    }

    const bool hasDuration = std::isfinite(durationSec) && durationSec > 0.0;
    const uint32_t movieTs = parsed.mvhd.timescale;
    uint64_t desiredMovie = 0;
    if (hasDuration && movieTs > 0) {
        const double ticks = durationSec * static_cast<double>(movieTs);
        if (ticks >= 1.0) {
            desiredMovie = (ticks >= static_cast<double>(std::numeric_limits<uint64_t>::max()))
                ? std::numeric_limits<uint64_t>::max()
                : static_cast<uint64_t>(std::llround(ticks));
        }
    }
    if (desiredMovie == 0 && !hasDuration) {
        // Derive a missing movie duration from existing tkhd values.
        uint64_t maxTkhd = 0;
        for (const auto& t : parsed.tracks) {
            if (t.tkhd.present && t.tkhd.duration > maxTkhd) maxTkhd = t.tkhd.duration;
        }
        desiredMovie = maxTkhd;
    }

    std::vector<PatchOp> patches;
    auto addPatch = [&](uint64_t fieldRel, bool wide, uint64_t current, uint64_t desired) {
        if (desired == 0) return;
        if (onlyIfZero && current != 0) return;
        const uint64_t clamped = ClampToField(wide, desired);
        if (clamped == current) return;
        patches.push_back(PatchOp{moovStart + fieldRel, wide, clamped});
    };

    if (movieTs > 0) {
        addPatch(parsed.mvhd.fieldRel, parsed.mvhd.wide, parsed.mvhd.duration, desiredMovie);
        if (parsed.mehd.present) {
            addPatch(parsed.mehd.fieldRel, parsed.mehd.wide, parsed.mehd.duration, desiredMovie);
        }
        for (const auto& t : parsed.tracks) {
            if (t.tkhd.present) {
                addPatch(t.tkhd.fieldRel, t.tkhd.wide, t.tkhd.duration, desiredMovie);
            }
            if (t.mdhd.present && t.mdhd.timescale > 0) {
                const uint64_t mediaTicks =
                    ScaleTicks(desiredMovie, movieTs, t.mdhd.timescale);
                addPatch(t.mdhd.fieldRel, t.mdhd.wide, t.mdhd.duration, mediaTicks);
            }
        }
    }

    if (!patches.empty()) {
        {
            std::fstream fs(PathFromUtf8(mp4PathUtf8), std::ios::binary | std::ios::in | std::ios::out);
            if (!fs.is_open()) {
                result.error = "Unable to open MP4 file for duration patching.";
                result.info = ToPublicInfo(parsed);
                return result;
            }
            bool wroteAll = true;
            for (const auto& op : patches) {
                uint8_t buf[8]{};
                const uint64_t len = op.wide ? 8 : 4;
                if (op.wide) {
                    WriteBe64(buf, op.value);
                } else {
                    WriteBe32(buf, static_cast<uint32_t>(op.value & 0xFFFFFFFFu));
                }
                fs.seekp(static_cast<std::streamoff>(op.absOffset));
                fs.write(reinterpret_cast<const char*>(buf), static_cast<std::streamsize>(len));
                if (!fs.good()) {
                    wroteAll = false;
                    break;
                }
            }
            fs.flush();
            if (!wroteAll || !fs.good()) {
                result.error = "Failed to write MP4 duration fields.";
                result.info = ToPublicInfo(parsed);
                return result;
            }
        }
        result.patched = true;
    }

    // Strip a trailing `mfra` index after duration patching so Media Foundation
    // and ffprobe derive timing from the patched movie/segment headers.
    {
        const std::filesystem::path p = PathFromUtf8(mp4PathUtf8);
        std::error_code sizeEc;
        const uint64_t fileSize = static_cast<uint64_t>(std::filesystem::file_size(p, sizeEc));
        if (!sizeEc) {
            uint64_t mfraStart = 0;
            if (FindTrailingMfraStart(mp4PathUtf8, fileSize, mfraStart)) {
                std::error_code resizeEc;
                std::filesystem::resize_file(p, static_cast<std::uintmax_t>(mfraStart), resizeEc);
                if (resizeEc) {
                    result.error = "Failed to remove trailing mfra index.";
                    result.info = ToPublicInfo(parsed);
                    return result;
                }
                result.patched = true;
            }
        }
    }

    result.success = true;
    result.info = InspectMp4Durations(mp4PathUtf8);
    return result;
}

} // namespace mortalsc
