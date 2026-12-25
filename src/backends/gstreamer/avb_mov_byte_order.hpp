#pragma once

#include <cstdint>
#include <fstream>
#include <utility>
#include <vector>

// Which tracks of a QuickTime file hold little-endian float PCM ('fl32',
// 'fl64' with an 'enda' box that says so), by their track ID.
//
// Read from the file because GStreamer's qtdemux (seen in 1.24) heeds 'enda'
// for integers but not for floats, and calls those big-endian whatever it says:
// played as such they are noise at full scale.
//
// Anything malformed or of another container is simply not found.
class AvbMovByteOrder {
public:
    static std::vector<uint32_t> little_endian_float_tracks(const char *path) {
        AvbMovByteOrder reader(path);
        reader.each_box(0, reader.m_size, [&](uint32_t type, Range moov) {
            if (type != fourcc("moov")) return;
            reader.each_box(moov.begin, moov.end, [&](uint32_t inner, Range trak) {
                if (inner == fourcc("trak")) reader.read_track(trak);
            });
        });
        return std::move(reader.m_tracks);
    }

private:
    struct Range {
        uint64_t begin = 0, end = 0;
    };

    explicit AvbMovByteOrder(const char *path)
        : m_file(path, std::ios::binary | std::ios::ate) {
        const std::streamoff size = m_file ? std::streamoff(m_file.tellg()) : 0;
        m_size = size > 0 ? (uint64_t)size : 0;
    }

    static constexpr uint32_t fourcc(const char (&s)[5]) {
        return (uint32_t)(uint8_t)s[0] << 24 | (uint32_t)(uint8_t)s[1] << 16 |
               (uint32_t)(uint8_t)s[2] << 8 | (uint32_t)(uint8_t)s[3];
    }

    // A big-endian number of `bytes`; 0 past the end.
    uint64_t number(uint64_t at, int bytes) {
        if (at > m_size || m_size - at < (uint64_t)bytes) return 0;
        uint8_t raw[8] = {};
        m_file.clear();
        m_file.seekg((std::streamoff)at);
        if (!m_file.read((char *)raw, bytes)) return 0;
        uint64_t value = 0;
        for (int i = 0; i < bytes; ++i) value = value << 8 | raw[i];
        return value;
    }

    // `found(type, contents)` for each box of a range.
    template <typename Found>
    void each_box(uint64_t at, uint64_t end, const Found &found) {
        // A file of nothing but tiny boxes is no movie.
        for (int count = 0; count < 4096 && at < end && end - at >= 8; ++count) {
            uint64_t size = number(at, 4);
            const uint32_t type = (uint32_t)number(at + 4, 4);
            uint64_t header = 8;
            if (size == 1) {
                size = number(at + 8, 8);
                header = 16;
            } else if (size == 0) {
                size = end - at;
            }
            if (size < header || size > end - at) return;
            found(type, Range{at + header, at + size});
            at += size;
        }
    }

    Range child(Range of, uint32_t wanted) {
        Range result;
        each_box(of.begin, of.end, [&](uint32_t type, Range box) {
            if (type == wanted && result.end == 0) result = box;
        });
        return result;
    }

    void read_track(Range trak) {
        Range at = trak;
        for (uint32_t type : {fourcc("mdia"), fourcc("minf"), fourcc("stbl"),
                              fourcc("stsd")})
            at = child(at, type);
        // Version, flags and the count of entries come before the entries.
        if (at.end < at.begin + 8) return;
        bool little = false;
        each_box(at.begin + 8, at.end, [&](uint32_t type, Range entry) {
            if (type == fourcc("fl32") || type == fourcc("fl64"))
                little = little || is_little_endian(entry);
        });
        if (!little) return;
        const Range header = child(trak, fourcc("tkhd"));
        // The times before the ID are 64 bits each in version 1.
        const bool wide = number(header.begin, 1) == 1;
        m_tracks.push_back((uint32_t)number(header.begin + (wide ? 20 : 12), 4));
    }

    bool is_little_endian(Range entry) {
        // A sound description, longer in its later versions, and then boxes.
        const uint64_t version = number(entry.begin + 8, 2);
        const uint64_t fixed = version == 0 ? 28 : version == 1 ? 44 : 64;
        if (entry.end < entry.begin + fixed) return false;
        const Range enda = child(
            child({entry.begin + fixed, entry.end}, fourcc("wave")), fourcc("enda"));
        return enda.end >= enda.begin + 2 && number(enda.begin, 2) != 0;
    }

    std::ifstream m_file;
    uint64_t m_size = 0;
    std::vector<uint32_t> m_tracks;
};
