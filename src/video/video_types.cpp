// video_types.cpp：Annex-B NAL 扫描、codec 探测、关键帧判定与 HEVC 参数集提取。
//
// 上游：分片重组后的完整访问单元（AU）或参数集字节；下游：VideoDecoder 建解码器、
// VideoStreamManager 判断流是否就绪。本文件只做纯字节分析，不持有跨调用状态。
// 线程约束：所有函数无共享可变状态，可在解码线程或单元测试线程直接调用。
#include "video/video_types.hpp"
#include <algorithm>
#include <cctype>

namespace RoboGo::video {
namespace {

// 单个 NAL 的定位信息。header 指向 NAL 头首字节（起始码之后），header_offset
// 是它在原缓冲区中的下标。只借用入参 span 的内存，不拥有数据；回调期间必须保持有效。
struct NalView {
    const std::uint8_t *header = nullptr;
    std::size_t header_offset = 0;
};

/**
 * @brief 扫描 Annex-B 起始码（00 00 01 或 00 00 00 01），对每个 NAL 头回调 fn。
 * @param data 待扫描码流；为空或过短时回调一次都不会触发。
 * @param fn 回调签名 (const NalView &, int 已扫描序号)，仅在找到起始码时调用。
 * @return 无。回调没有返回值，无法在遍历中途提前退出。
 * @note 调用方仅在找到起始码时回调；最多扫描 64 个 NAL，避免异常大包长期占用解码线程。
 *       该函数位于逐帧热路径，因此只做一次顺序扫描，不做长度字段解析或内存分配。
 */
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

// HEVC 的 NAL 类型藏在两字节 NAL 头的 byte0 高 6 位：32=VPS、33=SPS、34=PPS、
// 19/20=IDR、21=CRA。函数本身只读 byte0，byte1 的可读性由调用方保证
// （起始码扫描只保证 NAL 头至少有 1 字节）。
int HevcNalType(const std::uint8_t *header) {
    return (header[0] >> 1) & 0x3F;
}

// H264 的 NAL 类型在单字节头的低 5 位：1~5=切片、5=IDR、7=SPS、8=PPS、9=AUD。
int H264NalType(const std::uint8_t *header) {
    return header[0] & 0x1F;
}

}  // namespace

/**
 * @brief CodecMode 转小写名称，用于日志、命令行回显与配置比较。
 * @return 静态字符串常量（无需释放）；Auto 返回 "auto"。
 */
const char *ToString(const CodecMode mode) {
    switch (mode) {
        case CodecMode::Hevc: return "hevc";
        case CodecMode::H264: return "h264";
        case CodecMode::Jpeg: return "jpeg";
        case CodecMode::Auto: break;
    }
    return "auto";
}

/**
 * @brief VideoCodec 转小写名称。
 * @return 静态字符串常量；Unknown 返回 "unknown" 而不是空串，便于日志检索与拼接诊断文本。
 */
const char *ToString(const VideoCodec codec) {
    switch (codec) {
        case VideoCodec::Hevc: return "hevc";
        case VideoCodec::H264: return "h264";
        case VideoCodec::Jpeg: return "jpeg";
        case VideoCodec::Unknown: break;
    }
    return "unknown";
}

/**
 * @brief 解析用户配置的 codec 名称，支持常见别名与分隔符写法。
 * @param text 原始文本，例如 "HEVC"、"h.265"、"mjpeg"。
 * @param out 成功时写入解析结果；失败时不修改，调用方应保留默认值或报配置错误。
 * @return true 表示识别成功；false 表示无法识别的名称。
 * @note 先剥离空格/制表/点/横线/下划线再小写比较，因此 "H.265"、"hevc"、"H_265" 等价。
 */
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

/**
 * @brief 通过 Annex-B NAL 特征与 JPEG 魔数推断 codec。
 * @param frame 一个完整访问单元（AU）或完整 JPEG 帧。
 * @return 证据足够时的 codec；证据不足（含 HEVC/H264 得分打平）时返回 Unknown。
 * @note 只读、无状态，可在任意线程调用；返回 Unknown 的语义是"不要切换"，
 *       由调用方（VideoStreamManager）维持当前解码器，避免误判导致反复重建。
 */
VideoCodec DetectCodec(const std::span<const std::uint8_t> frame) {
    if (frame.size() < 4 || frame.data() == nullptr) {
        return VideoCodec::Unknown;
    }
    // JPEG 的 SOI 魔数 FF D8 FF 不会与 Annex-B 起始码混淆，命中即可直接判定。
    if (frame.size() >= 3 && frame[0] == 0xFF && frame[1] == 0xD8 && frame[2] == 0xFF) {
        return VideoCodec::Jpeg;
    }

    // 两种候选同时打分、最后只取严格领先者：平局视为证据不足，宁可不切换。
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

/**
 * @brief 判断该 AU 能否作为解码恢复点（IDR/CRA、参数集或完整 JPEG）。
 * @param frame 完整访问单元；codec 为当前已确定的 codec。
 * @return true 表示可从此帧重建参考链；codec 为 Unknown 时一律返回 false。
 * @note 策略偏保守：多等一帧的代价远小于把 P 帧当恢复点导致的花屏与参考链错乱。
 */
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

/**
 * @brief 统计 Annex-B 码流中出现的 HEVC VPS/SPS/PPS。
 * @param data 任意长度码流片段（通常是 extradata、参数集文件或单个 AU）。
 * @param found_vps/found_sps/found_pps 可选输出，允许为 nullptr。
 * @return 只要出现任一参数集 NAL 即返回 true；三者都没有则返回 false。
 * @note 扫描上限受 ForEachNal 的 64 个 NAL 限制，用于过滤异常的巨型"包"。
 */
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

/**
 * @brief 抽取 AU 中的 VPS/SPS/PPS 原始字节（含起始码），用作解码器重建时的 extradata。
 * @param frame 完整访问单元。
 * @return 参数集 NAL 的拼接结果；不含参数集时返回空 vector。
 * @note 与 ForEachNal 不同，这里必须保留起始码与完整 NAL 负载，因此单独做两段式扫描：
 *       先定位当前 NAL 起点，再定位下一个起始码作为终点，命中 32~34 才追加。
 */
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

        // 找不到下一个起始码时 next 保持 size，表示当前 NAL 一直延伸到缓冲区末尾。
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
