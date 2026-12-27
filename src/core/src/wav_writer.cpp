#include "mortalsc/wav_writer.h"

#include "mortalsc/app_paths.h"

#include <cstring>

namespace mortalsc {

namespace {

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
