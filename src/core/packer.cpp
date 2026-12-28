#include "include/packer.hpp"
#include "include/huffman.hpp"
#include "include/logger.hpp"
#include "include/mp3_reader.hpp"
#include "include/bitstream.hpp"
#include "include/scalefactors.hpp"
#include "include/layout.hpp"
#include <array>
#include <iostream>
#include <algorithm>
#include <vector>
#include <fstream>
#include <stdexcept>
#include <atomic>
#include <cstring>
#include <filesystem>
#include <random>
#include <thread>

namespace mp3packer {

// part2_length for an LSF granule: how many bits of scalefactors precede the
// Huffman-coded spectrum.
static size_t lsf_part2_bits(const GrChInfo& g, const bool intensity_stereo_ch1) {
    int category = 0;
    if (g.window_switching_flag && g.block_type == 2) {
        category = g.mixed_block_flag ? 2 : 1;
    }
    const LsfPartition p = lsf_partition(g.scalefac_compress, intensity_stereo_ch1, category);
    size_t bits = 0;
    for (int i = 0; i < 4; ++i) bits += static_cast<size_t>(p.count[i] * p.slen[i]);
    return bits;
}

Packer::Packer() = default;

// one granule between reading it and writing it back
struct GranuleWork {
    size_t sf_start = 0;
    size_t sf_bits = 0;
    bool sf_truncated = false;     // the scalefactors run past the reservoir data
    int sf_fields[36] = {};
    HuffmanConfig best;
};

// The MPEG-1 scalefactor fields of a granule in stream order, as (index, width).
template <typename F>
static void for_each_mpeg1_field(const GrChInfo& g, const bool gr1, const bool scfsi[4], F&& f) {
    static constexpr int slen1_tab[] = {0, 0, 0, 0, 3, 1, 1, 1, 2, 2, 2, 3, 3, 3, 4, 4};
    static constexpr int slen2_tab[] = {0, 1, 2, 3, 0, 1, 2, 3, 1, 2, 3, 1, 2, 3, 2, 3};
    const int slen1 = slen1_tab[g.scalefac_compress & 15];
    const int slen2 = slen2_tab[g.scalefac_compress & 15];
    if (g.window_switching_flag && g.block_type == 2) {
        const int n1 = g.mixed_block_flag ? 17 : 18;
        for (int k = 0; k < n1; ++k) f(k, slen1);
        for (int k = n1; k < n1 + 18; ++k) f(k, slen2);
        return;
    }
    static constexpr int group_first[5] = {0, 6, 11, 16, 21};
    for (int grp = 0; grp < 4; ++grp) {
        if (gr1 && scfsi[grp]) continue;
        for (int k = group_first[grp]; k < group_first[grp + 1]; ++k) f(k, grp < 2 ? slen1 : slen2);
    }
}

// Takes the original raw side_info bytes and sets only the main_data_begin field.
static std::vector<uint8_t> patch_mdb(const uint8_t* raw, const size_t size, const MpegVersion version, const uint16_t new_mdb) {
    std::vector<uint8_t> out(raw, raw + size);
    if (version == MpegVersion::MPEG1) {
        // main_data_begin is 9 bits (bits 0-8 MSB first)
        out[0] = static_cast<uint8_t>((new_mdb >> 1) & 0xFF);
        out[1] = static_cast<uint8_t>((out[1] & 0x7F) | ((new_mdb & 1) << 7));
    } else {
        // main_data_begin is 8 bits
        out[0] = static_cast<uint8_t>(new_mdb & 0xFF);
    }
    return out;
}

static std::vector<uint8_t> serialize_side_info(const Mp3Header& h, const SideInfo& si) {
    BitstreamWriter writer;
    const int n_ch = (h.channel_mode == ChannelMode::Mono) ? 1 : 2;
    const int n_gr = (h.version == MpegVersion::MPEG1) ? 2 : 1;

    writer.write_bits(si.main_data_begin, h.version == MpegVersion::MPEG1 ? 9 : 8);
    // private_bits is narrower for LSF, and must mirror Mp3Reader exactly: writing
    // MPEG1's widths for an MPEG2/2.5 frame overruns the block by 4 bits (mono) or
    // 1 (stereo), which the trailing byte-align then rounds up into a whole extra
    // byte — a frame one byte longer than its own header declares.
    const int private_bit_count = (h.version == MpegVersion::MPEG1)
                                  ? (h.channel_mode == ChannelMode::Mono ? 5 : 3)
                                  : (h.channel_mode == ChannelMode::Mono ? 1 : 2);
    writer.write_bits(si.private_bits, private_bit_count);
    
    if (h.version == MpegVersion::MPEG1) {
        for (int ch = 0; ch < n_ch; ++ch)
            for (int b = 0; b < 4; ++b)
                writer.write_bits(si.scfsi[ch][b], 1);
    }

    for (int gr = 0; gr < n_gr; ++gr) {
        for (int ch = 0; ch < n_ch; ++ch) {
            const GrChInfo& g = si.gr[gr][ch];
            writer.write_bits(g.part2_3_length, 12);
            writer.write_bits(g.big_values, 9);
            writer.write_bits(g.global_gain, 8);
            writer.write_bits(g.scalefac_compress, h.version == MpegVersion::MPEG1 ? 4 : 9);
            writer.write_bits(g.window_switching_flag, 1);
            if (g.window_switching_flag) {
                writer.write_bits(g.block_type, 2);
                writer.write_bits(g.mixed_block_flag, 1);
                writer.write_bits(g.table_select[0], 5);
                writer.write_bits(g.table_select[1], 5);
                for (const uint8_t i : g.subblock_gain) {
                    writer.write_bits(i, 3);
                }
            } else {
                writer.write_bits(g.table_select[0], 5);
                writer.write_bits(g.table_select[1], 5);
                writer.write_bits(g.table_select[2], 5);
                writer.write_bits(g.region0_count, 4);
                writer.write_bits(g.region1_count, 3);
            }
            // preflag, scalefac_scale, count1table_select follow for both window types
            if (h.version == MpegVersion::MPEG1) writer.write_bits(g.preflag, 1);
            writer.write_bits(g.scalefac_scale, 1);
            writer.write_bits(g.count1table_select, 1);
        }
    }
    while (writer.tell_bit() % 8 != 0) writer.write_bits(0, 1);
    return writer.data();
}

static uint32_t get_samplerate_index(const MpegVersion v, const uint32_t sr) {
    if (v == MpegVersion::MPEG1) {
        if (sr == 44100) return 0;
        if (sr == 48000) return 1;
        if (sr == 32000) return 2;
    } else if (v == MpegVersion::MPEG2) {
        if (sr == 22050) return 0;
        if (sr == 24000) return 1;
        if (sr == 16000) return 2;
    } else {
        if (sr == 11025) return 0;
        if (sr == 12000) return 1;
        if (sr == 8000)  return 2;
    }
    return 0;
}

static bool is_xing_frame(const Mp3Frame& frame, const std::vector<uint8_t>& file) {
    std::string s;
    s.append(reinterpret_cast<const char*>(frame.side_info_raw), frame.side_info_size);
    s.append(reinterpret_cast<const char*>(file.data() + frame.main_data_offset), frame.main_data_avail);
    if (s.size() < 100) return false;
    s.resize(100);
    return (s.find("Xing") != std::string::npos || s.find("Info") != std::string::npos);
}

// Where a frame starts in the file. Recorded by the reader rather than worked back
// from the payload offset: on a frame the file truncates inside its side info, that
// subtraction went below zero.
static size_t frame_start_of(const Mp3Frame& frame) {
    return frame.frame_offset;
}

// Fraunhofer's alternative to the Xing tag: "VBRI" always 32 bytes after the header,
// whatever the channel mode or CRC, followed by a byte count, a frame count and a
// seek table. Decoders that recognise it skip the frame, as they do a Xing frame.
static bool is_vbri_frame(const Mp3Frame& frame, const std::vector<uint8_t>& file) {
    const size_t start = frame_start_of(frame);
    return frame.header.bitrate.frame_size >= 62 && start + 62 <= file.size() &&
           std::memcmp(file.data() + start + 36, "VBRI", 4) == 0;
}

static uint32_t read_be(const uint8_t* p, const int n) {
    uint32_t v = 0;
    for (int k = 0; k < n; ++k) v = v << 8 | p[k];
    return v;
}

static void write_be(uint8_t* p, const int n, const uint32_t v) {
    for (int k = 0; k < n; ++k) p[k] = static_cast<uint8_t>(v >> (8 * (n - 1 - k)));
}

struct ChosenBitrate {
    bool padding;
    int data_size;
    int index;
};

// The LAME extension carries its own two checksums, and they use a different
// CRC-16 from the frame one: reflected polynomial, seed 0, stored big-endian.
// Verified against files written by lame and by ffmpeg's libmp3lame.
//
// The music checksum covers every audio byte in the file, so this runs over
// megabytes on the serial path. A byte at a time through a table rather than a
// bit at a time: on a 180 s file that was 18 ms of a 25 ms run without -z, and a
// quarter of an all-core -z run.
static uint16_t crc16_lame(const uint8_t* data, const size_t size) {
    static const std::array<uint16_t, 256> table = [] {
        std::array<uint16_t, 256> t{};
        for (size_t i = 0; i < 256; ++i) {
            auto crc = static_cast<uint16_t>(i);
            for (int bit = 0; bit < 8; ++bit) {
                crc = (crc & 1) ? static_cast<uint16_t>((crc >> 1) ^ 0xA001) : static_cast<uint16_t>(crc >> 1);
            }
            t[i] = crc;
        }
        return t;
    }();
    uint16_t crc = 0;
    for (size_t i = 0; i < size; ++i) {
        crc = static_cast<uint16_t>((crc >> 8) ^ table[(crc ^ data[i]) & 0xFF]);
    }
    return crc;
}

// Whether a 36-byte LAME extension starts at p. It opens with a vendor string, and
// the vendor is not always lame: ffmpeg writes "Lavc"/"Lavf" into the same block, so
// matching on "LAME" misses every file ffmpeg encoded. Presence is judged on the
// block being there and starting with printable text — a tag with no extension has
// zero padding at that offset instead.
static bool lame_extension_at(const uint8_t* p, const size_t available) {
    if (available < 36) return false;
    for (int k = 0; k < 4; ++k) {
        if (p[k] < 0x20 || p[k] > 0x7E) return false;
    }
    return true;
}

// The payload a frame holds at a bitrate index it already carries, rather than at
// the smallest index that would fit. Used to keep the xing frame the size it
// arrived at instead of shrinking it around its tag.
static ChosenBitrate bitrate_at_index(const MpegVersion version, const uint32_t samplerate,
                                      const int side_info_size, const int index,
                                      const bool padding, const int crc_size) {
    static const int mpeg1_bitrates[] = {0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320};
    static const int mpeg2_bitrates[] = {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160};
    const int* bitrates = (version == MpegVersion::MPEG1) ? mpeg1_bitrates : mpeg2_bitrates;
    const int mult = (version == MpegVersion::MPEG1) ? 144 : 72;
    const int frame_size = mult * bitrates[index] * 1000 / static_cast<int>(samplerate)
                           + (padding ? 1 : 0);
    return {padding, frame_size - 4 - crc_size - side_info_size, index};
}

// The side info size is passed in rather than derived from a file-level channel
// mode: mono and stereo frames can sit in the same stream — concatenating two
// files is enough — and sizing a stereo frame's payload as if its side info were
// a mono one emits a frame whose length disagrees with its own header, which
// desynchronises everything after it. Same lesson as bug #12, one field over.
static ChosenBitrate bytes_to_bitrate(const MpegVersion version, const uint32_t samplerate,
                                      const int side_info_size, const int bytes, const int crc_size) {
    static const int mpeg1_bitrates[] = {0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320};
    static const int mpeg2_bitrates[] = {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160};
    
    const int* bitrates = (version == MpegVersion::MPEG1) ? mpeg1_bitrates : mpeg2_bitrates;
    // A kept CRC costs two bytes of every frame's payload.
    const int overhead = 4 + crc_size + side_info_size;

    for (int index = 1; index <= 14; ++index) {
        const int br = bitrates[index];
        // unpadded frame size
        int unpadded_frame_size = 0;
        if (version == MpegVersion::MPEG1) {
            unpadded_frame_size = (144 * br * 1000 / static_cast<int>(samplerate));
        } else {
            unpadded_frame_size = (72 * br * 1000 / static_cast<int>(samplerate));
        }
        
        const int unpadded_data_size = unpadded_frame_size - overhead;
        if (unpadded_data_size >= bytes) {
            return {false, unpadded_data_size, index};
        }
        if (unpadded_data_size + 1 >= bytes) {
            return {true, unpadded_data_size + 1, index};
        }
    }
    
    // fallback to max bitrate if not found
    const int max_br = bitrates[14];
    const int max_frame_size = (version == MpegVersion::MPEG1) ?
                         (144 * max_br * 1000 / static_cast<int>(samplerate)) + 1 :
                         (72 * max_br * 1000 / static_cast<int>(samplerate)) + 1;
    return {true, max_frame_size - overhead, 14};
}

// Whether nothing but ID3v2 tags, if anything, comes before the first frame.
static bool follows_id3v2(const std::vector<uint8_t>& start_junk) {
    size_t at = 0;
    while (start_junk.size() - at >= 10 && std::memcmp(start_junk.data() + at, "ID3", 3) == 0) {
        const uint8_t* h = start_junk.data() + at;
        const size_t size = 10 + (static_cast<size_t>(h[6] & 0x7F) << 21 | static_cast<size_t>(h[7] & 0x7F) << 14 |
                                  static_cast<size_t>(h[8] & 0x7F) << 7 | static_cast<size_t>(h[9] & 0x7F)) +
                            ((h[5] & 0x10) ? 10 : 0);
        if (size > start_junk.size() - at) return false;
        at += size;
    }
    return at == start_junk.size();
}

// A Xing frame for a stream that came without one: the number of frames, of bytes and
// the seek table. Its header is the first audio frame's but for the bitrate, the
// smallest that holds the tag, and the CRC, which it doesn't get.
static std::vector<uint8_t> make_xing_frame(const MpegVersion version, const uint32_t samplerate, const size_t side_info_size,
                                            const uint8_t* first_header, const std::vector<size_t>& frame_pos, const size_t end) {
    constexpr int kTagSize = 4 + 4 + 4 + 4 + 100;
    const ChosenBitrate size = bytes_to_bitrate(version, samplerate, static_cast<int>(side_info_size), kTagSize, 0);
    std::vector<uint8_t> frame(4 + side_info_size + static_cast<size_t>(size.data_size), 0x00);
    frame[0] = first_header[0];
    frame[1] = static_cast<uint8_t>(first_header[1] | 1);
    frame[2] = static_cast<uint8_t>((first_header[2] & 0x0D) | (size.index << 4) | (size.padding ? 2 : 0));
    frame[3] = first_header[3];

    uint8_t* tag = frame.data() + 4 + side_info_size;
    const size_t bytes = end - frame_pos[0] + frame.size();
    std::memcpy(tag, "Xing", 4);
    write_be(tag + 4, 4, 7);   // frames, bytes and seek table
    write_be(tag + 8, 4, static_cast<uint32_t>(frame_pos.size()));
    write_be(tag + 12, 4, static_cast<uint32_t>(std::min<size_t>(bytes, 0xFFFFFFFF)));
    for (size_t k = 1; k < 100; ++k) {
        const size_t pos = frame_pos[k * frame_pos.size() / 100] - frame_pos[0] + frame.size();
        tag[16 + k] = static_cast<uint8_t>(std::min<size_t>(256 * pos / bytes, 255));
    }
    return frame;
}

// Writes the finished file through a temporary in the same directory and renames it
// into place. The rename is the only step that touches the destination, so an
// interrupted or failed run cannot leave a half-written file behind — and repacking
// a file onto itself is safe, since the input was read into memory long before.
static void write_file_atomically(const std::string& path, const std::vector<uint8_t>& bytes) {
    namespace fs = std::filesystem;
    const fs::path target(path);

    // Same directory keeps the rename on one filesystem, which is what makes it
    // atomic; a temp in /tmp could land on another and degrade to a copy.
    std::random_device entropy;
    fs::path temp = target;
    temp += ".mp3packer-" + std::to_string(entropy()) + ".tmp";

    {
        std::ofstream out(temp, std::ios::binary);
        if (!out) {
            throw std::runtime_error("Could not open output file: " + path);
        }
        out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        out.close();
        if (!out) {
            std::error_code ignored;
            fs::remove(temp, ignored);
            throw std::runtime_error("Could not write output file: " + path);
        }
    }

    std::error_code ec;
    fs::rename(temp, target, ec);
    if (ec) {
        std::error_code ignored;
        fs::remove(temp, ignored);
        throw std::runtime_error("Could not replace output file: " + path + ": " + ec.message());
    }
}

// The frame CRC covers the last two header bytes and the whole side info — not the
// audio — so rewriting the side info means recomputing it. CRC-16 with polynomial
// 0x8005, seeded to all ones, MSB first (ISO 11172-3 2.4.3.1).
static uint16_t frame_crc16(const uint8_t* header, const uint8_t* side_info, const size_t side_info_size) {
    uint32_t crc = 0xFFFF;
    const auto feed = [&crc](const uint8_t byte) {
        uint32_t value = static_cast<uint32_t>(byte) << 8;
        for (int bit = 0; bit < 8; ++bit) {
            value <<= 1;
            crc <<= 1;
            if ((value ^ crc) & 0x10000) crc ^= 0x8005;
        }
    };
    feed(header[2]);
    feed(header[3]);
    for (size_t i = 0; i < side_info_size; ++i) feed(side_info[i]);
    return static_cast<uint16_t>(crc & 0xFFFF);
}

// The bitrate table for a version, as indices into the frame header's 4-bit field.
// Index 0 (free) and 15 (reserved) are not usable.
static const int* bitrate_table_for(const MpegVersion version) {
    static const int mpeg1_bitrates[] = {0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320};
    static const int mpeg2_bitrates[] = {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160};
    return (version == MpegVersion::MPEG1) ? mpeg1_bitrates : mpeg2_bitrates;
}

// One frame's size in a constant-bitrate stream. The exact length is fractional —
// 144 * 128000 / 44100 is 417.96 — so a running remainder decides which frames
// carry the extra padding byte, which is the cycle a CBR encoder follows and what
// makes the stream come out at exactly the bitrate it claims.
static int cbr_frame_size(const MpegVersion version, const uint32_t samplerate,
                          const int bitrate_kbps, int& remainder, bool& padded) {
    const int mult = (version == MpegVersion::MPEG1) ? 144 : 72;
    const long long numer = static_cast<long long>(mult) * bitrate_kbps * 1000;
    const int base = static_cast<int>(numer / samplerate);
    remainder += static_cast<int>(numer % samplerate);
    padded = false;
    if (remainder >= static_cast<int>(samplerate)) {
        remainder -= static_cast<int>(samplerate);
        padded = true;
    }
    return base + (padded ? 1 : 0);
}

// The length of the Layer III frame whose header starts at p, with the version and
// sample-rate fields it carries, or a zero length if p does not start one.
struct RawHeader { size_t size; int version; int rate; };
static RawHeader raw_header(const uint8_t* p, const size_t avail) {
    if (avail < 4 || p[0] != 0xFF || (p[1] & 0xE0) != 0xE0) return {0, 0, 0};
    const int version = (p[1] >> 3) & 3, layer = (p[1] >> 1) & 3;
    const int bitrate = (p[2] >> 4) & 0xF, rate = (p[2] >> 2) & 3;
    if (version == 1 || layer != 1 || bitrate == 0 || bitrate == 15 || rate == 3) return {0, 0, 0};
    static const int rates[3] = {44100, 48000, 32000};
    const int* table = bitrate_table_for(version == 3 ? MpegVersion::MPEG1 : MpegVersion::MPEG2);
    const int hz = rates[rate] / (version == 3 ? 1 : (version == 2 ? 2 : 4));
    return {static_cast<size_t>((version == 3 ? 144 : 72) * table[bitrate] * 1000 / hz + ((p[2] >> 1) & 1)), version, rate};
}

void Packer::process(const std::string& input_file, const std::string& output_file,
                     int* out_bitrate_kbps) const {
    DEBUG_LOG("Reading input file " << input_file << "...");
    Mp3Reader reader(input_file);

    std::vector<Mp3Frame> all_frames;
    while (auto opt_frame = reader.read_next_frame()) {
        all_frames.push_back(std::move(*opt_frame)); // a copy here duplicated every frame's payload
    }

    if (all_frames.empty()) {
        throw std::runtime_error("No valid MP3 frames found!");
    }
    // with a first frame that isn't followed by the second, players start at
    // different frames, and some without what the others left in the reservoir
    const size_t broken_start = reader.starts_with_broken_frame() ? 1 : 0;

    bool has_xing = false;
    // removed unused xing_frame here
    const std::vector<uint8_t>& file = reader.data();
    if (is_xing_frame(all_frames[0], file)) {
        has_xing = true;
        // do not erase it! we must keep it to preserve the lame tag!
        // all_frames.erase(all_frames.begin());
        DEBUG_LOG("Detected XING header frame at beginning. Preserving it.");
    }
    // A VBRI frame used to go through as audio: its tag was dropped as ancillary
    // data, and a decoder that had been skipping it decoded a frame of silence in its
    // place instead. It holds no audio, so it is copied through whole and only its
    // numbers are brought up to date.
    const bool has_vbri = !has_xing && is_vbri_frame(all_frames[0], file);
    const bool has_tag_frame = has_xing || has_vbri;

    // The reader stops at the first thing that is not a frame and passes the rest
    // through untouched. When that is a trailing tag, nothing depends on it. When
    // audio resumes after it — a damaged frame, a second file's tag in a
    // concatenation — the first frame there reaches back main_data_begin bytes into
    // the reservoir it inherits, and the repack had rewritten that reservoir: those
    // frames decoded differently afterwards, thousands of samples' worth. Three
    // frames in a row count as audio, so a sync-like pair inside a trailing tag's
    // picture is not mistaken for any; fewer do when they end where the file or its
    // ID3v1 tag does.
    // There can be several breaks, so several runs of them.
    std::vector<std::vector<size_t>> tail_runs;   // offsets into the end junk
    size_t tail_reach = 0;
    {
        const auto& junk = reader.get_end_junk();
        const uint8_t* f0 = file.data() + frame_start_of(all_frames[0]);
        const RawHeader stream = raw_header(f0, 4);
        for (size_t at = 0; at + 4 <= junk.size(); ++at) {
            if (junk[at] != 0xFF) continue;
            std::vector<size_t> run;
            size_t w = at;
            for (;;) {
                const RawHeader h = raw_header(junk.data() + w, junk.size() - w);
                if (!h.size || h.version != stream.version || h.rate != stream.rate || w + h.size > junk.size()) break;
                run.push_back(w);
                w += h.size;
            }
            const bool to_the_end = w == junk.size() || (w + 128 == junk.size() && std::memcmp(junk.data() + w, "TAG", 3) == 0);
            if (run.empty() || (run.size() < 3 && !to_the_end)) continue;
            if (tail_runs.empty()) {
                // ffmpeg loses the frame right after the break, which leaves the next one to reach back
                for (size_t f = 0; f < std::min<size_t>(run.size(), 2); ++f) {
                    const size_t side = run[f] + 4 + ((junk[run[f] + 1] & 1) ? 0 : 2);
                    tail_reach = std::max(tail_reach, stream.version == 3 ? static_cast<size_t>(junk[side] << 1 | junk[side + 1] >> 7)
                                                                          : static_cast<size_t>(junk[side]));
                }
            }
            at = run.back() + raw_header(junk.data() + run.back(), junk.size() - run.back()).size - 1;
            tail_runs.push_back(std::move(run));
        }
    }
    
    size_t N = all_frames.size();
    DEBUG_LOG("Optimizing " << N << " audio frames...");

    std::vector<std::vector<uint8_t>> optimized_main_data(N);
    // The new side info goes into the frame itself. A worker owns its frame, and a
    // frame it gives up on keeps what it arrived with, which is what the verbatim
    // path reads — so a parallel array of side info was a copy of something each
    // frame already had, 200 bytes of it per frame.
    // plain uint8_t, not vector<bool>: worker threads write distinct indices concurrently,
    // and vector<bool>'s packed-bit storage would make that a genuine data race (RMW on a
    // shared word) even though each thread only touches its own logical element.
    std::vector<uint8_t> frame_was_optimized(N, 0);
    
    std::vector<uint8_t> global_res;
    size_t total_main = 0;
    for (const auto& frame : all_frames) total_main += frame.main_data_size;
    global_res.reserve(total_main);
    std::vector<size_t> frame_main_starts(N);
    for (size_t i = 0; i < N; ++i) {
        frame_main_starts[i] = global_res.size();
        // One copy, out of the file and into the reservoir view. A payload the file
        // does not hold in full is zero-filled to its declared length.
        const auto& fr = all_frames[i];
        global_res.insert(global_res.end(), file.data() + fr.main_data_offset,
                          file.data() + fr.main_data_offset + fr.main_data_avail);
        global_res.resize(frame_main_starts[i] + fr.main_data_size, 0x00);
    }

    // A frame may reach back further than the bytes the one before it has left: the
    // first ones of a stream cut out of a longer one, the first after a join, the one
    // after a damaged length. Decoders notice and don't play all of it, so those keep
    // their side info, their data starts where the bytes left do, and the count of
    // the missing ones is kept.
    const size_t first_audio = has_tag_frame ? 1 : 0;
    std::vector<uint8_t> frame_is_damaged(N, 0);
    std::vector<int> missing(N + 1, 0);
    const auto main_bytes = [&](const size_t i) {
        const auto& frame = all_frames[i];
        const int n_gr = frame.header.version == MpegVersion::MPEG1 ? 2 : 1;
        const int n_ch = frame.header.channel_mode == ChannelMode::Mono ? 1 : 2;
        size_t bits = 0;
        for (int gr = 0; gr < n_gr; ++gr)
            for (int ch = 0; ch < n_ch; ++ch) bits += frame.side_info.gr[gr][ch].part2_3_length;
        return (bits + 7) / 8;
    };
    size_t used = N > first_audio ? frame_main_starts[first_audio] : 0;   // where the bytes left start
    for (size_t i = first_audio; i < N; ++i) {
        const SideInfo& side = all_frames[i].side_info;
        const size_t reach = side.main_data_begin;
        const size_t left = frame_main_starts[i] - used;
        if (reach > left) missing[i] = static_cast<int>(reach - left);
        const size_t end = frame_main_starts[i] + main_bytes(i);   // `reach` too high
        const size_t next = frame_main_starts[i] + all_frames[i].main_data_size;
        // data running into the frames after it, which a decoder doesn't have yet
        if (end > next + reach) frame_is_damaged[i] = 1;
        used = std::min(next, std::max(used + reach, end) - reach);
        // values no decoder takes: what is left after one is each decoder's own business
        for (const auto& granule : side.gr)
            for (const GrChInfo& g : granule)
                if (g.big_values > 288 || (g.window_switching_flag && g.block_type == 0)) frame_is_damaged[i] = 1;
    }
    const auto missing_of = [&](const size_t i) { return missing[i]; };

    // ffmpeg skips the granules whose bytes are missing, and one after them that
    // reuses their scalefactors gets those it read last, in an earlier frame: there
    // they stay as they are.
    std::vector<uint8_t> keep_scalefactors(N, 0);
    for (size_t i = first_audio + 1; i < N; ++i) {
        const auto& scfsi = all_frames[i].side_info.scfsi;
        if (missing[i] == 0 || !std::any_of(&scfsi[0][0], &scfsi[0][0] + sizeof(scfsi) / sizeof(scfsi[0][0]), [](const bool b) { return b; })) continue;
        for (size_t j = i; j-- > first_audio;) {
            keep_scalefactors[j] = 1;
            if (missing[j] == 0) break;
        }
    }
    if (!tail_runs.empty()) keep_scalefactors[N - 1] = 1;

    unsigned int active_threads = num_threads > 0 ? num_threads : std::max(1u, std::thread::hardware_concurrency());

    const auto optimize_frames = [&](const size_t first, const size_t last) {
        // Per-call buffers, reused for every frame: the coder fills a spectrum and
        // zeroes only the tail it did not write.
        Spectrum spectra[2][2]{}, vcoeffs{};
        GranuleWork work[2][2];
        Mpeg1ScalefactorChannel chans[2];
        LsfScalefactors lsf[2];
        for (size_t i = first; i < last; ++i) {
            auto& frame = all_frames[i];
            if (has_vbri && i == 0) {
                optimized_main_data[i].clear();
                frame.side_info = SideInfo{};
                continue;
            }
            if (has_xing && i == 0) {
                // output frames are always written without CRC, so "Xing"/"Info" must be at
                // output mdr[0..3].
                //   No-CRC file: copy mdr verbatim (extended headers like "Lavf" at byte 120+
                //                contain gapless timing info that decoders rely on).
                //   CRC file:    "Xi"/"In" is in si[-2:], "ng"/"fo" at mdr[0].
                //                Prepend si[-2:] and copy standard Xing content (through LAME
                //                extension if present), trimming trailing zeros to save space.
                const uint8_t* mdr = file.data() + all_frames[i].main_data_offset;
                const size_t mdr_size = all_frames[i].main_data_avail;
                if (!all_frames[i].header.has_crc) {
                    optimized_main_data[i].assign(mdr, mdr + mdr_size);
                } else {
                    // CRC: recover "Xi"/"In" from the last 2 bytes of the original side_info
                    const uint8_t* sir = all_frames[i].side_info_raw;
                    const size_t sir_size = all_frames[i].side_info_size;
                    uint8_t b0 = (sir_size >= 2) ? sir[sir_size - 2] : 0x58;
                    uint8_t b1 = (sir_size >= 1) ? sir[sir_size - 1] : 0x69;
                    // mdr[0..1]="ng"/"fo", content (flags, counts...) at mdr[2..]
                    size_t keep = 2;
                    if (mdr_size >= 6) {
                        uint32_t fl = (static_cast<uint32_t>(mdr[2]) << 24) |
                                      (static_cast<uint32_t>(mdr[3]) << 16) |
                                      (static_cast<uint32_t>(mdr[4]) << 8) |
                                      static_cast<uint32_t>(mdr[5]);
                        keep += 4; // flags word
                        if (fl & 1) keep += 4;   // frame count
                        if (fl & 2) keep += 4;   // byte count
                        if (fl & 4) keep += 100; // TOC
                        if (fl & 8) keep += 4;   // quality
                        if (keep <= mdr_size && lame_extension_at(mdr + keep, mdr_size - keep))
                            keep += 36;
                    }
                    // Preserving means copying the tag whole: the fields we know how
                    // to size are not necessarily all of it, and an extension we do
                    // not recognise is exactly what trimming would silently drop.
                    keep = this->preserve_xing ? mdr_size : std::min(keep, mdr_size);
                    optimized_main_data[i] = {b0, b1};
                    optimized_main_data[i].insert(optimized_main_data[i].end(), mdr, mdr + keep);
                }
                frame.side_info = SideInfo{};
                continue;
            }
        int n_ch = (frame.header.channel_mode == ChannelMode::Mono) ? 1 : 2;
        int n_gr = (frame.header.version == MpegVersion::MPEG1) ? 2 : 1;

        if (const size_t lost = static_cast<size_t>(missing_of(i)); lost > 0) {
            const size_t bytes = main_bytes(i);
            const size_t want = bytes > lost ? bytes - lost : 0;
            const size_t from = frame_main_starts[i] + lost - frame.side_info.main_data_begin;
            const size_t have = std::min(want, global_res.size() - from);
            optimized_main_data[i].assign(global_res.begin() + static_cast<ptrdiff_t>(from),
                                          global_res.begin() + static_cast<ptrdiff_t>(from + have));
            optimized_main_data[i].resize(want, 0x00);
            continue;
        }

        BitstreamReader data_reader(global_res);
        size_t frame_main_start = frame_main_starts[i];
        size_t start_byte = (frame_main_start >= static_cast<size_t>(frame.side_info.main_data_begin)) ? (frame_main_start - static_cast<size_t>(frame.side_info.main_data_begin)) : 0;
        data_reader.seek_bit(start_byte * 8);

        BitstreamWriter writer;
        SideInfo side_copy = frame.side_info; // backup in case we fallback
        bool optimization_failed = false;
        
        try {
            if (!this->recompress_huffman) {
                optimization_failed = true; // fallback to raw copy of original data
            } else {
                const bool is_mpeg1 = frame.header.version == MpegVersion::MPEG1;
                // Every granule is read before any is written: a channel's two granules
                // have their scalefactors re-coded together, as granule 1 can reuse granule 0's.
                // One that has to stay as it is keeps the whole frame so, but the others are
                // still read: a damaged one among them matters more.
                const char* keep = nullptr;
                for (int gr = 0; gr < n_gr; ++gr) {
                for (int ch = 0; ch < n_ch; ++ch) {
                    const GrChInfo& g = frame.side_info.gr[gr][ch];
                    GranuleWork& wk = work[gr][ch];
                    wk.sf_truncated = false;
                    size_t gc_orig_start = data_reader.tell_bit();

                    int slen1 = 0, slen2 = 0;

                    // Where decoders disagree about what a granule holds, the only
                    // repack that is lossless for every one of them is the original
                    // bits. An LSF mixed block is such a case: ffmpeg and the ISO
                    // reference put region0's end 36 coefficients in, minimp3 48, so
                    // whichever boundary we decoded with, re-encoding fixes the
                    // tables to it and changes what the other decoders hear.
                    if (!is_mpeg1 && g.window_switching_flag && g.block_type == 2 && g.mixed_block_flag) {
                        keep = "lsf mixed block: decoders disagree on region0";
                        data_reader.seek_bit(gc_orig_start + side_copy.gr[gr][ch].part2_3_length);
                        continue;
                    }
                    if (is_mpeg1) {
                        static constexpr int slen1_tab[] = {0, 0, 0, 0, 3, 1, 1, 1, 2, 2, 2, 3, 3, 3, 4, 4};
                        static constexpr int slen2_tab[] = {0, 1, 2, 3, 0, 1, 2, 3, 1, 2, 3, 1, 2, 3, 2, 3};
                        slen1 = slen1_tab[g.scalefac_compress];
                        slen2 = slen2_tab[g.scalefac_compress];
                    }

                    size_t sf_bits = 0;
                    if (!is_mpeg1) {
                        // LSF (MPEG-2/2.5): different band-group layout and slen
                        // decomposition (ISO 13818-3 Annex B).
                        sf_bits = lsf_part2_bits(g, frame.header.is_stereo && ch == 1);
                    } else if (g.window_switching_flag && g.block_type == 2) {
                        sf_bits = g.mixed_block_flag
                                  ? static_cast<size_t>(17 * slen1 + 18 * slen2)
                                  : static_cast<size_t>(18 * slen1 + 18 * slen2);
                    } else {
                        // A band group whose scfsi bit is set in granule 1 reuses
                        // granule 0's values and occupies no bits at all.
                        if (gr == 0 || !frame.side_info.scfsi[ch][0]) sf_bits += static_cast<size_t>(6 * slen1);
                        if (gr == 0 || !frame.side_info.scfsi[ch][1]) sf_bits += static_cast<size_t>(5 * slen1);
                        if (gr == 0 || !frame.side_info.scfsi[ch][2]) sf_bits += static_cast<size_t>(5 * slen2);
                        if (gr == 0 || !frame.side_info.scfsi[ch][3]) sf_bits += static_cast<size_t>(5 * slen2);
                    }
                    wk.sf_start = gc_orig_start;
                    wk.sf_bits = sf_bits;

                    const bool mixed = g.window_switching_flag && g.block_type == 2 && g.mixed_block_flag;
                    if (data_reader.tell_bit() + sf_bits <= data_reader.size_bits()) {
                        if (is_mpeg1 && !mixed) {
                            Mpeg1Scalefactors& s = chans[ch].gr[gr];
                            s.short_block = g.window_switching_flag && g.block_type == 2;
                            s.scalefac_scale = g.scalefac_scale;
                            s.preflag = g.preflag;
                            s.scalefac_compress = static_cast<uint8_t>(g.scalefac_compress & 15);
                            s.global_gain = g.global_gain;
                            std::copy(g.subblock_gain, g.subblock_gain + 3, s.subblock_gain);
                            if (gr == 0) std::copy(frame.side_info.scfsi[ch], frame.side_info.scfsi[ch] + 4, chans[ch].scfsi);
                            mpeg1_read_scalefactors(data_reader, chans[ch], gr);
                        } else if (!is_mpeg1 && !mixed && !(frame.header.is_stereo && ch == 1)) {
                            LsfScalefactors& s = lsf[ch];
                            s.short_block = g.window_switching_flag && g.block_type == 2;
                            s.scalefac_scale = g.scalefac_scale;
                            s.scalefac_compress = g.scalefac_compress;
                            s.global_gain = g.global_gain;
                            std::copy(g.subblock_gain, g.subblock_gain + 3, s.subblock_gain);
                            lsf_read_scalefactors(data_reader, s);
                        } else {
                            data_reader.seek_bit(gc_orig_start + sf_bits);
                        }
                    } else if (!is_mpeg1) {
                        // Rare edge (reservoir truncated mid-scalefactors); the MPEG1
                        // field-by-field path below does not apply to LSF's band
                        // layout, so fall back to a verbatim copy of the frame.
                        throw std::runtime_error("LSF scalefactor span exceeds reservoir data");
                    } else {
                        // The span reaches past the end of the reservoir data, where
                        // what a read returns depends on the width it was made at, so
                        // the fields are read and written one at a time.
                        wk.sf_truncated = true;
                        for_each_mpeg1_field(g, gr == 1, frame.side_info.scfsi[ch], [&](const int k, const int slen) {
                            wk.sf_fields[k] = static_cast<int>(data_reader.read_bits(slen));
                        });
                    }

                    HuffmanConfig orig_cfg = {
                        g.region0_count,
                        g.region1_count,
                        g.big_values,
                        g.table_select[0],
                        g.table_select[1],
                        g.table_select[2],
                        g.count1table_select,
                        g.window_switching_flag,
                        g.block_type,
                        g.mixed_block_flag
                    };
                    int scalefac_bits = static_cast<int>(data_reader.tell_bit() - gc_orig_start);
                    int max_huff_bits = side_copy.gr[gr][ch].part2_3_length - scalefac_bits;
                    Spectrum& coeffs = spectra[gr][ch];
                    // Nor do they agree on a damaged granule, whose bits end among its
                    // scalefactors or big values, or that declares more of those than
                    // there are coefficients. Decoders read on past it, into bytes that
                    // depend on how the frames are laid out.
                    HuffmanOptimizer::Ending ending;
                    if (!HuffmanOptimizer::decode_quantized_coefficients(coeffs, orig_cfg, data_reader, frame.header.samplerate, max_huff_bits, &ending) || max_huff_bits < 0) {
                        frame_is_damaged[i] = 1;
                        throw std::runtime_error("damaged granule");
                    }
                    // The other such case: a last count1 quad that runs past
                    // part2_3_length. We read it whole, as the original mp3packer did;
                    // ffmpeg and the ISO reference drop it; minimp3 keeps it only if
                    // just its sign bits overran. Re-encoding would write it inside
                    // the limit, and every decoder would then play it. When what is kept
                    // was read past the limit, it comes from whatever is laid out next.
                    if (ending.read_past) frame_is_damaged[i] = 1;
                    // Bits left with room for two more values are half a quad to minimp3
                    // and stuffing to the others: they have to stay, unless it is zeros.
                    if (ending.half_quad) keep = "bits left after the last whole quad";
                    if (data_reader.tell_bit() > gc_orig_start + side_copy.gr[gr][ch].part2_3_length) {
                        keep = "granule overruns part2_3_length";
                    }
                    if (!keep) wk.best = HuffmanOptimizer::find_best_config(coeffs, orig_cfg, frame.header.samplerate);
                    data_reader.seek_bit(gc_orig_start + side_copy.gr[gr][ch].part2_3_length);
                }
                }
                if (keep) throw std::runtime_error(keep);

                bool recoded[2] = {false, false};
                if (is_mpeg1) {
                    for (int ch = 0; ch < n_ch; ++ch) {
                        // the right channel's scalefactors above its last nonzero band
                        // are intensity positions, not steps
                        bool eligible = !(frame.header.is_stereo && ch == 1) && !keep_scalefactors[i];
                        for (int gr = 0; gr < 2 && eligible; ++gr) {
                            const GrChInfo& g = frame.side_info.gr[gr][ch];
                            eligible = !work[gr][ch].sf_truncated &&
                                       !(g.window_switching_flag && g.block_type == 2 && g.mixed_block_flag) &&
                                       mpeg1_mark_active(chans[ch].gr[gr], spectra[gr][ch], frame.header.samplerate);
                        }
                        // granule 1 reuses values only from a granule 0 that carries data
                        if (!eligible || !mpeg1_recode_scalefactors(chans[ch], chans[ch].gr[0].any_nonzero)) continue;
                        recoded[ch] = true;
                        for (int gr = 0; gr < 2; ++gr) {
                            GrChInfo& g = frame.side_info.gr[gr][ch];
                            g.scalefac_scale = chans[ch].gr[gr].scalefac_scale;
                            g.preflag = chans[ch].gr[gr].preflag;
                            g.scalefac_compress = chans[ch].gr[gr].scalefac_compress;
                            g.global_gain = chans[ch].gr[gr].global_gain;
                            std::copy(chans[ch].gr[gr].subblock_gain, chans[ch].gr[gr].subblock_gain + 3, g.subblock_gain);
                        }
                        std::copy(chans[ch].scfsi, chans[ch].scfsi + 4, frame.side_info.scfsi[ch]);
                    }
                } else {
                    for (int ch = 0; ch < n_ch; ++ch) {
                        // the right channel under intensity stereo reads scalefac_compress
                        // differently, and its free cells are intensity positions
                        const GrChInfo& g = frame.side_info.gr[0][ch];
                        const bool eligible = !(frame.header.is_stereo && ch == 1) &&
                                              !(g.window_switching_flag && g.block_type == 2 && g.mixed_block_flag) &&
                                              lsf_mark_active(lsf[ch], spectra[0][ch], frame.header.samplerate);
                        if (!eligible || !lsf_recode_scalefactors(lsf[ch])) continue;
                        recoded[ch] = true;
                        GrChInfo& out = frame.side_info.gr[0][ch];
                        out.scalefac_scale = lsf[ch].scalefac_scale;
                        out.scalefac_compress = lsf[ch].scalefac_compress;
                        out.global_gain = lsf[ch].global_gain;
                        std::copy(lsf[ch].subblock_gain, lsf[ch].subblock_gain + 3, out.subblock_gain);
                    }
                }

                for (int gr = 0; gr < n_gr; ++gr) {
                for (int ch = 0; ch < n_ch; ++ch) {
                    GrChInfo& g = frame.side_info.gr[gr][ch];
                    const GranuleWork& wk = work[gr][ch];
                    size_t out_start = writer.tell_bit();
                    if (recoded[ch]) {
                        if (is_mpeg1) mpeg1_write_scalefactors(writer, chans[ch], gr);
                        else lsf_write_scalefactors(writer, lsf[ch]);
                    } else if (!wk.sf_truncated) {
                        data_reader.seek_bit(wk.sf_start);
                        writer.copy_from(data_reader, wk.sf_bits);
                    } else {
                        for_each_mpeg1_field(side_copy.gr[gr][ch], gr == 1, side_copy.scfsi[ch], [&](const int k, const int slen) {
                            writer.write_bits(static_cast<uint32_t>(wk.sf_fields[k]), slen);
                        });
                    }

                    const Spectrum& coeffs = spectra[gr][ch];
                    const HuffmanConfig& best_cfg = wk.best;
                    size_t scalefac_end_bit = writer.tell_bit();
                    HuffmanOptimizer::encode_quantized_coefficients(coeffs, best_cfg, writer, frame.header.samplerate);

                    // round-trip verification: re-decode the bytes we just wrote and compare
                    {
                        int huff_bits = static_cast<int>(writer.tell_bit() - scalefac_end_bit);
                        BitstreamReader vrdr(writer.data());
                        vrdr.seek_bit(scalefac_end_bit);
                        HuffmanOptimizer::decode_quantized_coefficients(vcoeffs, best_cfg, vrdr, frame.header.samplerate, huff_bits);
                        for (int ci = 0; ci < 576; ++ci) {
                            if (vcoeffs[ci] != coeffs[ci]) {
                                optimization_failed = true;
                                break;
                            }
                        }
                    }

                    g.big_values = best_cfg.big_values;
                    g.region0_count = best_cfg.region0_count;
                    g.region1_count = best_cfg.region1_count;
                    g.table_select[0] = best_cfg.table0;
                    g.table_select[1] = best_cfg.table1;
                    g.table_select[2] = best_cfg.table2;
                    g.count1table_select = best_cfg.count1_table_select;
                    g.part2_3_length = static_cast<uint16_t>(writer.tell_bit() - out_start);
                }
                }
            }
        } catch (const std::exception&) {
            optimization_failed = true;
        }

        int total_orig_bits = 0;
        for (int gr = 0; gr < n_gr; ++gr) {
            for (int ch = 0; ch < n_ch; ++ch) {
                total_orig_bits += side_copy.gr[gr][ch].part2_3_length;
            }
        }
        int total_orig_bytes = (total_orig_bits + 7) / 8;

        std::vector<uint8_t> new_main = writer.data();
        if (optimization_failed || new_main.size() >= static_cast<size_t>(total_orig_bytes)) {
            // fallback: no improvement or failure — preserve original side_info bits via patch_mdb.
            // The length comes from the side info's part2_3 fields, which on a
            // malformed file can claim more than the stream actually holds; what is
            // missing is zero-filled, the same answer the reservoir already gives a
            // frame whose payload the file truncates.
            const size_t want = static_cast<size_t>(total_orig_bytes);
            const size_t have = std::min(want, global_res.size() - start_byte);
            new_main.assign(global_res.begin() + static_cast<ptrdiff_t>(start_byte),
                            global_res.begin() + static_cast<ptrdiff_t>(start_byte + have));
            new_main.resize(want, 0x00);
            frame.side_info = side_copy;
        } else {
            // strictly smaller: use compressed data and re-serialize updated side_info
            frame_was_optimized[i] = true;
        }

        optimized_main_data[i] = new_main;
        }
    };

    // Spawning and joining threads costs more than the work when there is no
    // Huffman search to do: without -z a frame's worth of work is a slice copy, and
    // sixteen threads were being created to share it.
    constexpr size_t frames_per_block = 32;
    const size_t blocks = (N + frames_per_block - 1) / frames_per_block;
    const auto optimize_block = [&](const size_t block) {
        const size_t first = block * frames_per_block;
        optimize_frames(first, std::min(N, first + frames_per_block));
    };
    if (!this->recompress_huffman) {
        optimize_frames(0, N);
    } else if (this->parallel_for) {
        this->parallel_for(blocks, optimize_block);
    } else if (active_threads == 1) {
        optimize_frames(0, N);
    } else {
        std::atomic<size_t> next_block{0};
        const auto worker = [&] {
            for (size_t block; (block = next_block.fetch_add(1)) < blocks;) optimize_block(block);
        };
        std::vector<std::thread> threads;
        threads.reserve(active_threads);
        for (unsigned int t = 0; t < active_threads; ++t) {
            threads.emplace_back(worker);
        }
        for (auto& thread : threads) {
            thread.join();
        }
    }
    
    this->damaged_frames = static_cast<size_t>(std::count(frame_is_damaged.begin(), frame_is_damaged.end(), uint8_t{1})) + broken_start;
    if (this->damaged_frames > 0 && this->refuse_damaged) return;

    DEBUG_LOG("Huffman optimization completed. Running reservoir constraint solver...");

    // backward pass (constraint solver for carry-over reservoir)
    MpegVersion version = all_frames[0].header.version;
    uint32_t samplerate = all_frames[0].header.samplerate;
    ChannelMode channel_mode = all_frames[0].header.channel_mode;
    
    DEBUG_LOG("Reservoir carryover calculated. Writing output stream...");
    
    // Nothing is opened here: the output is assembled in memory and written at the
    // end through a temporary file, so an interrupted run leaves the destination
    // exactly as it was.

    // The file is assembled in memory and written once at the end. Writing it
    // frame by frame meant three stream writes per frame, and the Xing patch-up
    // then had to seek back through them.
    std::vector<uint8_t> out_bytes;
    out_bytes.reserve(total_main + N * 40 + reader.get_start_junk().size() + reader.get_end_junk().size());
    (void)total_main;
    const auto append = [&out_bytes](const uint8_t* p, const size_t n) {
        out_bytes.insert(out_bytes.end(), p, p + n);
    };

    // write start junk (id3v2)
    const auto& start_junk = reader.get_start_junk();
    if (!start_junk.empty()) {
        append(start_junk.data(), start_junk.size());
    }
    
    // track where the xing frame starts in the file
    const size_t xing_header_file_pos = has_xing ? out_bytes.size() : SIZE_MAX;
    
    // A frame keeps its CRC only if it arrived with one and the caller asked to
    // keep it. Like the stereo mode, this is read per frame rather than from
    // frame 0 — nothing guarantees an encoder protected every frame or none.
    // The xing frame is the exception: encoders place its "Xing"/"Info" tag at
    // header + side_info, skipping the crc field, so the tag straddles the end of
    // the side info on a protected frame. The payload we rebuild normalises that to
    // start at main_data[0], which only lands where readers look if no crc follows
    // the header. It carries no audio, so it simply never gets one.
    const auto side_info_of = [&](const size_t index) {
        return static_cast<int>(all_frames[index].side_info_size);
    };

    const auto crc_size_of = [&](const size_t index) {
        if (has_xing && index == 0) return 0;
        return ((this->keep_crc || missing_of(index) > 0) && all_frames[index].header.has_crc) ? 2 : 0;
    };

    // When the frames after a break reach back into the reservoir, what they find
    // has to be what they found before, for every decoder — and decoders differ in
    // what they keep across a break, how long the kept region may be, and how they
    // conceal a reach it cannot satisfy. The only arrangement that is the same for
    // all of them is the same bytes: so the last stretch before the break is copied
    // as it arrived, frames and all, from a frame F onwards. F's own back-reference
    // (K bytes) is the one seam, and it is met by closing the repacked part with
    // those K original bytes as ancillary data. F is chosen near the break with the
    // seam workable: the repacked part's unconsumed bytes, which is what a decoder
    // carries into F, must stay within the 511 every decoder keeps whole. Failing
    // every candidate, F is the first audio frame and the head is not repacked.
    size_t n_lay = N;          // frames laid out afresh; [n_lay, N) go through as they arrived
    size_t glue = 0;           // original bytes closing the repacked part, for F to reach back into
    const int reservoir_cap = (version == MpegVersion::MPEG1) ? 511 : 255;
    const FrameLayout layout(version, samplerate, reservoir_cap);
    // A tag frame keeps the size its tag needs, or with --preserve-xing the one it
    // arrived at, and no audio reaches back into it.
    const auto tag_bitrate = [&]() {
        if (this->preserve_xing)
            return bitrate_at_index(version, samplerate, side_info_of(0), all_frames[0].header.bitrate.index,
                                    all_frames[0].header.bitrate.padding, crc_size_of(0));
        return bytes_to_bitrate(version, samplerate, side_info_of(0), static_cast<int>(optimized_main_data[0].size()),
                                crc_size_of(0));
    };
    const auto layout_frame = [&](const size_t i) {
        LayoutFrame f;
        f.need = static_cast<int>(optimized_main_data[i].size());
        f.overhead = 4 + crc_size_of(i) + side_info_of(i);
        if (i == 0 && has_vbri) {
            f.fixed = true;
            f.fixed_index = all_frames[0].header.bitrate.index;
            f.fixed_padding = all_frames[0].header.padding;
        } else if (i == 0 && has_xing) {
            const ChosenBitrate b = tag_bitrate();
            f.fixed = true;
            f.fixed_index = b.index;
            f.fixed_padding = b.padding;
        }
        f.missing = missing_of(i);
        return f;
    };
    bool seamed = false;
    if (tail_reach > 0) {
        n_lay = first_audio;
        // a constant bitrate cannot be held across frames copied at their own sizes
        if (!(this->constant_bitrate || this->min_bitrate_kbps > 0) && N > first_audio + 1) {
            // the cheapest way into each of the last frames, for every candidate at once
            std::vector<LayoutFrame> all(N);
            for (size_t i = 0; i < N; ++i) all[i] = layout_frame(i);
            const size_t first = N > 65 ? N - 65 : 0;
            const auto costs = layout.costs_from(all, first);
            for (size_t f = N - 1; f > first_audio && f + 64 >= N; --f) {
                const size_t k = all_frames[f].side_info.main_data_begin;   // still the input's
                if (k > frame_main_starts[f] || static_cast<int>(k) > reservoir_cap || missing_of(f) > 0) continue;
                LayoutFrame last = all[f - 1];
                last.need += static_cast<int>(k);
                if (layout.seam_fits(costs[f - 1 - first], last, {static_cast<int>(k), f >= 2 && missing_of(f - 1) == 0})) {
                    n_lay = f;
                    glue = k;
                    seamed = true;
                    break;
                }
            }
        }
        if (glue > 0) {
            auto& last = optimized_main_data[n_lay - 1];
            last.insert(last.end(), global_res.begin() + static_cast<ptrdiff_t>(frame_main_starts[n_lay] - glue),
                        global_res.begin() + static_cast<ptrdiff_t>(frame_main_starts[n_lay]));
        }
        for (size_t k = n_lay; k < N; ++k) optimized_main_data[k].clear();
    }

    // The reservoir is described rather than built. Deciding a frame's size and its
    // reservoir offset takes lengths only, so the first pass records the pieces —
    // each frame's data, and the run of zeros left at the end where the reservoir
    // cannot be read back — and the second pass reads them straight out of the
    // frames' own buffers. Concatenating them first was a second copy of the whole
    // audio and an allocation to hold it.
    size_t reservoir_bytes = 0;
    int current_reservoir = 0; // free space in past payloads

    const int max_reservoir_bytes = (version == MpegVersion::MPEG1) ? 511 : 255;

    // --- constant bitrate ---------------------------------------------------
    //
    // Walking the layout with every frame pinned to one bitrate answers whether
    // that bitrate is usable: a frame's payload has to come out of its own slot
    // plus whatever earlier frames banked, and the back-reference only reaches
    // 511 bytes (255 for LSF). Nothing here re-runs the search — it reads the
    // sizes the repack already produced — so the whole scan costs one pass per
    // candidate bitrate.
    const int* bitrates = bitrate_table_for(version);
    bool keep_missing = true;
    const auto cbr_fits = [&](const int bitrate_kbps) {
        int remainder = 0, reservoir = 0;
        for (size_t i = 0; i < n_lay; ++i) {
            if (has_vbri && i == 0) continue;   // copied whole at its own size
            bool padded = false;
            const int data_size = cbr_frame_size(version, samplerate, bitrate_kbps, remainder, padded)
                                  - 4 - crc_size_of(i) - side_info_of(i);
            if (data_size < 0) return false;
            const int needed = static_cast<int>(optimized_main_data[i].size());
            if (has_xing && i == 0) {
                // The Xing frame is preserved rather than rebuilt, so it has to fit
                // as it stands; if it arrived larger than the audio needs, it is what
                // raises the floor rather than being left as one odd frame.
                if (needed > data_size) return false;
                reservoir = 0;
                continue;
            }
            if (keep_missing && missing_of(i) > 0 && reservoir + missing_of(i) > max_reservoir_bytes) return false;
            const int projected = reservoir + data_size - needed;
            if (projected < 0) return false;
            reservoir = std::min(projected, max_reservoir_bytes);
        }
        return true;
    };

    int cbr_bitrate = 0;          // 0 means variable bitrate
    int cbr_index = 0;
    // A Xing frame is only one for a player that finds it where the audio should start:
    // after other bytes ffmpeg plays it. What comes in there at a constant bitrate goes
    // out at one, or its length would be worked out wrong.
    const bool xing_fits = follows_id3v2(reader.get_start_junk());
    const bool stay_constant = this->add_xing && !has_tag_frame && !xing_fits &&
        std::all_of(all_frames.begin(), all_frames.end(), [&](const Mp3Frame& f) {
            return f.header.bitrate.index == all_frames[0].header.bitrate.index;
        });
    const bool asked_cbr = this->constant_bitrate || this->min_bitrate_kbps > 0;
    const bool want_cbr = asked_cbr || stay_constant;
    if (want_cbr) {
        // a cut start that no bitrate can keep as it is doesn't rule them all out
        for (int index = 1; index <= 28 && cbr_bitrate == 0; ++index) {
            keep_missing = index <= 14;
            const int i = (index - 1) % 14 + 1;
            // The floor only raises the starting point; a bitrate the frames do not
            // fit in is never usable, so feasibility is checked either way. Forcing
            // an under-sized bitrate would produce a structurally broken file.
            if (bitrates[i] < this->min_bitrate_kbps) continue;   // floor, rounded up
            if (!cbr_fits(bitrates[i])) continue;
            cbr_bitrate = bitrates[i];
            cbr_index = i;
        }
        if (cbr_bitrate == 0 && asked_cbr) {
            throw std::runtime_error("no constant bitrate can hold this file");
        }
    }
    if (out_bitrate_kbps) *out_bitrate_kbps = cbr_bitrate;
    if (this->report_bitrate_only) return;

    std::vector<ChosenBitrate> chosen_bitrates(N);
    int cbr_remainder = 0;

    // Variable bitrate: every frame's bitrate and padding from the layout that makes
    // the stream as short as it can be (see FrameLayout).
    std::vector<LayoutStep> steps;
    if (cbr_bitrate == 0) {
        std::vector<LayoutFrame> frames(n_lay);
        for (size_t i = 0; i < n_lay; ++i) frames[i] = layout_frame(i);
        const LayoutSeam seam{static_cast<int>(glue), n_lay >= 2 && missing_of(n_lay - 1) == 0};
        steps = layout.solve(frames, seamed ? &seam : nullptr);
    }

    // pass 1: build global_main_data and calculate main_data_begin
    for (size_t i = 0; i < n_lay; ++i) {
        auto& side = all_frames[i].side_info;

        int max_reservoir = max_reservoir_bytes;

        ChosenBitrate bitrate_use{};
        if (has_vbri && i == 0) {
            chosen_bitrates[0] = {all_frames[0].header.padding, 0, all_frames[0].header.bitrate.index};
            current_reservoir = 0;
            continue;
        }
        if (cbr_bitrate != 0) {
            bool padded = false;
            const int frame_size = cbr_frame_size(version, samplerate, cbr_bitrate, cbr_remainder, padded);
            bitrate_use = {padded, frame_size - 4 - crc_size_of(i) - side_info_of(i), cbr_index};
        } else if (has_xing && i == 0) {
            // With --preserve-xing the frame keeps the length the encoder gave it:
            // dropping the crc frees exactly the two bytes the recovered "Xi"/"In"
            // takes back, so the tag lands in the payload it came out of, byte for byte.
            bitrate_use = tag_bitrate();
        } else {
            bitrate_use = {steps[i].padding, steps[i].data_size, steps[i].index};
        }

        int data_size = bitrate_use.data_size;

        // if this frame would push reservoir past 511, absorb excess as ancillary zeros
        // (guaranteed to fit: excess = proj - max <= data_size - main_size since current_reservoir <= max)
        int projected_reservoir = current_reservoir + data_size - static_cast<int>(optimized_main_data[i].size());
        if (projected_reservoir > max_reservoir) {
            int excess = projected_reservoir - max_reservoir;
            auto& piece = optimized_main_data[i];
            const size_t keep_last = (i + 1 == n_lay) ? glue : 0;
            piece.insert(piece.end() - static_cast<ptrdiff_t>(keep_last), static_cast<size_t>(excess), uint8_t{0});
            projected_reservoir = max_reservoir;
        }

        // for the Xing frame, pad to data_size before pushing so pass 2
        // doesn't read audio bytes to fill the remainder of the payload
        if (has_xing && i == 0 && static_cast<int>(optimized_main_data[0].size()) < data_size)
            optimized_main_data[0].resize(static_cast<size_t>(data_size), 0x00);

        if (missing_of(i) > 0 && current_reservoir + missing_of(i) > max_reservoir_bytes) {
            ++this->damaged_frames;
            if (this->refuse_damaged) return;
        }
        side.main_data_begin = static_cast<uint16_t>(std::min(current_reservoir + missing_of(i), max_reservoir_bytes));
        reservoir_bytes += optimized_main_data[i].size();
        current_reservoir = projected_reservoir;
        chosen_bitrates[i] = bitrate_use;

        if (has_xing && i == 0)
            current_reservoir = 0;
    }
    
    if (glue > 0 && current_reservoir > 0) {
        // Slack after the seam would lengthen what F inherits. As much of it as the
        // last repacked frame's back-reference can absorb goes in front of that
        // frame's data instead — its data starts later and its main_data_begin
        // shrinks by as much — and the rest stays ahead of the seam bytes, which the
        // choice of F has already shown to fit.
        const size_t slack = static_cast<size_t>(current_reservoir);
        const size_t last = n_lay - 1;
        auto& last_side = all_frames[last].side_info;
        const size_t moved = last >= 1 && missing_of(last) == 0 ? std::min<size_t>(slack, last_side.main_data_begin) : 0;
        if (moved > 0) optimized_main_data[last - 1].insert(optimized_main_data[last - 1].end(), moved, uint8_t{0});
        last_side.main_data_begin = static_cast<uint16_t>(last_side.main_data_begin - moved);
        auto& piece = optimized_main_data[last];
        piece.insert(piece.end() - static_cast<ptrdiff_t>(glue), slack - moved, uint8_t{0});
        reservoir_bytes += slack;
        current_reservoir = 0;
    }

    // Whatever the last frame leaves unread is emitted as zeros.
    const size_t reservoir_tail_zeros = static_cast<size_t>(std::max(0, current_reservoir));
    reservoir_bytes += reservoir_tail_zeros;
    
    // pass 2: write physical file
    //
    // Every entry in all_frames is a frame the source actually declared, each
    // worth a fixed number of samples; omitting one shortens the decoded audio
    // by exactly that much regardless of where in the file it falls. A frame
    // whose own optimized_main_data is empty isn't redundant — genuinely quiet
    // material can compress a granule down to a reservoir back-reference with
    // nothing new of its own — so every frame is written, unconditionally.
    const size_t N_out = N;


    // A frame's slot is a window over that sequence and generally spans more than one
    // piece — that is what a bit reservoir is for — so the read side is a cursor.
    size_t cursor_frame = 0, cursor_offset = 0, cursor_read = 0;
    const auto emit_reservoir = [&](size_t want) {
        while (want > 0 && cursor_read < reservoir_bytes) {
            if (cursor_frame < N) {
                const auto& piece = optimized_main_data[cursor_frame];
                if (cursor_offset >= piece.size()) {
                    ++cursor_frame;
                    cursor_offset = 0;
                    continue;
                }
                const size_t take = std::min(want, piece.size() - cursor_offset);
                append(piece.data() + cursor_offset, take);
                cursor_offset += take;
                cursor_read += take;
                want -= take;
                continue;
            }
            // Past the last frame's data: the tail the reservoir never gives back.
            const size_t take = std::min(want, reservoir_bytes - cursor_read);
            out_bytes.resize(out_bytes.size() + take, 0x00);
            cursor_read += take;
            want -= take;
        }
        return want; // whatever the reservoir could not supply
    };

    // audio frame byte positions in the output file (index 0 = first audio frame, i.e. frame 1 if has_xing)
    std::vector<size_t> audio_frame_file_pos;
    const size_t vbri_file_pos = has_vbri ? out_bytes.size() : SIZE_MAX;

    for (size_t i = 0; i < N_out; ++i) {
        const auto& frame = all_frames[i];
        const auto& side = frame.side_info;

        if (i >= first_audio)
            audio_frame_file_pos.push_back(out_bytes.size());

        if ((has_vbri && i == 0) || i >= n_lay) {
            chosen_bitrates[i] = {frame.header.padding, 0, frame.header.bitrate.index};
            const size_t start = frame_start_of(frame);
            const size_t size = frame.header.bitrate.frame_size;
            const size_t have = start < file.size() ? std::min(size, file.size() - start) : 0;
            append(file.data() + start, have);
            out_bytes.resize(out_bytes.size() + (size - have), 0x00);
            continue;
        }

        ChosenBitrate bitrate_use = chosen_bitrates[i];

        uint32_t h = 0xFFE00000;
        uint32_t version_bits = 2; // MPEG2
        if (version == MpegVersion::MPEG1) version_bits = 3;
        else if (version == MpegVersion::MPEG25) version_bits = 0;
        h |= (version_bits << 19);
        // bit 17 marks Layer III; bit 16 is the protection bit, which is *clear*
        // when a CRC follows the header.
        const int frame_crc_size = crc_size_of(i);
        h |= (1 << 17);
        if (frame_crc_size == 0) h |= (1 << 16);
        h |= (static_cast<uint32_t>(bitrate_use.index) << 12) | (get_samplerate_index(version, samplerate) << 10);
        // Mode and mode_extension come from this frame, not from frame 0: an encoder
        // may switch a stereo pair between plain L/R and joint stereo per frame, and
        // the main_data we are copying through is coded accordingly. Writing frame 0's
        // mode for the whole file silently mislabels every frame that differs — a
        // joint/MS frame emitted as plain stereo leaves the decoder with mid/side
        // values it never un-rotates, which destroys the audio while staying
        // structurally valid.
        h |= static_cast<uint32_t>(bitrate_use.padding ? 1 : 0) << 9
           | (static_cast<uint32_t>(frame.header.channel_mode) << 6);
        // The extension means nothing outside joint stereo, but ffmpeg lowers the gain by it anyway.
        const size_t mode_at = frame_start_of(frame) + 3;
        h |= mode_at < file.size() ? file[mode_at] & 0x30u : 0u;
        h |= static_cast<uint32_t>(frame.header.copyright ? 1 : 0) << 3;
        h |= static_cast<uint32_t>(frame.header.original ? 1 : 0) << 2;
        h |= static_cast<uint32_t>(frame.header.emphasis);

        uint8_t head[4];
        head[0] = static_cast<uint8_t>(h >> 24); head[1] = static_cast<uint8_t>(h >> 16); head[2] = static_cast<uint8_t>(h >> 8); head[3] = static_cast<uint8_t>(h);

        std::vector<uint8_t> new_side;
        if (has_xing && i == 0) {
            new_side.assign(frame.side_info_size, 0);
        } else if (frame_was_optimized[i]) {
            new_side = serialize_side_info(frame.header, side);
        } else {
            new_side = patch_mdb(frame.side_info_raw, frame.side_info_size, version, side.main_data_begin);
        }

        append(head, 4);
        if (frame_crc_size == 2) {
            // Computed over the header and side info we are about to emit, not the
            // ones that arrived: the side info has been rewritten.
            const uint16_t crc = frame_crc16(head, new_side.data(), new_side.size());
            const uint8_t crc_bytes[2] = {static_cast<uint8_t>(crc >> 8), static_cast<uint8_t>(crc & 0xFF)};
            append(crc_bytes, 2);
        }
        append(new_side.data(), new_side.size());

        const int data_size = bitrate_use.data_size;
        const size_t short_by = emit_reservoir(static_cast<size_t>(data_size));
        if (short_by > 0) {
            out_bytes.resize(out_bytes.size() + short_by, 0x00);
        }
    }
    
    // save position before end_junk to calculate total mp3 stream size
    size_t mp3_end_pos = out_bytes.size();
    
    // write end junk (id3v1)
    const auto& end_junk = reader.get_end_junk();
    if (!end_junk.empty()) {
        append(end_junk.data(), end_junk.size());
    }

    // Audio after a break may or may not be what the tag describes. A damaged file
    // was one encode, and its tag counts every frame; a concatenation's first tag
    // counts only its own file, and ffmpeg checks the byte count against the file
    // to decide whether to trust the tag at all, so extending it changes how long
    // the result plays. The tag says which: its frame count, or failing that its
    // byte count, is held against the head alone and against the head with the audio
    // up to each of the breaks after it.
    size_t stream_end = mp3_end_pos;
    size_t stream_end_in = file.size() - end_junk.size();   // the same point in the input
    if (has_xing && !tail_runs.empty() && optimized_main_data[0].size() >= 16) {
        const uint8_t* tag = optimized_main_data[0].data();
        const uint32_t flags = read_be(tag + 4, 4);
        const auto end_of = [&](const std::vector<size_t>& run) {
            return run.back() + raw_header(end_junk.data() + run.back(), end_junk.size() - run.back()).size;
        };
        size_t described = 0;   // runs the tag speaks of
        if (flags & 3) {
            const size_t said = read_be(tag + 8, 4);
            const size_t head_in = file.size() - end_junk.size() - frame_start_of(all_frames[0]);
            const auto gap = [said](const size_t v) { return said > v ? said - v : v - said; };
            size_t frames = N - 1;
            size_t least = gap(flags & 1 ? frames : head_in);
            for (size_t r = 0; r < tail_runs.size(); ++r) {
                frames += tail_runs[r].size();
                const size_t off = gap(flags & 1 ? frames : head_in + end_of(tail_runs[r]));
                if (off >= least) continue;
                least = off;
                described = r + 1;
            }
        }
        for (size_t r = 0; r < described; ++r)
            for (const size_t at : tail_runs[r]) audio_frame_file_pos.push_back(mp3_end_pos + at);
        if (described > 0) {
            stream_end = mp3_end_pos + end_of(tail_runs[described - 1]);
            stream_end_in += end_of(tail_runs[described - 1]);
        }
    }
    // the same for files joined with nothing in between: the byte count tells where the first one ended
    if (has_xing && stream_end == mp3_end_pos && optimized_main_data[0].size() >= 16) {
        const uint8_t* tag = optimized_main_data[0].data();
        const size_t frames = read_be(tag + 8, 4), bytes = read_be(tag + 12, 4);
        if ((read_be(tag + 4, 4) & 3) == 3 && frames > 0 && frames < N - 1) {
            const size_t start = frame_start_of(all_frames[0]), end = frame_start_of(all_frames[frames + 1]);
            const auto gap = [bytes](const size_t v) { return bytes > v ? bytes - v : v - bytes; };
            if (gap(end - start) < gap(stream_end_in - start)) {
                stream_end = audio_frame_file_pos[frames];
                stream_end_in = end;
                audio_frame_file_pos.resize(frames);
            }
        }
    }
    
    // patch xing header fields (bytes count + TOC) if present
    const auto patch = [&out_bytes](const size_t at, const uint8_t* p, const size_t n) {
        if (at + n <= out_bytes.size()) std::memcpy(out_bytes.data() + at, p, n);
    };
    if (has_xing) {
        // optimized_main_data[0] always has "Xing"/"Info" at bytes 0-3, flags at 4-7
        // (regardless of whether the source was CRC or no-CRC)
        const auto& xing_out = optimized_main_data[0];
        if (xing_out.size() >= 8) {
            uint32_t flags = (static_cast<uint32_t>(xing_out[4]) << 24) |
                             (static_cast<uint32_t>(xing_out[5]) << 16) |
                             (static_cast<uint32_t>(xing_out[6]) << 8) |
                             static_cast<uint32_t>(xing_out[7]);

            int side_info_size = (version == MpegVersion::MPEG1) ?
                                 (channel_mode == ChannelMode::Mono ? 17 : 32) :
                                 (channel_mode == ChannelMode::Mono ? 9 : 17);
            // base = start of output main_data = after header(4) + crc + side_info
            size_t main_data_base = xing_header_file_pos + 4
                                    + static_cast<size_t>(crc_size_of(0))
                                    + static_cast<size_t>(side_info_size);
            // "Info" tells a player the stream is constant-bitrate and "Xing" that it
            // is not, and some take it at its word for duration and seeking. The
            // repack decides that afresh — a CBR input comes out variable unless
            // --cbr, a VBR one comes out constant with it — so the magic follows
            // the frames actually written, not the ones that arrived.
            bool constant = true;
            for (size_t i = 2; i < N; ++i) {
                if (chosen_bitrates[i].index != chosen_bitrates[1].index) { constant = false; break; }
            }
            if (main_data_base + 4 <= out_bytes.size() &&
                (std::memcmp(out_bytes.data() + main_data_base, "Xing", 4) == 0 ||
                 std::memcmp(out_bytes.data() + main_data_base, "Info", 4) == 0)) {
                patch(main_data_base, reinterpret_cast<const uint8_t*>(constant ? "Info" : "Xing"), 4);
            }

            // in output: 'Xing'(4) + flags(4) = offset 8
            size_t field_offset = 8;

            // A count that is wrong stays wrong by as much: ffmpeg holds it against the
            // size of the file to decide whether to trust the tag.
            size_t total_mp3_bytes = stream_end - xing_header_file_pos;
            if (const size_t said_at = 8 + (flags & 1 ? 4 : 0); (flags & 2) && xing_out.size() >= said_at + 4) {
                const long long said = read_be(xing_out.data() + said_at, 4);
                const long long moved = said + static_cast<long long>(total_mp3_bytes) -
                                        static_cast<long long>(stream_end_in - frame_start_of(all_frames[0]));
                if (said > 0 && moved > 0) total_mp3_bytes = static_cast<size_t>(moved);
            }

            if (flags & 1) field_offset += 4; // frames field: skip it
            if (flags & 2) {
                uint8_t buf[4];
                buf[0] = (total_mp3_bytes >> 24) & 0xFF;
                buf[1] = (total_mp3_bytes >> 16) & 0xFF;
                buf[2] = (total_mp3_bytes >> 8) & 0xFF;
                buf[3] = (total_mp3_bytes >> 0) & 0xFF;
                patch(main_data_base + field_offset, buf, 4);
                field_offset += 4;
            }

            if ((flags & 4) && !audio_frame_file_pos.empty()) {
                // recalculate 100-entry TOC; toc[0] is always 0 (LAME convention)
                size_t n_audio = audio_frame_file_pos.size();
                uint8_t toc[100];
                toc[0] = 0;
                for (int k = 1; k < 100; ++k) {
                    size_t fi = (static_cast<size_t>(k) * n_audio) / 100;
                    if (fi >= n_audio) fi = n_audio - 1;
                    size_t pos = audio_frame_file_pos[fi] - xing_header_file_pos;
                    int v = static_cast<int>(256.0 * static_cast<double>(pos) / static_cast<double>(total_mp3_bytes));
                    toc[k] = static_cast<uint8_t>(std::min(v, 255));
                }
                patch(main_data_base + field_offset, toc, 100);
            }

            // The LAME extension ends with a checksum of the audio and a checksum of
            // the tag itself. Both describe what we have just rewritten — the audio
            // bytes are new, and the tag checksum covers the header, the side info
            // and the byte count and seek table patched above — so copying them
            // through would leave the frame asserting two things that are no longer
            // true. Order matters: the tag checksum covers the audio one.
            size_t lame_off = 8;
            if (flags & 1) lame_off += 4;
            if (flags & 2) lame_off += 4;
            if (flags & 4) lame_off += 100;
            if (flags & 8) lame_off += 4;
            const size_t lame_pos = main_data_base + lame_off;
            if (lame_pos < mp3_end_pos &&
                lame_extension_at(out_bytes.data() + lame_pos, mp3_end_pos - lame_pos)) {
                // MusicLength: the bytes from the start of this frame to the end of the
                // last audio frame — every source checked holds exactly that, from lame
                // and ffmpeg alike — and the repack moves it as surely as the byte
                // count. It used to go through as it arrived, so a checker reading that
                // many bytes to verify the music checksum read the wrong range. A value
                // following that reading is replaced; any other is moved by what the
                // repack saved; zero, which means unset, is left alone.
                const uint32_t length_in = read_be(out_bytes.data() + lame_pos + 28, 4);
                if (length_in != 0) {
                    const long long measured_in = static_cast<long long>(stream_end_in - frame_start_of(all_frames[0]));
                    const long long measured_out = static_cast<long long>(stream_end - xing_header_file_pos);
                    const long long length_out = length_in == measured_in ? measured_out
                                                 : static_cast<long long>(length_in) + (measured_out - measured_in);
                    write_be(out_bytes.data() + lame_pos + 28, 4,
                             static_cast<uint32_t>(std::clamp(length_out, 0LL, 0xFFFFFFFFLL)));
                }
                if (!audio_frame_file_pos.empty() && audio_frame_file_pos[0] < stream_end) {
                    const size_t audio_start = audio_frame_file_pos[0];
                    const uint16_t music = crc16_lame(out_bytes.data() + audio_start,
                                                      stream_end - audio_start);
                    const uint8_t mb[2] = {static_cast<uint8_t>(music >> 8), static_cast<uint8_t>(music & 0xFF)};
                    patch(lame_pos + 32, mb, 2);
                }
                const size_t tag_crc_pos = lame_pos + 34;
                const uint16_t tag = crc16_lame(out_bytes.data() + xing_header_file_pos,
                                                tag_crc_pos - xing_header_file_pos);
                const uint8_t tb[2] = {static_cast<uint8_t>(tag >> 8), static_cast<uint8_t>(tag & 0xFF)};
                patch(tag_crc_pos, tb, 2);
            }
        }
    }

    if (has_vbri && vbri_file_pos + 62 <= out_bytes.size()) {
        uint8_t* v = out_bytes.data() + vbri_file_pos;
        // The byte count is moved by exactly what the repack saved, which keeps
        // whatever the encoder meant it to cover — with or without this frame.
        const size_t in_start = frame_start_of(all_frames[0]);
        const size_t in_end = file.size() - reader.get_end_junk().size();
        const long long delta = static_cast<long long>(mp3_end_pos - vbri_file_pos)
                              - static_cast<long long>(in_end - in_start);
        const long long bytes = std::max(0LL, static_cast<long long>(read_be(v + 46, 4)) + delta);
        write_be(v + 46, 4, static_cast<uint32_t>(std::min(bytes, 0xFFFFFFFFLL)));

        // The seek table: entries of frames_per_entry frames each, as a byte size
        // divided by a scale. Which frames the first entry starts at and how the
        // division rounds are not pinned down anywhere, so the table is rebuilt only
        // under the reading that reproduces the input's own table exactly; under any
        // other it is left as it came.
        const uint32_t entries = read_be(v + 54, 2), scale = read_be(v + 56, 2);
        const uint32_t width = read_be(v + 58, 2), per_entry = read_be(v + 60, 2);
        const size_t frame0_size = all_frames[0].header.bitrate.frame_size;
        if (entries > 0 && scale > 0 && width >= 1 && width <= 4 && per_entry > 0 &&
            62 + static_cast<size_t>(entries) * width <= frame0_size) {
            std::vector<size_t> in_sizes, out_sizes;
            for (size_t i = 0; i < N; ++i) in_sizes.push_back(all_frames[i].header.bitrate.frame_size);
            out_sizes.push_back(frame0_size);
            for (size_t k = 0; k < audio_frame_file_pos.size(); ++k) {
                const size_t end = k + 1 < audio_frame_file_pos.size() ? audio_frame_file_pos[k + 1] : mp3_end_pos;
                out_sizes.push_back(end - audio_frame_file_pos[k]);
            }
            const auto table_for = [&](const std::vector<size_t>& sizes, const size_t first, const bool round) {
                std::vector<uint32_t> t;
                for (uint32_t e = 0; e < entries; ++e) {
                    size_t sum = 0;
                    for (size_t f = first + e * per_entry; f < first + (e + 1) * per_entry && f < sizes.size(); ++f) sum += sizes[f];
                    t.push_back(static_cast<uint32_t>(round ? (sum + scale / 2) / scale : sum / scale));
                }
                return t;
            };
            std::vector<uint32_t> stored;
            for (uint32_t e = 0; e < entries; ++e) stored.push_back(read_be(v + 62 + e * width, static_cast<int>(width)));
            const auto rebuild = [&] {
                for (const size_t first : {size_t{1}, size_t{0}}) {
                    for (const bool round : {false, true}) {
                        if (table_for(in_sizes, first, round) != stored) continue;
                        const auto rebuilt = table_for(out_sizes, first, round);
                        for (uint32_t e = 0; e < entries; ++e) write_be(v + 62 + e * width, static_cast<int>(width), rebuilt[e]);
                        return;
                    }
                }
            };
            rebuild();
        }
    }

    if (this->add_xing && !has_tag_frame && xing_fits) {
        // Frames of one size after another are still what a player takes them for.
        const bool constant = tail_runs.empty() &&
            std::all_of(chosen_bitrates.begin(), chosen_bitrates.end(),
                        [&](const ChosenBitrate& b) { return b.index == chosen_bitrates[0].index; });
        if (!constant) {
            size_t end = mp3_end_pos;
            for (const auto& run : tail_runs)
                for (const size_t at : run) {
                    audio_frame_file_pos.push_back(mp3_end_pos + at);
                    end = mp3_end_pos + at + raw_header(end_junk.data() + at, end_junk.size() - at).size;
                }
            const size_t start = audio_frame_file_pos[0];
            const auto tag = make_xing_frame(version, samplerate, all_frames[0].side_info_size, out_bytes.data() + start,
                                             audio_frame_file_pos, end);
            out_bytes.insert(out_bytes.begin() + static_cast<ptrdiff_t>(start), tag.begin(), tag.end());
        }
    }

    write_file_atomically(output_file, out_bytes);
}

} // namespace mp3packer
