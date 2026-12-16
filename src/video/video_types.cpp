// video_types.cpp：Annex-B NAL 扫描、codec 探测、关键帧判定与 HEVC 参数集提取。
//
// 上游：分片重组后的完整访问单元（AU）或参数集字节；下游：VideoDecoder 建解码器、
// VideoStreamManager 判断流是否就绪。本文件只做纯字节分析，不持有跨调用状态。
// 线程约束：所有函数无共享可变状态，可在解码线程或单元测试线程直接调用。
// 本文件声明的 codec 枚举转换、探测、恢复点判断和参数集提取接口。
#include "video/video_types.hpp"
// 本文件未直接使用算法模板；保留原有 include，避免改动代码 token 与编译依赖顺序。
#include <algorithm>
// std::tolower 与 unsigned char 转换所需的字符分类工具。
#include <cctype>

// 视频类型与纯字节分析函数所在命名空间。
namespace RoboGo::video {
namespace {  // 匿名命名空间：仅本编译单元使用的 NAL 扫描辅助函数。

// 单个 NAL 的定位信息。header 指向 NAL 头首字节（起始码之后），header_offset
// 是它在原缓冲区中的下标。只借用入参 span 的内存，不拥有数据；回调期间必须保持有效。
struct NalView {
    // NAL 头首字节地址；位于输入 span 内，本结构不负责释放。
    const std::uint8_t *header = nullptr;
    // NAL 头相对输入缓冲区起点的字节偏移，供需要位置信息的回调使用。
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
void ForEachNal(std::span<const std::uint8_t> data, Fn &&fn) {  // 模板函数定义：顺序扫描起始码并回调每个 NAL 头。
    // 本轮开始搜索起始码的位置；找到 NAL 后移动到其头部，继续向后扫描。
    std::size_t pos = 0;
    // 已回调的 NAL 数量，用于把单帧扫描限制在 64 个以内。
    int scanned = 0;
    // 至少需要 3 字节才能容纳短起始码；达到 64 个 NAL 后停止。
    while (pos + 3 <= data.size() && scanned < 64) {
        // 初始化为 size 表示本轮尚未找到起始码；找到后写成 NAL 头偏移。
        std::size_t header_offset = data.size();
        // 从 pos 顺序搜索；i+3<=size 保证可读取 00 00 01。
        for (std::size_t i = pos; i + 3 <= data.size(); ++i) {
            // 先识别 3 字节起始码 00 00 01。
            if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1) {
                // NAL 头紧随 3 字节起始码。
                header_offset = i + 3;
                // 只取当前最近的起始码，处理该 NAL 后再找下一个。
                break;
            }
            // 在可读 4 字节时识别 00 00 00 01；该检查位于短码之后，
            // 四字节序列不会在 i 处匹配三字节模式（第三字节为 0 而非 1）。
            if (i + 4 <= data.size() && data[i] == 0 && data[i + 1] == 0 &&
                data[i + 2] == 0 && data[i + 3] == 1) {  // 同时要求第三、四字节为 00 01，才构成四字节起始码。
                // NAL 头紧随 4 字节起始码。
                header_offset = i + 4;
                break;  // 已定位四字节起始码，退出内层搜索。
            }
        }
        // 没找到完整起始码，或起始码后没有至少一个头字节时结束扫描。
        if (header_offset >= data.size()) {
            break;  // 没有可用的 NAL 头，结束整个扫描。
        }
        // 构造借用输入内存的 NAL 视图并调用访问者；scanned 是从 0 开始的序号。
        NalView nal{data.data() + header_offset, header_offset};
        fn(nal, scanned);  // 把当前 NAL 的借用视图和序号交给访问者。
        // 已处理 NAL 数 +1。
        ++scanned;
        // 从当前 NAL 头继续搜索下一起始码；不会在本次循环解析 NAL payload。
        pos = header_offset;
    }
}

// HEVC 的 NAL 类型藏在两字节 NAL 头的 byte0 高 6 位：32=VPS、33=SPS、34=PPS、
// 19/20=IDR、21=CRA。函数本身只读 byte0，byte1 的可读性由调用方保证
// （起始码扫描只保证 NAL 头至少有 1 字节）。
int HevcNalType(const std::uint8_t *header) {
    // 右移 1 去掉 forbidden_zero_bit 等最低位布局，再取 6 位 nal_unit_type。
    return (header[0] >> 1) & 0x3F;
}

// H264 的 NAL 类型在单字节头的低 5 位：1~5=切片、5=IDR、7=SPS、8=PPS、9=AUD。
int H264NalType(const std::uint8_t *header) {
    // 高 3 位是 nal_ref_idc/forbidden 位，低 5 位才是 nal_unit_type。
    return header[0] & 0x1F;
}

}  // namespace

/**
 * @brief CodecMode 转小写名称，用于日志、命令行回显与配置比较。
 * @return 静态字符串常量（无需释放）；Auto 返回 "auto"。
 */
const char *ToString(const CodecMode mode) {
    // 每个固定模式返回命令行/日志使用的规范小写名称。
    switch (mode) {
        // HEVC 模式。
        case CodecMode::Hevc: return "hevc";
        // H.264 模式。
        case CodecMode::H264: return "h264";
        // JPEG/MJPEG 模式统一显示为 jpeg。
        case CodecMode::Jpeg: return "jpeg";
        // Auto 与未知枚举值都落到函数末尾的 "auto"。
        case CodecMode::Auto: break;
    }
    // 静态字符串，调用方无需释放。
    return "auto";
}

/**
 * @brief VideoCodec 转小写名称。
 * @return 静态字符串常量；Unknown 返回 "unknown" 而不是空串，便于日志检索与拼接诊断文本。
 */
const char *ToString(const VideoCodec codec) {
    // 返回实际探测/选择格式的稳定名称。
    switch (codec) {
        // HEVC/H.265。
        case VideoCodec::Hevc: return "hevc";
        // H.264/AVC。
        case VideoCodec::H264: return "h264";
        // JPEG/MJPEG。
        case VideoCodec::Jpeg: return "jpeg";
        // Unknown 落到末尾的 "unknown"。
        case VideoCodec::Unknown: break;
    }
    // 未知或尚未探测时返回非空字符串，便于直接拼日志。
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
    // 规范化后的名称：去除分隔/空白并转小写。
    std::string normalized;
    // 预分配至多 text.size()，跳过字符只会缩短结果。
    normalized.reserve(text.size());
    // 逐字符处理 string_view，不要求输入以 '\0' 结尾。
    for (const char c : text) {
        // 忽略空格、制表符、点、横线和下划线，使 H.265/H_265/h265 等写法统一。
        if (c == ' ' || c == '\t' || c == '.' || c == '-' || c == '_') {
            continue;  // 跳过该分隔字符，继续处理原始名称的下一字符。
        }
        // 先转 unsigned char 再调用 tolower，避免负 char 的未定义行为；结果转回 char。
        normalized.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    // auto 及表示探测的别名都映射到 Auto。
    if (normalized == "auto" || normalized == "probe" || normalized == "detect") {
        out = CodecMode::Auto;  // 识别为自动探测模式并写出结果。
    // HEVC 的常见名称与数字别名。
    } else if (normalized == "hevc" || normalized == "h265" || normalized == "265") {
        out = CodecMode::Hevc;  // 识别为 HEVC/H.265 模式并写出结果。
    // H.264/AVC 的常见名称与数字别名。
    } else if (normalized == "h264" || normalized == "avc" || normalized == "264") {
        out = CodecMode::H264;  // 识别为 H.264/AVC 模式并写出结果。
    // JPEG、JPG 与 MJPEG 都使用同一个 Jpeg 模式。
    } else if (normalized == "jpeg" || normalized == "jpg" || normalized == "mjpeg") {
        out = CodecMode::Jpeg;  // 识别为 JPEG/MJPEG 模式并写出结果。
    } else {  // 所有已知别名均未匹配，进入失败分支。
        // 无法识别时不写 out，保留调用方的现有配置。
        return false;
    }
    // 成功映射并已更新 out。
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
    // 至少 4 字节且指针有效才进行探测；过短数据无法提供可靠格式证据。
    if (frame.size() < 4 || frame.data() == nullptr) {
        return VideoCodec::Unknown;  // 长度或指针不具备探测条件，返回未知。
    }
    // JPEG 的 SOI 魔数 FF D8 FF 不会与 Annex-B 起始码混淆，命中即可直接判定。
    if (frame.size() >= 3 && frame[0] == 0xFF && frame[1] == 0xD8 && frame[2] == 0xFF) {
        return VideoCodec::Jpeg;  // JPEG SOI 前缀明确，直接判定为 JPEG。
    }

    // 两种候选同时打分、最后只取严格领先者：平局视为证据不足，宁可不切换。
    int hevc_score = 0;
    int h264_score = 0;  // H264 候选证据分从零开始。
    // 遍历最多 64 个 Annex-B NAL；scanned 序号在这里不需要，故不命名。
    ForEachNal(frame, [&](const NalView &nal, int) {
        // 同一首字节分别按 HEVC 与 H264 的位布局解释，再用后续规则累加证据。
        const int hevc_type = HevcNalType(nal.header);
        const int h264_type = H264NalType(nal.header);  // 按 H264 位布局取得同一首字节的 NAL 类型。
        // HEVC VPS/SPS/PPS 的类型为 32/33/34，给 HEVC 增加高权重证据。
        if (hevc_type >= 32 && hevc_type <= 34) {
            hevc_score += 3;  // 命中 HEVC 参数集，增加高权重证据。
        }
        // H264 SPS/PPS/AUD 的常见完整头字节分别为 0x67/0x68/0x09，增加高权重证据。
        if (nal.header[0] == 0x67 || nal.header[0] == 0x68 || nal.header[0] == 0x09) {
            h264_score += 3;  // 命中 H264 SPS/PPS/AUD 头，增加高权重证据。
        }
        // HEVC 两字节 NAL 头：检查图像 slice 类型范围、第二字节 temporal_id_plus1=1，
        // 以及首字节 forbidden 和 layer_id 最高位等特征；命中则增加 HEVC 分。
        // 注意：这里直接读取 header[1]，而 ForEachNal 只保证起始码后存在 1 字节；
        // 完整 AU 通常有两字节头，但末尾孤立单字节 NAL 会使该下标越过 span 有效长度。
        if (hevc_type >= 0 && hevc_type <= 31 && nal.header[1] == 0x01 &&
            (nal.header[0] & 0x81) == 0) {  // 继续校验 HEVC 首字节的 forbidden/layer_id 特征位。
            ++hevc_score;  // 符合 HEVC slice 头特征，增加一分。
        // 未命中上述 HEVC 特征时，若低 5 位是 H264 的 1~5 切片类型，则增加 H264 分。
        } else if (h264_type >= 1 && h264_type <= 5) {
            ++h264_score;  // 符合 H264 slice 类型范围，增加一分。
        }
    });  // 结束对当前 AU 的 NAL 遍历与打分。
    // 只有 HEVC 严格领先才判定 HEVC。
    if (hevc_score > h264_score) {
        return VideoCodec::Hevc;  // HEVC 得分严格领先，返回 HEVC。
    }
    // 只有 H264 严格领先才判定 H264。
    if (h264_score > hevc_score) {
        return VideoCodec::H264;  // H264 得分严格领先，返回 H264。
    }
    // 包括 0:0 和平局在内都返回 Unknown，由调用方维持现状或等待下一 AU。
    return VideoCodec::Unknown;
}

/**
 * @brief 判断该 AU 能否作为解码恢复点（IDR/CRA、参数集或完整 JPEG）。
 * @param frame 完整访问单元；codec 为当前已确定的 codec。
 * @return true 表示可从此帧重建参考链；codec 为 Unknown 时一律返回 false。
 * @note 策略偏保守：多等一帧的代价远小于把 P 帧当恢复点导致的花屏与参考链错乱。
 */
bool IsRandomAccessPoint(const std::span<const std::uint8_t> frame, const VideoCodec codec) {
    // JPEG 的每一帧都可独立解码；这里仍要求输入通过 JPEG SOI 魔数检测。
    if (codec == VideoCodec::Jpeg) {
        return DetectCodec(frame) == VideoCodec::Jpeg;  // 只有确认 JPEG SOI 才把完整帧视为恢复点。
    }
    // Unknown 无法选择 NAL 头解析规则，保守地不允许作为恢复点。
    if (codec == VideoCodec::Unknown) {
        return false;  // 未知 codec 不做 NAL 解释，保守返回不可恢复。
    }
    // 只要发现一个符合当前 codec 的恢复相关 NAL 就置 true；遍历不会因 found 提前退出。
    bool found = false;
    ForEachNal(frame, [&](const NalView &nal, int) {  // 遍历 AU 中的 NAL，寻找恢复相关类型。
        // HEVC 使用两字节头中的 6 位类型。
        if (codec == VideoCodec::Hevc) {
            // 读取当前 HEVC NAL 类型。
            const int type = HevcNalType(nal.header);
            // 16~21 覆盖 BLA/IDR/CRA 等 IRAP 范围；32/33/34 为 VPS/SPS/PPS。
            // 参数集本身不一定含图像，但现有策略允许它们解除等待并交给 parser。
            if ((type >= 16 && type <= 21) || type == 32 || type == 33 || type == 34) {
                found = true;  // 当前 HEVC NAL 属于 IRAP 或参数集，标记可恢复。
            }
        // 当前调用方只可能传入 H264（Jpeg/Unknown 已提前返回）。
        } else {
            // 保留完整首字节，用于识别实现认可的特定组合。
            const std::uint8_t byte = nal.header[0];
            // H264 NAL 类型取低 5 位。
            const int type = H264NalType(nal.header);
            // IDR(type=5)、SPS(type=7)，以及完整字节为 0x25/0x45 的 NAL 被视为恢复起点。
            // 0x25/0x45 的低 5 位同样是 5，因此也属于 IDR 头的不同 nal_ref_idc 组合。
            // AUD 并不会由此条件命中；旧注释中的“AUD 可作为起点”与当前实际判断不一致。
            if (type == 5 || type == 7 || byte == 0x25 || byte == 0x45) {
                found = true;  // 当前 H264 NAL 属于 IDR/SPS，标记可恢复。
            }
        }
    });  // 结束恢复点扫描回调。
    // 返回扫描结果；没有恢复相关 NAL 时继续等待。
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
                               bool *found_vps,  // 可选的 VPS 输出指针，允许为空。
                               bool *found_sps,  // 可选的 SPS 输出指针，允许为空。
                               bool *found_pps) {  // 可选的 PPS 输出指针，允许为空。
    // 先在局部累计，避免可选出参为空时仍需判空，也保证只在扫描结束后写出。
    bool vps = false;
    bool sps = false;  // 先在局部累计 SPS 是否出现。
    bool pps = false;  // 先在局部累计 PPS 是否出现。
    // 顺序扫描 Annex-B NAL，最多处理前 64 个。
    ForEachNal(data, [&](const NalView &nal, int) {
        // 按 HEVC NAL 类型分别标记；其他类型不影响结果。
        switch (HevcNalType(nal.header)) {
            // 32=Video Parameter Set。
            case 32: vps = true; break;
            // 33=Sequence Parameter Set。
            case 33: sps = true; break;
            // 34=Picture Parameter Set。
            case 34: pps = true; break;
            // 图像 slice、AUD 或其他 NAL 不改变参数集标志。
            default: break;
        }
    });  // 结束参数集类型扫描。
    // 三个出参均可选，仅在调用方提供地址时写回。
    if (found_vps != nullptr) *found_vps = vps;
    if (found_sps != nullptr) *found_sps = sps;  // 调用方需要 SPS 结果时才写回。
    if (found_pps != nullptr) *found_pps = pps;  // 调用方需要 PPS 结果时才写回。
    // 至少找到 VPS/SPS/PPS 中的一种即返回 true，不要求三者齐全。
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
    // 拥有所有权的输出 vector，只追加参数集 NAL；不修改输入 frame。
    std::vector<std::uint8_t> result;
    // 输入长度缓存为 size_t，供边界检查和 end 迭代器计算。
    const std::size_t size = frame.size();
    // 当前 NAL 起始码的搜索位置。
    std::size_t pos = 0;
    // 至少能容纳 3 字节起始码才继续。
    while (pos + 3 <= size) {
        // start=起始码首字节下标，header=NAL 头下标；size 表示尚未找到。
        std::size_t start = size;
        std::size_t header = size;  // 尚未定位 NAL 头，先用缓冲区末尾作为哨兵。
        // 第一段扫描：找到当前 NAL 的起始码和头位置。
        for (std::size_t i = pos; i + 3 <= size; ++i) {
            // 识别 3 字节起始码。
            if (frame[i] == 0 && frame[i + 1] == 0 && frame[i + 2] == 1) {
                // 保存起始码起点，提取时需要包含它。
                start = i;
                // NAL 头从起始码后开始。
                header = i + 3;
                break;  // 已找到三字节起始码，停止当前 NAL 搜索。
            }
            // 识别 4 字节起始码；边界检查确保可以读取第 4 字节。
            if (i + 4 <= size && frame[i] == 0 && frame[i + 1] == 0 &&  // 边界允许时检查四字节起始码的前两字节。
                frame[i + 2] == 0 && frame[i + 3] == 1) {  // 确认第三、四字节为 00 01。
                start = i;  // 记录四字节起始码的起点，提取时包含它。
                header = i + 4;  // NAL 头位于四字节起始码之后。
                break;  // 已定位四字节起始码，退出搜索。
            }
        }
        // 没有找到起始码，或起始码后没有 NAL 头字节：结束提取。
        if (header >= size) break;

        // 找不到下一个起始码时 next 保持 size，表示当前 NAL 一直延伸到缓冲区末尾。
        std::size_t next = size;
        // 第二段从当前 NAL 头之后搜索下一个起始码，作为当前 NAL 的结束位置。
        for (std::size_t i = header; i + 3 <= size; ++i) {
            // 同时识别 3 字节起始码，或在边界允许时识别 4 字节起始码。
            if ((frame[i] == 0 && frame[i + 1] == 0 && frame[i + 2] == 1) ||
                (i + 4 <= size && frame[i] == 0 && frame[i + 1] == 0 &&  // 四字节起始码还需满足剩余边界与前两字节条件。
                 frame[i + 2] == 0 && frame[i + 3] == 1)) {  // 确认第三、四字节为 00 01。
                // next 指向下一起始码第一个 0，因此不把下一起始码并入当前 NAL。
                next = i;
                break;  // 下一起始码位置已确定，结束终点搜索。
            }
        }
        // 读取当前 NAL 的 HEVC 类型；此处只访问已确认存在的 header 首字节。
        const int type = HevcNalType(frame.data() + header);
        // 只提取 VPS/SPS/PPS（32/33/34），其他 NAL 跳过。
        if (type >= 32 && type <= 34) {
            // 把 [start,next) 的起始码和完整 NAL payload 追加到输出。
            // ptrdiff_t 显式转换满足 vector 迭代器差值类型要求。
            result.insert(result.end(), frame.begin() + static_cast<std::ptrdiff_t>(start),
                          frame.begin() + static_cast<std::ptrdiff_t>(next));  // 追加到下一起始码之前或输入末尾。
        }
        // 下一轮从下一个起始码的 00 00 处重新识别；若 next==size，循环条件随后结束。
        pos = next;
    }
    // 返回所有命中参数集的拼接副本；没有命中时为空。
    return result;
}

}  // namespace RoboGo::video
