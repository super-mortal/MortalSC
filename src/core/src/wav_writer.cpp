#include "mortalsc/wav_writer.h"

#include "mortalsc/app_paths.h"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <vector>

namespace mortalsc {

namespace {

uint16_t ReadLe16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}

uint32_t ReadLe32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

void WriteLe32To(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFF);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFF);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFF);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFF);
}

void WriteU16(std::ofstream& ofs, uint16_t v) {
    const char b[2] = {static_cast<char>(v & 0xFF), static_cast<char>((v >> 8) & 0xFF)};
    ofs.write(b, 2);
}

void WriteU32(std::ofstream& ofs, uint32_t v) {
    const char b[4] = {
        static_cast<char>(v & 0xFF),
        static_cast<char>((v >> 8) & 0xFF),
        static_cast<char>((v >> 16) & 0xFF),
        static_cast<char>((v >> 24) & 0xFF)};
    ofs.write(b, 4);
}

void PatchU32(std::ofstream& ofs, std::streampos pos, uint32_t v) {
    ofs.seekp(pos);
    WriteU32(ofs, v);
}

void WriteHeader(std::ofstream& ofs, uint32_t sampleRate, uint16_t channels, uint16_t bitsPerSample, uint32_t dataBytes) {
    const uint16_t blockAlign = static_cast<uint16_t>(channels * (bitsPerSample / 8));
    ofs.write("RIFF", 4);
    WriteU32(ofs, 36u + dataBytes);
    ofs.write("WAVE", 4);
    ofs.write("fmt ", 4);
    WriteU32(ofs, 16);
    WriteU16(ofs, 1); // PCM
    WriteU16(ofs, channels);
    WriteU32(ofs, sampleRate);
    WriteU32(ofs, sampleRate * blockAlign);
    WriteU16(ofs, blockAlign);
    WriteU16(ofs, bitsPerSample);
    ofs.write("data", 4);
    WriteU32(ofs, dataBytes);
}

} // namespace

WavInfo ParseWavFileInfo(const std::string& pathUtf8) {
    WavInfo info{};
    const std::filesystem::path p = PathFromUtf8(pathUtf8);
    std::error_code ec;
    if (!std::filesystem::exists(p, ec) || !std::filesystem::is_regular_file(p, ec)) {
        info.error = "WAV file not found.";
        return info;
    }
    const uint64_t fileSize = static_cast<uint64_t>(std::filesystem::file_size(p, ec));
    if (ec) {
        info.error = "Unable to size WAV file.";
        return info;
    }
    info.fileSize = fileSize;
    if (fileSize < 12) {
        info.error = "WAV file is too small.";
        return info;
    }
    std::ifstream ifs(p, std::ios::binary);
    if (!ifs.is_open()) {
        info.error = "Unable to open WAV file.";
        return info;
    }
    uint8_t hdr[12]{};
    ifs.read(reinterpret_cast<char*>(hdr), 12);
    if (ifs.gcount() != 12 || std::memcmp(hdr, "RIFF", 4) != 0 ||
        std::memcmp(hdr + 8, "WAVE", 4) != 0) {
        info.error = "Not a RIFF/WAVE file.";
        return info;
    }
    info.riffSizeField = ReadLe32(hdr + 4);

    uint64_t pos = 12;
    while (pos + 8 <= fileSize) {
        uint8_t chdr[8]{};
        ifs.seekg(static_cast<std::streamoff>(pos));
        ifs.read(reinterpret_cast<char*>(chdr), 8);
        if (ifs.gcount() != 8) break;
        const uint32_t chunkSize = ReadLe32(chdr + 4);
        const uint64_t payload = pos + 8;
        const uint64_t avail = fileSize - payload;
        if (std::memcmp(chdr, "fmt ", 4) == 0) {
            if (chunkSize < 16 || avail < 16) {
                info.error = "Truncated fmt chunk.";
                return info;
            }
            uint8_t fmt[40]{};
            const size_t toRead = (chunkSize >= 40 && avail >= 40) ? 40 : 16;
            ifs.read(reinterpret_cast<char*>(fmt), static_cast<std::streamsize>(toRead));
            if (ifs.gcount() != static_cast<std::streamsize>(toRead)) {
                info.error = "Unable to read fmt chunk.";
                return info;
            }
            const uint16_t rawTag = ReadLe16(fmt + 0);
            if (rawTag == 0xFFFE) {
                if (chunkSize < 40 || avail < 40) {
                    info.error = "Truncated WAVE_FORMAT_EXTENSIBLE fmt chunk.";
                    return info;
                }
                const uint16_t cbSize = ReadLe16(fmt + 16);
                if (cbSize < 22) {
                    info.error = "Invalid WAVE_FORMAT_EXTENSIBLE fmt chunk (cbSize < 22).";
                    return info;
                }
                // SubFormat GUID bytes [24..39]: Data1 is little-endian tag.
                const uint32_t data1 = ReadLe32(fmt + 24);
                const bool guidTailOk =
                    fmt[26] == 0 && fmt[27] == 0 &&
                    fmt[28] == 0x00 && fmt[29] == 0x00 &&
                    fmt[30] == 0x10 && fmt[31] == 0x00 &&
                    fmt[32] == 0x80 && fmt[33] == 0x00 && fmt[34] == 0x00 &&
                    fmt[35] == 0xAA && fmt[36] == 0x00 && fmt[37] == 0x38 &&
                    fmt[38] == 0x9B && fmt[39] == 0x71;
                if (!guidTailOk || data1 > 0xFFFFu) {
                    info.error = "Unsupported WAVE_FORMAT_EXTENSIBLE subformat GUID.";
                    return info;
                }
                const uint16_t subTag = static_cast<uint16_t>(data1 & 0xFFFFu);
                if (subTag != 1 && subTag != 3) {
                    info.error = "Unsupported WAVE_FORMAT_EXTENSIBLE subformat (only PCM/float).";
                    return info;
                }
                info.formatTag = subTag;
                info.formatExtensible = true;
            } else {
                info.formatTag = rawTag;
            }
            info.channels = ReadLe16(fmt + 2);
            info.sampleRate = ReadLe32(fmt + 4);
            info.byteRate = ReadLe32(fmt + 8);
            info.blockAlign = ReadLe16(fmt + 12);
            info.bitsPerSample = ReadLe16(fmt + 14);
            info.hasFmt = true;
        } else if (std::memcmp(chdr, "data", 4) == 0) {
            if (!info.hasData) {
                info.dataOffset = payload;
                info.dataSize = chunkSize;
                info.hasData = true;
            }
            if (info.hasFmt) {
                break;
            }
            // data before fmt: only keep scanning when the declared payload is
            // complete and non-zero; otherwise the remaining bytes are audio data.
            if (chunkSize == 0 || chunkSize > avail) {
                break;
            }
            uint64_t next = payload + static_cast<uint64_t>(chunkSize) + (chunkSize & 1u);
            if (next > fileSize) break;
            pos = next;
            continue;
        }

        if (info.hasFmt && info.hasData) {
            break;
        }
        const uint64_t advance = static_cast<uint64_t>(chunkSize) + (chunkSize & 1u);
        if (advance > avail) {
            info.error = "Truncated WAV chunk before fmt/data.";
            return info;
        }
        pos = payload + advance;
    }
    if (!info.hasFmt || !info.hasData) {
        info.error = info.hasFmt ? "WAV file has no data chunk." : "WAV file has no fmt chunk.";
        return info;
    }
    if (info.channels == 0 || info.sampleRate == 0 || info.blockAlign == 0) {
        info.error = "WAV fmt chunk has invalid audio parameters.";
        return info;
    }
    {
        const uint64_t avail = fileSize - info.dataOffset;
        uint64_t effective = (info.dataSize == 0 || info.dataSize > avail)
            ? avail
            : static_cast<uint64_t>(info.dataSize);
        const uint64_t align = info.blockAlign > 0 ? info.blockAlign : 1;
        effective -= (effective % align);
        info.effectiveDataSize = effective;
        info.dataSizeWasZero = (info.dataSize == 0);
        info.dataSizeInconsistent = (info.dataSize != effective);
        if (info.dataOffset + effective == fileSize) {
            info.riffSizeInconsistent = (info.riffSizeField != fileSize - 8);
        } else {
            info.riffSizeInconsistent =
                (static_cast<uint64_t>(info.riffSizeField) + 8 < info.dataOffset + effective) ||
                (static_cast<uint64_t>(info.riffSizeField) + 8 > fileSize);
        }
    }
    info.valid = true;
    return info;
}

ErrorInfo RepairWavFile(const std::string& pathUtf8, WavInfo* outInfo) {
    WavInfo info = ParseWavFileInfo(pathUtf8);
    if (!info.valid) {
        if (outInfo) *outInfo = info;
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "WAV repair failed: " + info.error);
    }
    const uint64_t avail = info.fileSize - info.dataOffset;
    uint64_t actual = (info.dataSize == 0 || info.dataSize > avail)
        ? avail
        : static_cast<uint64_t>(info.dataSize);
    actual -= (actual % info.blockAlign);
    const uint32_t newDataSize = static_cast<uint32_t>(std::min<uint64_t>(actual, 0xFFFFFFFFULL));
    uint64_t newRiffSize = info.riffSizeField;
    if (info.dataOffset + actual == info.fileSize) {
        newRiffSize = info.fileSize >= 8 ? info.fileSize - 8 : 0;
    } else if (newRiffSize + 8 < info.dataOffset + actual) {
        newRiffSize = info.dataOffset + actual - 8;
    }
    const uint32_t newRiffSize32 = static_cast<uint32_t>(std::min<uint64_t>(newRiffSize, 0xFFFFFFFFULL));
    const bool needDataPatch = (info.dataSize != newDataSize);
    const bool needRiffPatch = (info.riffSizeField != newRiffSize32);
    if (needDataPatch || needRiffPatch) {
        std::fstream fs(PathFromUtf8(pathUtf8), std::ios::binary | std::ios::in | std::ios::out);
        if (!fs.is_open()) {
            if (outInfo) *outInfo = info;
            return ErrorInfo::Make(ErrorCode::IoError, "Unable to open WAV file for repair.");
        }
        if (needRiffPatch) {
            uint8_t buf[4]{};
            WriteLe32To(buf, newRiffSize32);
            fs.seekp(4);
            fs.write(reinterpret_cast<const char*>(buf), 4);
        }
        if (needDataPatch) {
            uint8_t buf[4]{};
            WriteLe32To(buf, newDataSize);
            fs.seekp(static_cast<std::streamoff>(info.dataOffset - 4));
            fs.write(reinterpret_cast<const char*>(buf), 4);
        }
        fs.flush();
        if (!fs.good()) {
            if (outInfo) *outInfo = info;
            return ErrorInfo::Make(ErrorCode::IoError, "Failed to patch WAV header sizes.");
        }
        info.dataSize = newDataSize;
        info.effectiveDataSize = actual;
        info.riffSizeField = newRiffSize32;
        info.dataSizeWasZero = false;
        info.dataSizeInconsistent = false;
        info.riffSizeInconsistent = false;
    }
    if (outInfo) *outInfo = info;
    return ErrorInfo::Success();
}

WavWriter::~WavWriter() {
    if (open_ && !finalized_) {
        Finalize();
    }
}

ErrorInfo WavWriter::Open(
    const std::string& pathUtf8,
    uint32_t sampleRate,
    uint16_t channels,
    uint16_t bitsPerSample)
{
    std::lock_guard<std::mutex> lk(mutex_);
    if (pathUtf8.empty() || sampleRate == 0 || channels == 0 || bitsPerSample != 16) {
        return ErrorInfo::Make(ErrorCode::InvalidArgument, "Invalid WAV writer parameters.");
    }
    const std::filesystem::path p = PathFromUtf8(pathUtf8);
    if (p.has_parent_path()) {
        ErrorInfo dirErr = EnsureDirectoryExists(PathToUtf8(p.parent_path()));
        if (!dirErr.Ok()) {
            return dirErr;
        }
    }
    ofs_.open(p, std::ios::binary | std::ios::trunc);
    if (!ofs_.is_open()) {
        return ErrorInfo::Make(ErrorCode::IoError, "Failed to open WAV track for writing: " + pathUtf8);
    }
    path_ = p;
    sampleRate_ = sampleRate;
    channels_ = channels;
    bitsPerSample_ = bitsPerSample;
    framesWritten_ = 0;
    open_ = true;
    finalized_ = false;
    WriteHeader(ofs_, sampleRate_, channels_, bitsPerSample_, 0);
    if (!ofs_.good()) {
        return ErrorInfo::Make(ErrorCode::IoError, "Failed to write WAV header: " + pathUtf8);
    }
    return ErrorInfo::Success();
}

ErrorInfo WavWriter::WritePcm16(const int16_t* interleavedPcm, uint32_t frameCount) {
    if (!interleavedPcm || frameCount == 0) {
        return ErrorInfo::Success();
    }
    std::lock_guard<std::mutex> lk(mutex_);
    if (!open_ || finalized_) {
        return ErrorInfo::Make(ErrorCode::InvalidState, "WAV writer is not open.");
    }
    const uint64_t bytes = static_cast<uint64_t>(frameCount) * channels_ * (bitsPerSample_ / 8);
    // RIFF 32-bit size field caps data at 4GB; stop growing gracefully.
    if (framesWritten_ * channels_ * (bitsPerSample_ / 8) + bytes > 0xFFFFFF00ULL) {
        return ErrorInfo::Make(ErrorCode::IoError, "WAV track exceeded 4GB RIFF limit.");
    }
    ofs_.write(reinterpret_cast<const char*>(interleavedPcm), static_cast<std::streamsize>(bytes));
    if (!ofs_.good()) {
        return ErrorInfo::Make(ErrorCode::IoError, "Failed while writing WAV track.");
    }
    framesWritten_ += frameCount;
    return ErrorInfo::Success();
}

ErrorInfo WavWriter::Finalize() {
    std::lock_guard<std::mutex> lk(mutex_);
    if (!open_) {
        return ErrorInfo::Success();
    }
    if (finalized_) {
        return ErrorInfo::Success();
    }
    const uint64_t dataBytes64 = framesWritten_ * channels_ * (bitsPerSample_ / 8);
    const uint32_t dataBytes = static_cast<uint32_t>(dataBytes64 > 0xFFFFFFFFULL ? 0xFFFFFFFFULL : dataBytes64);
    ofs_.flush();
    // RIFF size at offset 4, data size at offset 40.
    PatchU32(ofs_, std::streampos(4), 36u + dataBytes);
    PatchU32(ofs_, std::streampos(40), dataBytes);
    ofs_.flush();
    const bool ok = ofs_.good();
    ofs_.close();
    finalized_ = true;
    open_ = false;
    if (!ok) {
        return ErrorInfo::Make(ErrorCode::IoError, "Failed to finalize WAV track.");
    }
    return ErrorInfo::Success();
}

bool WavWriter::IsOpen() const noexcept {
    std::lock_guard<std::mutex> lk(mutex_);
    return open_ && !finalized_;
}

uint64_t WavWriter::FramesWritten() const noexcept {
    std::lock_guard<std::mutex> lk(mutex_);
    return framesWritten_;
}

uint64_t WavWriter::FileSizeBytes() const noexcept {
    std::lock_guard<std::mutex> lk(mutex_);
    std::error_code ec;
    const auto sz = std::filesystem::file_size(path_, ec);
    return ec ? 0 : static_cast<uint64_t>(sz);
}

} // namespace mortalsc
