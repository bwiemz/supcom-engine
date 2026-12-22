#include "audio/wave_stream.hpp"

#include "audio/xwb_parser.hpp"

#include <algorithm>

namespace osc::audio {

// A minimal RIFF/WAVE header: PCM (format 1) or MS-ADPCM (format 2).
std::vector<u8> wav_header(const WaveInfo& info, u32 data_length) {
    // For PCM (format_tag 0): RIFF/WAVE with fmt + data chunks
    // For ADPCM (format_tag 2): RIFF/WAVE with extended fmt + data chunks

    bool is_adpcm = (info.format_tag == 2);
    u16 wav_format_tag = is_adpcm ? 0x0002 : 0x0001;

    u32 channels = info.channels ? info.channels : 1;
    u32 sample_rate = info.sample_rate;
    u16 bits_per_sample = is_adpcm ? 4 : static_cast<u16>(info.bits_per_sample);
    u16 block_align = static_cast<u16>(info.block_align);
    u32 avg_bytes_per_sec;
    if (is_adpcm && block_align > 7 * channels) {
        u32 samples_per_block = (block_align - 7 * channels) * 2 / channels + 2;
        avg_bytes_per_sec = samples_per_block > 0
            ? (sample_rate / samples_per_block) * block_align
            : sample_rate;
    } else {
        avg_bytes_per_sec = sample_rate * channels * (info.bits_per_sample / 8);
    }

    // ADPCM needs extended fmt chunk with coefficient table
    // Standard MS-ADPCM has 7 coefficient pairs
    static const i16 adpcm_coeffs[7][2] = {
        {256, 0}, {512, -256}, {0, 0}, {192, 64},
        {240, 0}, {460, -208}, {392, -232}
    };

    u16 adpcm_samples_per_block = 0;
    if (is_adpcm && block_align > 0) {
        adpcm_samples_per_block = static_cast<u16>(
            (block_align - 7 * channels) * 2 / channels + 2);
    }

    // Calculate fmt chunk sizes
    u32 fmt_extra_size = is_adpcm ? (2 + 2 + 7 * 4) : 0; // cbSize data
    u32 fmt_chunk_size = 16 + (is_adpcm ? (2 + fmt_extra_size) : 0);
    u32 data_chunk_size = data_length;
    u32 riff_size = 4 + (8 + fmt_chunk_size) + (8 + data_chunk_size);

    std::vector<u8> wav;
    wav.reserve(12 + 8 + fmt_chunk_size + 8);

    auto write_u16 = [&](u16 v) {
        wav.push_back(static_cast<u8>(v));
        wav.push_back(static_cast<u8>(v >> 8));
    };
    auto write_u32 = [&](u32 v) {
        wav.push_back(static_cast<u8>(v));
        wav.push_back(static_cast<u8>(v >> 8));
        wav.push_back(static_cast<u8>(v >> 16));
        wav.push_back(static_cast<u8>(v >> 24));
    };
    auto write_tag = [&](const char* tag) {
        wav.insert(wav.end(), tag, tag + 4);
    };
    auto write_i16 = [&](i16 v) {
        write_u16(static_cast<u16>(v));
    };

    // RIFF header
    write_tag("RIFF");
    write_u32(riff_size);
    write_tag("WAVE");

    // fmt chunk
    write_tag("fmt ");
    write_u32(fmt_chunk_size);
    write_u16(wav_format_tag);
    write_u16(static_cast<u16>(channels));
    write_u32(sample_rate);
    write_u32(avg_bytes_per_sec);
    write_u16(block_align);
    write_u16(bits_per_sample);

    if (is_adpcm) {
        write_u16(static_cast<u16>(fmt_extra_size)); // cbSize
        write_u16(adpcm_samples_per_block);
        write_u16(7); // num coefficients
        for (int i = 0; i < 7; i++) {
            write_i16(adpcm_coeffs[i][0]);
            write_i16(adpcm_coeffs[i][1]);
        }
    }

    // data chunk
    write_tag("data");
    write_u32(data_chunk_size);
    return wav;
}

/// A WAV file in memory wrapping raw PCM or ADPCM data, for miniaudio's decoder.
std::vector<u8> build_wav(const WaveInfo& info, const std::vector<u8>& raw) {
    std::vector<u8> wav = wav_header(info, static_cast<u32>(raw.size()));
    wav.insert(wav.end(), raw.begin(), raw.end());
    return wav;
}

WaveStream::WaveStream(std::vector<u8> header, const fs::path& file, u64 offset, u64 length)
    : header_(std::move(header)), file_(file, std::ios::binary), offset_(offset), length_(length),
      ok_(file_.is_open()) {
    if (ok_ && length_ > 0) {
        ring_.resize(kRingSize);
        reader_ = std::thread(&WaveStream::reader_loop, this);
    }
}

WaveStream::~WaveStream() {
    {
        const std::lock_guard lock(mu_);
        stop_ = true;
    }
    cv_reader_.notify_all();
    cv_consumer_.notify_all();
    if (reader_.joinable()) reader_.join();
}

void WaveStream::reader_loop() {
    std::vector<u8> chunk(kReadChunk);
    std::unique_lock lock(mu_);
    while (!stop_) {
        cv_reader_.wait(lock, [&] {
            return stop_ || (!eof_ && read_at_ < length_ && kRingSize - ring_size_ >= kReadChunk);
        });
        if (stop_) break;

        const u64 target = read_at_;
        const size_t space = kRingSize - ring_size_;
        const size_t want =
            static_cast<size_t>(std::min<u64>({space, kReadChunk, length_ - target}));
        if (want == 0) continue;

        lock.unlock();
        file_.clear();
        file_.seekg(static_cast<std::streamoff>(offset_ + target));
        file_.read(reinterpret_cast<char*>(chunk.data()), static_cast<std::streamsize>(want));
        const auto got = static_cast<size_t>(std::max<std::streamsize>(0, file_.gcount()));
        lock.lock();

        if (stop_) break;
        // A seek moved the cursor while we were reading from disk: discard stale chunk.
        if (read_at_ != target) continue;

        if (got > 0) {
            const size_t tail = (ring_head_ + ring_size_) % kRingSize;
            const size_t first = std::min(got, kRingSize - tail);
            std::copy_n(chunk.data(), first, ring_.data() + tail);
            if (got > first) {
                std::copy_n(chunk.data() + first, got - first, ring_.data());
            }
            ring_size_ += got;
            read_at_ += got;
        }
        if (got < want || read_at_ >= length_) {
            eof_ = true;
        }
        cv_consumer_.notify_all();
    }
}

size_t WaveStream::read(void* out, size_t bytes) {
    if (!ok_) return 0;
    auto* dst = static_cast<u8*>(out);
    size_t done = 0;
    while (done < bytes && pos_ < size()) {
        if (pos_ < header_.size()) {
            const auto n = static_cast<size_t>(std::min<u64>(bytes - done, header_.size() - pos_));
            std::copy_n(header_.data() + pos_, n, dst + done);
            done += n;
            pos_ += n;
            continue;
        }
        const u64 at = pos_ - header_.size();
        const size_t need = static_cast<size_t>(std::min<u64>(bytes - done, length_ - at));
        if (need == 0) break;

        std::unique_lock lock(mu_);
        // If the cursor is outside [buf_start_, buf_start_ + ring_size_), reset ring for reader.
        if (at < buf_start_ || at > buf_start_ + ring_size_) {
            ring_head_ = 0;
            ring_size_ = 0;
            buf_start_ = at;
            read_at_ = at;
            eof_ = false;
            cv_reader_.notify_one();
        } else if (at > buf_start_) {
            const auto skip = static_cast<size_t>(at - buf_start_);
            ring_head_ = (ring_head_ + skip) % kRingSize;
            ring_size_ -= skip;
            buf_start_ = at;
            if (kRingSize - ring_size_ >= kReadChunk && !eof_) {
                cv_reader_.notify_one();
            }
        }
        if (ring_size_ == 0 && !eof_) {
            cv_reader_.notify_one();
            cv_consumer_.wait(lock, [&] { return stop_ || ring_size_ > 0 || eof_; });
        }
        if (ring_size_ == 0) break;

        const size_t take = std::min(need, ring_size_);
        const size_t first = std::min(take, kRingSize - ring_head_);
        std::copy_n(ring_.data() + ring_head_, first, dst + done);
        if (take > first) {
            std::copy_n(ring_.data(), take - first, dst + done + first);
        }
        ring_head_ = (ring_head_ + take) % kRingSize;
        ring_size_ -= take;
        buf_start_ += take;
        done += take;
        pos_ += take;
        if (kRingSize - ring_size_ >= kReadChunk && !eof_) {
            cv_reader_.notify_one();
        }
    }
    return done;
}

void WaveStream::seek(i64 offset, Origin origin) {
    const auto end = static_cast<i64>(size());
    i64 to = offset;
    if (origin == Origin::Current) to = static_cast<i64>(pos_) + offset;
    else if (origin == Origin::End) to = end - (offset < 0 ? -offset : offset);
    pos_ = static_cast<u64>(std::clamp<i64>(to, 0, end));
    if (!ok_ || length_ == 0) return;
    const u64 sample_at = pos_ > header_.size() ? pos_ - header_.size() : 0;
    const std::lock_guard lock(mu_);
    if (sample_at < buf_start_ || sample_at > buf_start_ + ring_size_) {
        ring_head_ = 0;
        ring_size_ = 0;
        buf_start_ = sample_at;
        read_at_ = sample_at;
        eof_ = false;
        cv_reader_.notify_one();
    }
}

} // namespace osc::audio
