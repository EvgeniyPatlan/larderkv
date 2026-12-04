#pragma once
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

// Makes values unreadable the way a power loss can: the tail of the newest value log segment is cut off,
// while the tables and logs that name those values stay (header-only, for the tests of lost values).
namespace larderkv::test {

// Start offsets of the frames of one value log segment (8-byte header, then [u32 size LE][12 more header
// bytes][size payload bytes] per frame), up to the first zero size or torn frame.
inline std::vector<uint64_t> VlogFrameOffsets(const std::filesystem::path& segment) {
  std::ifstream in(segment, std::ios::binary);
  const std::string data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  std::vector<uint64_t> out;
  uint64_t pos = 8;
  while (pos + 8 <= data.size()) {
    uint32_t size = 0;
    for (int i = 3; i >= 0; --i)
      size = (size << 8) | static_cast<uint8_t>(data[pos + static_cast<size_t>(i)]);
    if (size == 0 || pos + 16 + size > data.size()) break;
    out.push_back(pos);
    pos += 16 + size;
  }
  return out;
}

// Truncates the last `blocks` frames off the newest non-empty value log segment under `root`. Returns the
// number cut (0 when there is no such segment or it holds fewer frames).
inline size_t CutValueLogTail(const std::filesystem::path& root, size_t blocks) {
  std::filesystem::path newest;
  for (const auto& e : std::filesystem::recursive_directory_iterator(root)) {
    if (e.path().extension() != ".vlog" || e.file_size() <= 8) continue;
    if (newest.empty() || e.path().string() > newest.string()) newest = e.path();
  }
  if (newest.empty()) return 0;
  const std::vector<uint64_t> offs = VlogFrameOffsets(newest);
  if (offs.size() < blocks) return 0;
  std::filesystem::resize_file(newest, offs[offs.size() - blocks]);
  return blocks;
}

// Flips one payload byte of frame `frame` (0 = the first) of the newest non-empty value log segment
// under `root`, so that value fails its checksum while every frame stays whole. Done while the store is
// open, a read of that value then fails on the checksum; an open after it would find the damaged frame
// first and drop it from the index, and the value would read as missing rather than damaged. Returns
// whether a frame was damaged.
inline bool FlipValueLogFrame(const std::filesystem::path& root, size_t frame) {
  std::filesystem::path newest;
  for (const auto& e : std::filesystem::recursive_directory_iterator(root)) {
    if (e.path().extension() != ".vlog" || e.file_size() <= 8) continue;
    if (VlogFrameOffsets(e.path()).empty()) continue;
    if (newest.empty() || e.path().string() > newest.string()) newest = e.path();
  }
  if (newest.empty()) return false;
  const std::vector<uint64_t> offs = VlogFrameOffsets(newest);
  if (offs.size() <= frame) return false;
  std::fstream f(newest, std::ios::binary | std::ios::in | std::ios::out);
  const auto at = static_cast<std::streamoff>(offs[frame] + 16 + 20);  // inside the stored value
  f.seekg(at);
  char byte = 0;
  if (!f.get(byte)) return false;
  f.seekp(at);
  f.put(static_cast<char>(byte ^ 0x5a));
  return static_cast<bool>(f.flush());
}

}  // namespace larderkv::test
