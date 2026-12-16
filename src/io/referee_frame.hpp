// 头文件包含守卫：防止重复包含
#pragma once

// 预编译头(PCH)：集中包含常用标准库与第三方库
#include <pch.hpp>
// [pch-split] 本模块显式依赖（原由全局 pch.hpp 隐式提供）
#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <span>
#include <vector>
// [/pch-split]

// ============================================================================
// 文件：src/io/referee_frame.hpp
// 层级：网络/IO 层 - 协议编解码（纯逻辑，无任何 IO 依赖）
// 职责：实现裁判系统串口帧的 CRC8/CRC16 校验与增量式帧解析。
// 上游：SerialController 从串口读入的原始字节流；下游：命令分发/裁判系统数据解码。
// 线程模型：CRC 与封帧函数为无状态纯函数；FrameParser 只允许单一 IO/消费线程使用。
// 不变量：解析缓冲有界；失败重同步一次只丢一个字节；完整帧必须通过长度、CRC8、CRC16。
//       帧格式（2027 通信协议 1.1 节）：
//         SOF(1B, 0xA5) | data_length(2B, 小端) | seq(1B) | CRC8(1B)
//         | cmd_id(2B, 小端) | data(nB) | CRC16(2B, 小端)
//       · CRC8 覆盖 data_length + seq 三个字节，初值 0xFF，多项式 x^8+x^5+x^4+1；
//       · CRC16 覆盖从 data_length 起、到 data 末尾，初值 0xFFFF，多项式 0x1021。
// 设计要点：
//       1) 全部为 inline/constexpr，可在单元测试里直接调用，不需要链接额外目标文件；
//       2) 解析器是「缓冲区 + 重同步」模型：任何一帧校验失败只丢 1 个字节再重新找 SOF，
//          这样即使中途插拔、串口噪声、半帧粘包，也能自己恢复，不会永久错位；
//       3) 缓冲区有上限，避免对端一直发垃圾时内存无限增长。
// 依赖：无（仅标准库）。
// 注意：CRC 常量与算法出自官方协议附录一，改动前请先核对最新版协议。
// ============================================================================

// 裁判系统串口协议命名空间
namespace RoboGo::io::referee {

// 帧起始字节（固定值）
inline constexpr std::uint8_t kSof = 0xA5;
// SOF + data_length(2) + seq + CRC8
inline constexpr std::size_t kHeaderSize = 5;
// cmd_id 长度
inline constexpr std::size_t kCmdIdSize = 2;
// 帧尾 CRC16 长度
inline constexpr std::size_t kTailSize = 2;
// 单帧 data 上限（对齐 0x0310 的 300 字节）
inline constexpr std::size_t kMaxDataSize = 300;
// 帧固定开销 9 字节
inline constexpr std::size_t kOverhead = kHeaderSize + kCmdIdSize + kTailSize;

/**
 * @brief 生成 CRC8 查表（多项式 0x31，即 x^8+x^5+x^4+1）。
 * @note 思路：对 0..255 每个字节做 8 次移位，最高位为 1 时异或多项式，结果与官方 CRC8_TAB 完全一致。
 * @return 256 项查表；constexpr 在编译期算完，运行期零初始化开销。
 */
inline constexpr std::array<std::uint8_t, 256> MakeCrc8Table() {
    // 零初始化后逐项填充
    std::array<std::uint8_t, 256> table{};
    // 遍历全部 256 个输入字节
    for (std::size_t i = 0; i < table.size(); ++i) {
        // 当前项从 i 开始
        std::uint8_t crc = static_cast<std::uint8_t>(i);
        // 逐位处理 8 次
        for (int bit = 0; bit < 8; ++bit) {
            // 最高位为 1：左移后异或多项式
            if ((crc & 0x80u) != 0) {
                // 最高位为 1：移位后异或 CRC8 多项式。
                crc = static_cast<std::uint8_t>((crc << 1) ^ 0x31u);
            // 最高位为 0：只左移
            } else {
                // 最高位为 0：仅移位，不异或多项式。
                crc = static_cast<std::uint8_t>(crc << 1);
            }
        }
        // 记录该项
        table[i] = crc;
    }
    // 返回编译期生成的查表
    return table;
}

// 全局唯一 CRC8 查表（编译期常量）
inline constexpr auto kCrc8Table = MakeCrc8Table();

/**
 * @brief 生成 CRC16 查表（多项式 0x1021，即 CRC-16/CCITT-FALSE）。
 * @return 256 项查表；与官方 CRC16_TAB 的生成方式一致。
 */
inline constexpr std::array<std::uint16_t, 256> MakeCrc16Table() {
    // 零初始化
    std::array<std::uint16_t, 256> table{};
    // 遍历 256 个高字节
    for (std::size_t i = 0; i < table.size(); ++i) {
        // 当前项从 i 左移 8 位开始
        std::uint16_t crc = static_cast<std::uint16_t>(i << 8);
        // 逐位处理
        for (int bit = 0; bit < 8; ++bit) {
            // 最高位为 1：左移后异或多项式
            if ((crc & 0x8000u) != 0) {
                // 最高位为 1：移位后异或 CRC16-CCITT 多项式。
                crc = static_cast<std::uint16_t>((crc << 1) ^ 0x1021u);
            // 最高位为 0：只左移
            } else {
                // 最高位为 0：只进行 16 位左移并截断。
                crc = static_cast<std::uint16_t>(crc << 1);
            }
        }
        // 记录该项
        table[i] = crc;
    }
    // 返回编译期生成的查表
    return table;
}

// 全局唯一 CRC16 查表（编译期常量）
inline constexpr auto kCrc16Table = MakeCrc16Table();

/**
 * @brief 计算 CRC8（协议帧头校验）。
 * @param data 待校验数据首地址；len 字节数；init 初值（协议要求 0xFF）。
 * @return 8 位校验值。
 */
inline std::uint8_t Crc8(const std::uint8_t *data, const std::size_t len,
                         // 参数续行：初始值默认 0xFF。
                         const std::uint8_t init = 0xFF) {
    // 从初值开始
    std::uint8_t crc = init;
    // 逐字节滚动
    for (std::size_t i = 0; i < len; ++i) {
        // 查表：当前余数异或输入字节作下标
        crc = kCrc8Table[static_cast<std::uint8_t>(crc ^ data[i])];
    }
    // 返回最终余数
    return crc;
}

/**
 * @brief 计算 CRC16（协议整帧校验）。
 * @param data 待校验数据首地址；len 字节数；init 初值（协议要求 0xFFFF）。
 * @return 16 位校验值。
 */
inline std::uint16_t Crc16(const std::uint8_t *data, const std::size_t len,
                           // 参数续行：初始值默认 0xFFFF。
                           const std::uint16_t init = 0xFFFF) {
    // 从初值开始
    std::uint16_t crc = init;
    // 逐字节滚动
    for (std::size_t i = 0; i < len; ++i) {
        // 取当前 CRC 高字节与输入字节异或，作为查表索引。
        const std::uint16_t index = static_cast<std::uint16_t>(
                // 高字节与输入字节异或作下标
                (crc >> 8) ^ static_cast<std::uint16_t>(data[i]));
        // 低字节左移 8 位，再与查表得到的余项合并。
        crc = static_cast<std::uint16_t>(
                // 左移 8 位后异或查表值
                (crc << 8) ^ kCrc16Table[index & 0x00FFu]);
    }
    // 返回最终余数
    return crc;
}

/**
 * @brief 一帧完整的裁判系统串口数据。
 */
struct Frame {
    // 帧序号（对端自增，用于丢帧观察）
    std::uint8_t seq = 0;
    // 命令码（小端解析后的主机序）
    std::uint16_t cmd_id = 0;
    // 数据段（长度由帧头 data_length 决定）
    std::vector<std::uint8_t> data;
};

/**
 * @brief 增量式帧解析器：喂字节、取整帧，自动跳过噪声并重同步。
 * @note 用法：每次串口读到数据调用 Push()，随后反复 Pop() 直到返回 false。
 *       解析器不是线程安全的，只允许在 IO 线程（或单一消费者线程）里使用。
 */
class FrameParser {
    // 公开的喂入、取帧、清理和诊断接口。
public:
    /**
     * @brief 追加一段接收到的字节并尝试解析。
     * @param bytes 本次读到的原始字节（可以是半帧、多帧或纯噪声）。
     */
    void Push(const std::span<const std::uint8_t> bytes) {
        // 先入缓冲区
        buffer_.insert(buffer_.end(), bytes.begin(), bytes.end());
        // 尽量多解析出完整帧
        ParseAvailable();
        // 缓冲区异常膨胀时做一次截断，避免内存无限增长
        TrimIfNeeded();
    }

    /**
     * @brief 取出一帧。
     * @param out 出参：解析好的帧（仅返回 true 时有效）。
     * @return true 表示取到一帧；false 表示当前没有待取的帧。
     */
    [[nodiscard]] bool Pop(Frame &out) {
        // 没有待取帧
        if (pending_.empty()) {
            // 当前没有完整帧可交付，调用方可继续等待串口数据。
            return false;
        }
        // 取出最早的一帧（保持到达顺序）
        out = std::move(pending_.front());
        // 从待取队列移除
        pending_.pop_front();
        // out 已收到最早的完整帧，告知调用方继续处理。
        return true;
    }

    /**
     * @brief 清空全部内部状态（串口重连后调用，丢弃上一轮的半帧）。
     */
    void Clear() {
        // 清空尚未凑成完整帧的原始字节，避免重连后与新数据拼接。
        buffer_.clear();
        // 清空已经解析但尚未 Pop 的帧；重连前的旧帧不再交付。
        pending_.clear();
    }

    /**
     * @brief 查询累计 CRC/长度校验失败次数。
     * @return 自解析器创建或上次计数清零以来的失败次数。
     */
    [[nodiscard]] std::uint32_t CrcErrors() const { return crc_errors_; }
    /**
     * @brief 查询重同步和缓冲截断累计丢弃的字节数。
     * @return 丢弃字节计数，不包含仍在 buffer_ 中等待的数据。
     */
    [[nodiscard]] std::uint32_t DroppedBytes() const { return dropped_bytes_; }
    /**
     * @brief 查询当前原始字节缓冲区深度。
     * @return 尚未解析或等待后续分片的字节数。
     */
    [[nodiscard]] std::size_t BufferedBytes() const { return buffer_.size(); }

    // 私有解析循环、重同步、缓冲截断和原始队列状态。
private:
    /**
     * @brief 尽可能从缓冲区头部解析出完整帧。
     * @note 思路：循环执行「找 SOF → 校验长度 → 校验 CRC8 → 校验 CRC16 → 产出帧」；
     *       任一步失败只丢 1 个字节再重试，因此不会因一帧坏数据而永久错位。
     */
    void ParseAvailable() {
        // 持续解析，直到缓冲区不足一个帧头/整帧，或所有完整帧均已产出。
        while (true) {
            // 缓冲区里第一个 SOF 的位置
            std::size_t first_sof = 0;
            // 跳过 SOF 之前的噪声
            while (first_sof < buffer_.size() && buffer_[first_sof] != kSof) {
                // 尚在噪声区：右移候选位置，直到遇见 SOF 或到达缓冲区末尾。
                ++first_sof;
            }
            // 前面确实有噪声
            if (first_sof > 0) {
                // 按实际跳过的字节数累计丢弃量。
                dropped_bytes_ += static_cast<std::uint32_t>(first_sof);
                // 从缓冲区头部删除噪声，使候选 SOF 移到下标 0。
                buffer_.erase(buffer_.begin(),
                              // 丢掉噪声
                              buffer_.begin() + static_cast<std::ptrdiff_t>(first_sof));
            }
            // 连帧头都不够，等下一次读
            if (buffer_.size() < kHeaderSize) {
                // 保留现有字节并退出解析，等待 Push 追加后续数据。
                return;
            }

            // 从帧头偏移 1、2 处按小端读取 data_length。
            const std::uint16_t data_length = static_cast<std::uint16_t>(
                    // 小端拼长度
                    buffer_[1] | (static_cast<std::uint16_t>(buffer_[2]) << 8));
            // 长度离谱：几乎可以确定是伪 SOF
            if (data_length > kMaxDataSize) {
                // 计入校验失败，便于现场判断波特率/接线是否正常
                ++crc_errors_;
                // 丢 1 字节后重新找帧头
                DropOneByte();
                // 长度字段不可信，放弃当前候选并立即重新同步。
                continue;
            }

            // 整帧字节数
            const std::size_t total = kOverhead + data_length;
            // 半帧：等后续字节
            if (buffer_.size() < total) {
                // 当前缓冲区不足完整帧，保留状态并等待下一次串口读取。
                return;
            }

            // 帧头 CRC8 覆盖 data_length+seq
            const std::uint8_t crc8 = Crc8(buffer_.data() + 1, 3);
            // 帧头校验失败
            if (crc8 != buffer_[4]) {
                // 累计一次帧头校验失败。
                ++crc_errors_;
                // 只丢候选 SOF 一个字节，随后重新搜索真正的帧头。
                DropOneByte();
                // 回到解析循环开头尝试重同步。
                continue;
            }

            // 整帧校验（不含 SOF 与 CRC16 本身）
            const std::uint16_t crc16 = Crc16(buffer_.data() + 1, total - 3);
            // 读取帧尾线上的小端 CRC16，用于与计算值比较。
            const std::uint16_t crc16_received = static_cast<std::uint16_t>(
                    // 小端拼收到的校验值
                    buffer_[total - 2] | (static_cast<std::uint16_t>(buffer_[total - 1]) << 8));
            // 整帧校验失败
            if (crc16 != crc16_received) {
                // 累计一次数据/帧尾 CRC 失败。
                ++crc_errors_;
                // 丢弃一个候选帧头并重新同步，避免坏帧阻塞后续数据。
                DropOneByte();
                // 继续尝试解析缓冲区中的后续字节。
                continue;
            }

            // 组装一帧
            Frame frame;
            // 帧序号
            frame.seq = buffer_[3];
            // 从固定帧头后的两字节按小端解析命令码。
            frame.cmd_id = static_cast<std::uint16_t>(
                    // 小端拼命令码
                    buffer_[5] | (static_cast<std::uint16_t>(buffer_[6]) << 8));
            // data 起点
            frame.data.assign(buffer_.begin() + static_cast<std::ptrdiff_t>(kHeaderSize + kCmdIdSize),
                              // data 终点
                              buffer_.begin() + static_cast<std::ptrdiff_t>(kHeaderSize + kCmdIdSize + data_length));
            // 放入待取队列
            pending_.push_back(std::move(frame));
            // 从原始缓冲区删除已消费的完整帧，保留可能粘在其后的下一帧。
            buffer_.erase(buffer_.begin(),
                          // 从缓冲区移除整帧
                          buffer_.begin() + static_cast<std::ptrdiff_t>(total));
        }
    }

    /**
     * @brief 丢弃缓冲区最前面的 1 个字节（重同步用）。
     */
    void DropOneByte() {
        // 空缓冲区没有可丢弃字节；正常调用发生在候选帧校验失败后，通常非空。
        if (!buffer_.empty()) {
            // 只删除队首一字节，让后续字节有机会重新组成 SOF。
            buffer_.erase(buffer_.begin());
            // 累计重同步丢弃量。
            ++dropped_bytes_;
        }
    }

    /**
     * @brief 缓冲区超过上限时的兜底截断。
     * @note 思路：正常情况下 ParseAvailable 会把缓冲区清到不足一帧；一旦长时间解不出帧
     *       （例如波特率完全不匹配，收到的全是随机字节），就只保留最后一个 SOF 之后的内容。
     */
    void TrimIfNeeded() {
        // 允许的最大积压
        constexpr std::size_t kLimit = kOverhead + kMaxDataSize + 64;
        // 未超过兜底上限时保持现有缓冲，不因短暂半帧而误删。
        if (buffer_.size() <= kLimit) {
            // 尚未达到兜底阈值，不做截断。
            return;
        }
        // 从末尾向前寻找最近的 SOF；初始 size 是“尚未找到”的哨兵。
        std::size_t last_sof = buffer_.size();
        // 逐个下标向前扫描，直到 0 或发现候选帧头。
        while (last_sof > 0) {
            // 先前移再访问，确保最后检查的是 size-1，且不会下溢。
            --last_sof;
            // 找到最近的 SOF 后停止，尽量保留可能的新帧起点。
            if (buffer_[last_sof] == kSof) {
                // 已找到最近的候选 SOF，停止向前搜索。
                break;
            }
        }
        // 找到了可用的重同步点
        if (buffer_[last_sof] == kSof) {
            // 只统计并删除该 SOF 之前的字节。
            dropped_bytes_ += static_cast<std::uint32_t>(last_sof);
            // 保留从最近 SOF 开始的后缀，交给下一轮解析。
            buffer_.erase(buffer_.begin(),
                          // 参数续行：帧尾游标位置。
                          buffer_.begin() + static_cast<std::ptrdiff_t>(last_sof));
        // 一个 SOF 都没有，全部丢弃
        } else {
            // 整段都是无帧头噪声，按实际字节数累计后清空。
            dropped_bytes_ += static_cast<std::uint32_t>(buffer_.size());
            // 释放缓冲内容但保留容量，供后续接收复用。
            buffer_.clear();
        }
    }

    // 未消费的原始字节
    std::vector<std::uint8_t> buffer_;
    // 已解析、等待 Pop 的帧
    std::deque<Frame> pending_;
    // 校验失败计数
    std::uint32_t crc_errors_ = 0;
    // 丢弃字节计数
    std::uint32_t dropped_bytes_ = 0;
};

/**
 * @brief 按协议封一帧（仅用于单元测试与自检；真实设备由固件负责封装）。
 * @param cmd_id 命令码；seq 帧序号；data 数据段。
 * @return 完整帧字节（含 SOF、两个 CRC）。
 */
inline std::vector<std::uint8_t> BuildFrame(const std::uint16_t cmd_id, const std::uint8_t seq,
                                            // 参数续行：待处理字节视图。
                                            const std::span<const std::uint8_t> data) {
    // 输出缓冲
    std::vector<std::uint8_t> frame;
    // 按固定开销与数据长度预留，避免追加过程中多次扩容。
    frame.reserve(kOverhead + data.size());
    // SOF
    frame.push_back(kSof);
    // 长度低字节
    frame.push_back(static_cast<std::uint8_t>(data.size() & 0xFFu));
    // 长度高字节
    frame.push_back(static_cast<std::uint8_t>((data.size() >> 8) & 0xFFu));
    // 帧序号
    frame.push_back(seq);
    // 帧头 CRC8
    frame.push_back(Crc8(frame.data() + 1, 3));
    // 命令码低字节
    frame.push_back(static_cast<std::uint8_t>(cmd_id & 0xFFu));
    // 命令码高字节
    frame.push_back(static_cast<std::uint8_t>((cmd_id >> 8) & 0xFFu));
    // 数据段
    frame.insert(frame.end(), data.begin(), data.end());
    // 从 data_length 到 data 末尾
    // 当前 frame.size()-1 正好是 SOF 之后、CRC16 之前的字节数。
    const std::uint16_t crc16 = Crc16(frame.data() + 1, frame.size() - 1);
    // CRC16 低字节
    frame.push_back(static_cast<std::uint8_t>(crc16 & 0xFFu));
    // CRC16 高字节
    frame.push_back(static_cast<std::uint8_t>((crc16 >> 8) & 0xFFu));
    // 返回完整帧
    return frame;
}

}  // namespace RoboGo::io::referee
