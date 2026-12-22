#pragma once

// WAV files for miniaudio's decoder: built in memory for a short wave, or
// streamed for a long one (M216b) -- a header in memory and the samples read
// from their wave bank as they play, byte for byte the same file.

#include "core/types.hpp"

#include <condition_variable>
#include <fstream>
#include <mutex>
#include <thread>
#include <vector>

namespace osc::audio {

struct WaveInfo;

/// A WAV file's header for `info`'s format (PCM, or MS-ADPCM with its
/// coefficient table) and `data_length` bytes of samples.
std::vector<u8> wav_header(const WaveInfo& info, u32 data_length);
/// A WAV file in memory: the header, then `raw`.
std::vector<u8> build_wav(const WaveInfo& info, const std::vector<u8>& raw);

/// A WAV file read asynchronously ahead of the audio callback: `header`, then
/// `length` bytes of `file` from `offset` buffered in a background read-ahead
/// ring so continuous playback never blocks the audio thread on disk I/O.
/// Seeks clamp to the file, as miniaudio's memory decoder does.
class WaveStream {
public:
    WaveStream(std::vector<u8> header, const fs::path& file, u64 offset, u64 length);
    ~WaveStream();
    WaveStream(const WaveStream&) = delete;
    WaveStream& operator=(const WaveStream&) = delete;

    bool ok() const { return ok_; }
    u64 size() const { return header_.size() + length_; }
    u64 tell() const { return pos_; }
    /// Read up to `bytes` at the cursor; the count read (0 at the end, or
    /// short where the file ends early).
    size_t read(void* out, size_t bytes);
    enum class Origin { Start, Current, End };
    /// Move the cursor; from the end, `offset` is a distance back.
    void seek(i64 offset, Origin origin);

private:
    static constexpr size_t kRingSize = 256 * 1024;
    static constexpr size_t kReadChunk = 32 * 1024;

    void reader_loop();

    std::vector<u8> header_;
    std::ifstream file_;
    u64 offset_ = 0;
    u64 length_ = 0;
    u64 pos_ = 0;
    bool ok_ = false;

    std::mutex mu_;
    std::condition_variable cv_reader_;
    std::condition_variable cv_consumer_;
    std::vector<u8> ring_;
    size_t ring_head_ = 0;
    size_t ring_size_ = 0;
    u64 buf_start_ = 0; // sample-region offset of ring_[ring_head_]
    u64 read_at_ = 0;   // sample-region offset next to read from file_
    bool eof_ = false;
    bool stop_ = false;
    std::thread reader_;
};

} // namespace osc::audio
