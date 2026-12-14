#include "video/video_types.hpp"
#include <algorithm>
#include <cctype>

namespace RoboGo::video {
namespace {

struct NalView {
    const std::uint8_t *header = nullptr;
    std::size_t header_offset = 0;
};

// 调用方仅在找到起始码时回调；最多扫描 64 个 NAL，避免异常大包长期占用解码线程。
template <typename Fn>
void ForEachNal(std::span<const std::uint8_t> data, Fn &&fn) {
    std::size_t pos = 0;
    int scanned = 0;
    while (pos + 3 <= data.size() && scanned < 64) {
        std::size_t header_offset = data.size();
        for (std::size_t i = pos; i + 3 <= data.size(); ++i) {
            if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) {
                header_offset = i + 3;
                break;
            }
            if (i + 4 <= data.size() && data[i] == 0 && data[i + 1] == 0 &&
                data[i + 2] == 0 && data[i + 3] == 1) {
                header_offset = i + 4;
                break;
            }
        }
        if (header_offset >= data.size()) {
            break;
        }
        NalView nal{data.data() + header_offset, header_offset};
        fn(nal, scanned);
        ++scanned;
        pos = header_offset;
    }
}

int HevcNalType(const std::uint8_t *header) {
    return (header[0] >> 1) & 0x3F;
}

int H264NalType(const std::uint8_t *header) {
    return header[0] & 0x1F;
}

}  // namespace

const char *ToString(const CodecMode mode) {
    switch (mode) {
        case CodecMode::Hevc: return "hevc";
        case CodecMode::H264: return "h264";
        case CodecMode::Jpeg: return "jpeg";
        case CodecMode::Auto: break;
    }
    return "auto";
}

const char *ToString(const VideoCodec codec) {
    switch (codec) {
        case VideoCodec::Hevc: return "hevc";
        case VideoCodec::H264: return "h264";
        case VideoCodec::Jpeg: return "jpeg";
        case VideoCodec::Unknown: break;
    }
    return "unknown";
}

bool ParseCodecMode(const std::string_view text, CodecMode &out) {
    std::string normalized;
    normalized.reserve(text.size());
    for (const char c : text) {
        if (c == ' ' || c == '\t' || c == '.' || c == '-' || c == '_') {
            continue;
        }
        normalized.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    if (normalized == "auto" || normalized == "probe" || normalized == "detect") {
        out = CodecMode::Auto;
    } else if (normalized == "hevc" || normalized == "h265" || normalized == "265") {
        out = CodecMode::Hevc;
    } else if (normalized == "h264" || normalized == "avc" || normalized == "264") {
        out = CodecMode::H264;
    } else if (normalized == "jpeg" || normalized == "jpg" || normalized == "mjpeg") {
        out = CodecMode::Jpeg;
    } else {
        return false;
    }
    return true;
}

VideoCodec DetectCodec(const std::span<const std::uint8_t> frame) {
    if (frame.size() < 4 || frame.data() == nullptr) {
        return VideoCodec::Unknown;
    }
    if (frame.size() >= 3 && frame[0] == 0xFF && frame[1] == 0xD8 && frame[2] == 0xFF) {
        return VideoCodec::Jpeg;
    }

    int hevc_score = 0;
    int h264_score = 0;
    ForEachNal(frame, [&](const NalView &nal, int) {
        const int hevc_type = HevcNalType(nal.header);
        const int h264_type = H264NalType(nal.header);
        // 参数集/AUD 的字节形态基本无歧义，给高权重，避免只凭图像片头部反复切换。
        if (hevc_type >= 32 && hevc_type <= 34) {
            hevc_score += 3;
        }
        if (nal.header[0] == 0x67 || nal.header[0] == 0x68 || nal.header[0] == 0x09) {
            h264_score += 3;
        }
        // HEVC 两字节 NAL 头：forbidden=0、layer_id 低位通常为 0、temporal_id_plus1=1。
        if (hevc_type >= 0 && hevc_type <= 31 && nal.header[1] == 0x01 &&
            (nal.header[0] & 0x81) == 0) {
            ++hevc_score;
        } else if (h264_type >= 1 && h264_type <= 5) {
            ++h264_score;
        }
    });
    if (hevc_score > h264_score) {
        return VideoCodec::Hevc;
    }
    if (h264_score > hevc_score) {
        return VideoCodec::H264;
    }
    return VideoCodec::Unknown;
}

bool IsRandomAccessPoint(const std::span<const std::uint8_t> frame, const VideoCodec codec) {
    if (codec == VideoCodec::Jpeg) {
        return DetectCodec(frame) == VideoCodec::Jpeg;
    }
    if (codec == VideoCodec::Unknown) {
        return false;
    }
    bool found = false;
    ForEachNal(frame, [&](const NalView &nal, int) {
        if (codec == VideoCodec::Hevc) {
            const int type = HevcNalType(nal.header);
            if ((type >= 16 && type <= 21) || type == 32 || type == 33 || type == 34) {
                found = true;
            }
        } else {
            const std::uint8_t byte = nal.header[0];
            const int type = H264NalType(nal.header);
            // IDR、SPS、AUD 均可作为恢复起点；AUD 单独出现时不保证可解码，但可交给 parser。
            if (type == 5 || type == 7 || byte == 0x25 || byte == 0x45) {
                found = true;
            }
        }
    });
    return found;
}

bool ContainsHevcParameterSets(const std::span<const std::uint8_t> data,
                               bool *found_vps,
                               bool *found_sps,
                               bool *found_pps) {
    bool vps = false;
    bool sps = false;
    bool pps = false;
    ForEachNal(data, [&](const NalView &nal, int) {
        switch (HevcNalType(nal.header)) {
            case 32: vps = true; break;
            case 33: sps = true; break;
            case 34: pps = true; break;
            default: break;
        }
    });
    if (found_vps != nullptr) *found_vps = vps;
    if (found_sps != nullptr) *found_sps = sps;
    if (found_pps != nullptr) *found_pps = pps;
    return vps || sps || pps;
}

std::vector<std::uint8_t> ExtractHevcParameterSets(const std::span<const std::uint8_t> frame) {
    std::vector<std::uint8_t> result;
    const std::size_t size = frame.size();
    std::size_t pos = 0;
    while (pos + 3 <= size) {
        std::size_t start = size;
        std::size_t header = size;
        for (std::size_t i = pos; i + 3 <= size; ++i) {
            if (frame[i] == 0 && frame[i + 1] == 0 && frame[i + 2] == 1) {
                start = i;
                header = i + 3;
                break;
            }
            if (i + 4 <= size && frame[i] == 0 && frame[i + 1] == 0 &&
                frame[i + 2] == 0 && frame[i + 3] == 1) {
                start = i;
                header = i + 4;
                break;
            }
        }
        if (header >= size) break;

        std::size_t next = size;
        for (std::size_t i = header; i + 3 <= size; ++i) {
            if ((frame[i] == 0 && frame[i + 1] == 0 && frame[i + 2] == 1) ||
                (i + 4 <= size && frame[i] == 0 && frame[i + 1] == 0 &&
                 frame[i + 2] == 0 && frame[i + 3] == 1)) {
                next = i;
                break;
            }
        }
        const int type = HevcNalType(frame.data() + header);
        if (type >= 32 && type <= 34) {
            result.insert(result.end(), frame.begin() + static_cast<std::ptrdiff_t>(start),
                          frame.begin() + static_cast<std::ptrdiff_t>(next));
        }
        // 下一轮从下一个起始码的 00 00 处重新识别。
        pos = next;
    }
    return result;
}

}  // namespace RoboGo::video
