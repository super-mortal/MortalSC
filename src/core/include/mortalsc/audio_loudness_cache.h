#pragma once

// v0.11 loudness analysis cache: the static EBU R128 gain of a timeline is
// stored as a small JSON document under
// %USERPROFILE%\.mortalsc\cache\loudness (MORTALSC_PROFILE_ROOT honored),
// keyed by a 64-bit FNV-1a fingerprint of every input that can change the
// measurement (audio settings, audio clips/sources, timeline clips, the
// package audio/event files' size + mtime). Only numbers are cached -- no
// audio, no paths of the user's content beyond the cache key.

#include "mortalsc/edit_timeline.h"
#include "mortalsc/project.h"
#include "mortalsc/types.h"

#include <cstdint>
#include <string>
#include <vector>

namespace mortalsc {

// <cache>/loudness
std::string GetLoudnessCacheDirUtf8();

struct LoudnessCacheEntry {
    bool valid = false;
    double integratedLufs = -70.0;
    double momentaryMaxLufs = -70.0;
    double shortTermMaxLufs = -70.0;
    double samplePeakDbfs = -120.0;
    double gainDb = 0.0;
    double targetLufs = -16.0;
    bool gated = false;
    int64_t analyzedFrames = 0;
    int64_t createdAtUnixSec = 0;
};

// Package files whose content feeds the measurement: enabled system/microphone
// tracks and the key/mouse event files named by the manifest (absolute UTF-8).
std::vector<std::string> CollectTimelineAudioFingerprintFiles(
    const EditTimeline& timeline,
    const ProjectManifest& manifest,
    const std::string& packageDirUtf8);

// 16-character lowercase hex FNV-1a 64 fingerprint.
std::string BuildTimelineLoudnessCacheKey(
    const EditTimeline& timeline,
    const std::string& packageDirUtf8,
    const std::vector<std::string>& extraFilesUtf8);

std::string LoudnessCacheFilePathFor(const std::string& keyUtf8);

// True when a cache document exists for `key` and was measured for the same
// `targetLufs` (the gain depends on the target).
bool TryReadLoudnessCache(const std::string& keyUtf8, double targetLufs, LoudnessCacheEntry& out);
// Best effort; returns the write error so callers can ignore it.
ErrorInfo WriteLoudnessCache(const std::string& keyUtf8, const LoudnessCacheEntry& entry);

} // namespace mortalsc
