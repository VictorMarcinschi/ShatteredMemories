#include "ios/disc.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <unordered_map>

#include "core/log.h"

namespace shsm::ios {
namespace {
bool slurp(const std::filesystem::path& p, std::vector<uint8_t>* out) {
  FILE* f = _wfopen(p.c_str(), L"rb");
  if (!f) return false;
  std::fseek(f, 0, SEEK_END);
  out->resize(size_t(std::ftell(f)));
  std::fseek(f, 0, SEEK_SET);
  bool ok = std::fread(out->data(), 1, out->size(), f) == out->size();
  std::fclose(f);
  return ok;
}
uint32_t be32(const std::vector<uint8_t>& b, size_t o) {
  return (uint32_t(b[o]) << 24) | (uint32_t(b[o + 1]) << 16) | (uint32_t(b[o + 2]) << 8) | b[o + 3];
}

// Open file handles, kept for the whole run (Win32 handles, so no CRT stream
// limit). Reads are positional (ReadFile with an offset), so the guest thread and the disc reader
// thread (SHSM_DISC_THREAD=1, ios/di_reader.cpp) need no shared file position.
struct FileCache {
  std::mutex m;
  std::unordered_map<std::wstring, HANDLE> open;
  HANDLE get(const std::wstring& p) {
    std::lock_guard lk(m);
    auto it = open.find(p);
    if (it != open.end()) return it->second;
    HANDLE h = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return nullptr;
    open[p] = h;
    return h;
  }
} g_files;

// Positional read of up to len bytes at off; returns the bytes read.
uint64_t pread(HANDLE h, uint64_t off, uint8_t* dst, uint64_t len) {
  uint64_t done = 0;
  while (done < len) {
    OVERLAPPED ov{};
    ov.Offset = DWORD(off + done);
    ov.OffsetHigh = DWORD((off + done) >> 32);
    DWORD want = DWORD(std::min<uint64_t>(len - done, 0x40000000)), got = 0;
    if (!ReadFile(h, dst + done, want, &got, &ov) || !got) break;
    done += got;
  }
  return done;
}
}  // namespace

DiscImage& disc() {
  static DiscImage d;
  return d;
}

bool DiscImage::open(const std::string& root, std::string* err) {
  namespace fs = std::filesystem;
  fs::path sys = fs::path(root) / "sys", files = fs::path(root) / "files";
  std::vector<uint8_t> fst;
  if (!slurp(sys / "boot.bin", &header_) || !slurp(sys / "fst.bin", &fst)) {
    *err = "cannot read sys/boot.bin / sys/fst.bin";
    return false;
  }
  slurp(fs::path(root) / "tmd.bin", &tmd_);
  // Wii boot.bin: 0x420 DOL offset >> 2, 0x424 FST offset >> 2 (YAGCD / WiiBrew "Wii disc").
  uint64_t dol = uint64_t(be32(header_, 0x420)) << 2, fsto = uint64_t(be32(header_, 0x424)) << 2;
  auto add = [&](uint64_t off, const fs::path& p) {
    std::error_code ec;
    uint64_t sz = fs::file_size(p, ec);
    if (!ec) extents_.push_back({off, sz, p.wstring()});
  };
  add(0, sys / "boot.bin");
  add(0x440, sys / "bi2.bin");
  add(0x2440, sys / "apploader.img");
  add(dol, sys / "main.dol");
  add(fsto, sys / "fst.bin");
  // FST: 12-byte entries, Wii file offsets stored >> 2; names after the entries.
  uint32_t count = be32(fst, 8), strtab = count * 12;
  std::vector<std::pair<uint32_t, fs::path>> dirs{{count, files}};
  for (uint32_t i = 1; i < count; ++i) {
    while (dirs.size() > 1 && i >= dirs.back().first) dirs.pop_back();
    uint32_t w0 = be32(fst, i * 12), a = be32(fst, i * 12 + 4), b = be32(fst, i * 12 + 8);
    std::string name(reinterpret_cast<const char*>(&fst[strtab + (w0 & 0xFFFFFF)]));
    fs::path p = dirs.back().second / name;
    if (w0 >> 24) dirs.push_back({b, p});
    else extents_.push_back({uint64_t(a) << 2, b, p.wstring()});
  }
  // SHSM_OVERLAY=<dir>: a file at <dir>/<path under files/> with the same size replaces the
  // extracted one (test start points, e.g. an engine config file with a start level; the
  // extracted files stay untouched). Different sizes are refused (the FST is not rewritten).
  if (const char* ov = std::getenv("SHSM_OVERLAY")) {
    fs::path odir(ov);
    for (auto& e : extents_) {
      std::error_code ec;
      fs::path rel = fs::path(e.path).lexically_relative(files);
      if (rel.empty() || rel.native()[0] == L'.') continue;
      fs::path o = odir / rel;
      if (!fs::exists(o, ec)) continue;
      uint64_t sz = fs::file_size(o, ec);
      if (ec || sz != e.size) {
        log_write(LogLevel::Error, "disc overlay: %s has %llu bytes, the disc file %llu: not used",
                  o.string().c_str(), (unsigned long long)sz, (unsigned long long)e.size);
        continue;
      }
      log_write(LogLevel::Info, "disc overlay: %s replaces files/%s", o.string().c_str(), rel.string().c_str());
      e.path = o.wstring();
    }
  }
  std::sort(extents_.begin(), extents_.end(), [](const Extent& x, const Extent& y) { return x.offset < y.offset; });
  for (auto& e : extents_) end_ = std::max(end_, e.offset + e.size);
  log_write(LogLevel::Info, "disc: %zu extents, partition data up to 0x%llX", extents_.size(),
            (unsigned long long)end_);
  return true;
}

// Bytes between files: the FST packs files at 4-byte alignment (most gaps are
// under 32 bytes) while the game reads in 32-byte DVD granules, so a read of a file whose size is
// not a multiple of 32 runs into the padding before the next file. The
// drive returns whatever the disc holds there: the next file's bytes when the gap is zero (served
// from that file's extent) or the padding, which the extraction does not keep and which is zero
// on a mastered disc. So a hole narrower than a DVD granule is padding, read as zero and reported
// once; anything wider is data the extraction lacks and stays a warning.
constexpr uint64_t kDvdGranule = 32;

bool DiscImage::in_range(uint64_t offset, uint32_t len) const { return offset + len <= end_ + 0x100000; }

bool DiscImage::read(uint64_t offset, void* dst, uint32_t len) {
  auto* out = static_cast<uint8_t*>(dst);
  std::memset(out, 0, len);
  if (!in_range(offset, len)) return false;
  auto it = std::upper_bound(extents_.begin(), extents_.end(), offset,
                             [](uint64_t o, const Extent& e) { return o < e.offset; });
  if (it != extents_.begin()) --it;
  const uint64_t end = offset + len;
  uint64_t cursor = offset, padding = 0, missing = 0, prev_end = 0, short_read = 0;
  const Extent* prev = nullptr;  // the extent before the current hole
  const Extent* pad_after = nullptr;  // the file the padding follows
  for (; it != extents_.end() && it->offset < end; ++it) {
    if (it->offset > cursor) {  // a hole before this extent
      uint64_t gap = prev ? it->offset - prev_end : UINT64_MAX;
      (gap < kDvdGranule ? padding : missing) += it->offset - cursor;
      if (gap < kDvdGranule) pad_after = prev;
      cursor = it->offset;
    }
    prev = &*it;
    prev_end = it->offset + it->size;
    uint64_t lo = std::max(offset, it->offset), hi = std::min(end, prev_end);
    cursor = std::max(cursor, std::min(prev_end, end));
    if (lo >= hi) continue;
    HANDLE f = g_files.get(it->path);
    if (!f) {
      missing += hi - lo;
      continue;
    }
    // First read of each disc file, with the time (which files a screen streams; SHSM_DISC_TRACE=1
    // logs every read).
    static const bool trace = [] {
      const char* e = std::getenv("SHSM_DISC_TRACE");
      return e && *e == '1';
    }();
    if (trace) log_write(LogLevel::Info, "disc: read %ls +0x%llX 0x%llX", it->path.c_str(),
                         (unsigned long long)(lo - it->offset), (unsigned long long)(hi - lo));
    else log_once(0xD15D0000000ull ^ it->offset, LogLevel::Info, "disc: first read of %ls", it->path.c_str());
    uint64_t got = pread(f, lo - it->offset, out + (lo - offset), hi - lo);
    short_read += (hi - lo) - got;
  }
  if (cursor < end) {  // a hole after the last extent in range
    uint64_t gap = (prev && it != extents_.end()) ? it->offset - prev_end : UINT64_MAX;
    (gap < kDvdGranule ? padding : missing) += end - cursor;
    if (gap < kDvdGranule) pad_after = prev;
  }
  if (padding) {
    static std::atomic<bool> reported{false};
    if (!reported.exchange(true)) {
      log_write(LogLevel::Info,
                "disc read 0x%llX + 0x%X: %llu bytes of padding after %ls read as zero (32-byte DVD granule; "
                "reported once)",
                (unsigned long long)offset, len, (unsigned long long)padding, pad_after ? pad_after->path.c_str() : L"?");
    }
  }
  if (missing)
    log_once(0xD15C0000000ull ^ offset, LogLevel::Warn,
             "disc read 0x%llX + 0x%X: %llu bytes not backed by any extracted file (read as zero)",
             (unsigned long long)offset, len, (unsigned long long)missing);
  if (short_read)
    log_once(0xD15E0000000ull ^ offset, LogLevel::Warn,
             "disc read 0x%llX + 0x%X: %llu bytes short on disk (the extracted file is truncated)",
             (unsigned long long)offset, len, (unsigned long long)short_read);
  return true;
}

}  // namespace shsm::ios
