// Pluto - numbered image sequence detection. Owned by core.
//
// shot_0001.exr, shot.0001.exr, shot0001.png ... : a still whose file stem contains a frame number is a frame
// candidate. DetectSequence scans its folder once (prefix*.ext) and returns the run of frames that
// share prefix + extension, sorted by frame number. >= 3 frames counts as a sequence.
//
// The host shows a "Sequence · N frames ▶ Play" pill in the title bar; Play writes a .gseq list file
// (see WriteSequenceList) and opens it as a sub-preview, which the media module's sequence player
// handles (category "Video", ext "gseq").
//
// .gseq format (UTF-8, one item per line):
//     #pluto-sequence 1
//     fps=24                 (optional; player default 24)
//     first=1  last=240  count=240  missing=0
//     index=9                (position in the list of the frame the user opened; start there)
//     C:\shots\shot_0001.exr
//     C:\shots\shot_0002.exr  ...   (absolute paths, sorted by frame number)
#pragma once
#include <memory>
#include <string>
#include <vector>

namespace glimpse {

struct SequenceInfo {
    std::wstring dir;              // folder, with trailing backslash
    std::wstring prefix, suffix, ext;      // "shot_", "exr" (lower case)
    int pad = 0;                   // digit count of the opened frame's number
    long long first = 0, last = 0; // frame numbers
    int count = 0;                 // frames present
    long long missing = 0;         // gaps between first and last
    std::wstring layer;           // optional EXR pass key, from the initially displayed frame
    int index = 0;                 // position of the opened file in files
    std::shared_ptr<const std::vector<std::wstring>> files;   // full paths, sorted by frame number
    std::wstring Range() const;        // "shot_[0001-0240].exr"
};

bool IsSequenceExt(const std::wstring& extLower);          // exr dpx png jpg tif tga ...
bool IsWicSequenceExt(const std::wstring& extLower);      // decodes in process, without an external converter
bool LooksLikeFrame(const std::wstring& path);             // cheap: still extension + a frame number
// Blocking (folder scan) - call on a worker. Cached per folder/prefix/ext while the folder is unchanged.
std::shared_ptr<const SequenceInfo> DetectSequence(const std::wstring& path, bool refresh = false);
std::string EncodeSequenceList(const SequenceInfo& s, double fps = 0);
// Write a unique temporary list per playback request, retaining the readable range name.
std::wstring WriteSequenceList(const SequenceInfo& s, double fps = 0);
// Reads a .gseq back (used by the player). False if it isn't one.
bool ReadSequenceList(const std::wstring& gseq, std::vector<std::wstring>& files, double& fps, int* startIndex = nullptr, std::wstring* layer = nullptr);

} // namespace glimpse
