// config_test.cpp：性能参数解析、范围校验与配置往返保留的独立测试。
//
// 测试策略：先用越界值和合法边界检查 Sanitize 的回退规则，再在独占临时工作目录中
// 读写真实 config.toml，验证已知配置加载、保存时未知键/注释/其他节的保留，
// 以及目标节为空、位于其他节之前时新增键仍插入正确作用域。
#include "app/config.hpp"  // 被测的配置加载、清洗与定点保存接口。

#include <chrono>    // 稳定时钟时间戳，用于生成唯一临时目录名。
#include <cstdio>    // 输出失败信息与测试统计。
#include <filesystem>  // 临时目录创建、切换、路径拼接与递归清理。
#include <fstream>   // 构造配置文件和读回保存结果。
#include <string>    // 配置文本与路径字符串。
#include <vector>    // 收集清洗过程中产生的告警。

namespace {

int checks = 0;    // 断言总数；本独立测试不与其他 TU 共享。
int failures = 0;  // 失败断言数。

// 布尔断言：失败只记录不中止，便于一次跑完所有配置检查。
void Check(bool condition, const char *what) {
    ++checks;  // 累计检查次数。
    // 条件不成立时累计失败并输出失败检查点。
    if (!condition) {
        ++failures;                     // 条件不成立时累计失败。
        std::printf("FAIL %s\n", what);  // 输出失败检查点。
    }
}

// RAII 工作目录守卫：构造时进入全新临时目录，析构时恢复原目录并删除全部测试文件。
class WorkingDirectoryGuard {
// 公开接口：构造与析构负责切换/恢复工作目录。
public:
    // 准备唯一临时目录并切换当前工作目录；error_code 版本避免清理失败抛出异常。
    WorkingDirectoryGuard() {
        std::error_code error;  // 接收文件系统操作的非致命错误。
        original_ = std::filesystem::current_path(error);  // 保存调用前目录，供析构恢复。
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();  // 唯一时间戳。
        // 拼接本次用例专属的临时目录路径。
        temporary_ = std::filesystem::temp_directory_path() /
                     ("robogo_config_test_" + std::to_string(stamp));  // 拼出本用例专属目录。
        std::filesystem::remove_all(temporary_, error);  // 先清理同名残留；首次运行通常不存在。
        std::filesystem::create_directories(temporary_, error);  // 创建临时目录及缺失父目录。
        std::filesystem::current_path(temporary_, error);  // 切换后 Load/Save 才会操作测试配置。
    }

    // 清理守卫：无论用例正常结束还是提前返回，都恢复工作目录并删除临时目录。
    ~WorkingDirectoryGuard() {
        std::error_code error;  // 析构函数不抛异常，错误在此忽略。
        std::filesystem::current_path(original_, error);  // 必须先离开待删除目录。
        std::filesystem::remove_all(temporary_, error);   // 递归删除 config.toml 等测试产物。
    }

    // 返回当前临时目录下固定的配置文件路径。
    std::filesystem::path config_path() const { return temporary_ / "config.toml"; }

// 内部保存的目录状态。
private:
    std::filesystem::path original_;   // 进入临时目录前的工作目录。
    std::filesystem::path temporary_;  // 本守卫创建并负责清理的目录。
};

// 以截断模式写入完整配置文本，确保每次测试都从指定内容开始。
void WriteFile(const std::filesystem::path &path, const std::string &content) {
    std::ofstream output(path, std::ios::trunc);  // trunc 覆盖旧内容，避免残留尾部。
    output << content;                            // 一次性写入测试构造的 TOML。
}

// 读取整个文本文件；迭代器构造会一直读到文件结束。
std::string ReadFile(const std::filesystem::path &path) {
    std::ifstream input(path);  // 默认文本模式，按原样读回换行与 UTF-8 注释。
    // 用输入流迭代器读完整文件内容（含空白与换行）。
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

// 验证所有性能字段的非法值回退、告警数量，以及合法下限/边界值不被误改。
void TestSanitize() {
    using RoboGo::app::PerformanceSettings;          // 配置值集合。
    using RoboGo::app::SanitizePerformanceSettings;  // 被测清洗函数。

    PerformanceSettings settings;                 // 从默认值开始，仅显式布置待检查字段。
    settings.video_ring_size = 2;                // 小于合法下限 4。
    settings.video_drop_watermark = 9;            // 大于环形队列允许的上限。
    settings.upload_wait_ms = 4.0;                // 超出允许范围。
    settings.present_mode = "vsync";              // 不受支持的呈现模式。
    settings.swapchain_min_images = 9;            // 超出交换链图像数上限。
    settings.mqtt_queue_capacity = 0;             // 零容量会导致队列无法工作。
    settings.mqtt_messages_per_frame = 0;         // 零帧预算会导致 MQTT 消息饥饿。
    settings.metrics_interval_ms = 10;            // 低于指标采样间隔下限。
    settings.metrics_max_bytes = 1;              // 低于轮转文件大小下限。
    settings.metrics_backup_count = 99;          // 超过保留备份数上限。
    settings.video_zero_copy = "maybe";           // 非法零拷贝策略。
    std::vector<std::string> warnings;            // 收集每个非法值对应的告警。
    const auto valid = SanitizePerformanceSettings(settings, &warnings, "test");  // 执行清洗并标注来源。
    Check(valid.video_ring_size == 4, "ring size fallback");  // 非法环大小回退为 4。
    Check(valid.video_drop_watermark == 2, "drop watermark fallback");  // 非法丢帧水位回退为 2。
    Check(valid.upload_wait_ms == 1.0, "upload wait fallback");  // 非法上传等待回退为 1ms。
    Check(valid.present_mode == "fifo", "present mode fallback");  // 未知呈现模式回退 fifo。
    Check(valid.swapchain_min_images == 2, "swapchain images fallback");  // 非法图像数回退 2。
    Check(valid.mqtt_queue_capacity == 4096, "mqtt capacity fallback");  // MQTT 容量恢复默认 4096。
    Check(valid.mqtt_messages_per_frame == 2048, "mqtt frame budget fallback");  // 帧预算恢复 2048。
    Check(valid.metrics_interval_ms == 1000, "metrics interval fallback");  // 指标间隔恢复 1000ms。
    Check(valid.metrics_max_bytes == 8 * 1024 * 1024, "metrics size fallback");  // 文件上限恢复 8MiB。
    Check(valid.metrics_backup_count == 3, "metrics backup fallback");  // 备份数恢复 3。
    Check(valid.video_zero_copy == "auto", "zero copy fallback");  // 未知零拷贝策略回退 auto。
    Check(warnings.size() >= 10, "each invalid value produces warning");  // 每个非法配置都应留下可诊断告警。

    settings = {};                                // 重置为默认值，避免上一组非法值干扰边界测试。
    settings.video_ring_size = 6;                 // 合法范围内的非默认值。
    settings.video_drop_watermark = 1;            // 合法下限 1。
    settings.upload_wait_ms = 0.0;                // 0 表示不等待，属于合法边界。
    settings.present_mode = "mailbox";            // 合法呈现模式。
    settings.swapchain_min_images = 4;            // 合法交换链图像数。
    settings.mqtt_queue_capacity = 1;             // 容量 1 是合法下限。
    settings.mqtt_messages_per_frame = 1;         // 每帧 1 条是合法下限。
    settings.metrics_interval_ms = 200;           // 合法采样间隔。
    settings.metrics_max_bytes = 1024;             // 合法文件大小下限。
    settings.metrics_backup_count = 0;            // 不保留备份是合法配置。
    const auto boundary = SanitizePerformanceSettings(settings);  // 不传告警指针，验证可选参数路径。
    // 校验视频合法边界值原样保留。
    Check(boundary.video_ring_size == 6 && boundary.video_drop_watermark == 1,
          "video valid boundaries retained");  // 视频合法值必须原样保留。
    // 校验 upload_wait_ms=0 与 mailbox 均属合法边界。
    Check(boundary.upload_wait_ms == 0.0 && boundary.present_mode == "mailbox",
          "upload/present valid boundaries retained");  // 0 等待和 mailbox 不得被误回退。
    // 校验 MQTT 两个下限值不被误判为非法。
    Check(boundary.mqtt_queue_capacity == 1 && boundary.mqtt_messages_per_frame == 1,
          "mqtt valid boundaries retained");  // MQTT 两个下限值不得被误判为非法。
}

// 验证 TOML 加载、保存保留未知内容、非法文件回退以及空节插入的位置正确性。
void TestFileRoundTrip() {
    WorkingDirectoryGuard directory;  // 进入并最终清理独立临时工作目录。
    // 原始配置文本起始（含顶部注释与行内注释）。
    const std::string original =
            // 续行：顶部注释。
            "# 顶部注释\n"
            // 续行：mqtt 节与行内注释、未知键。
            "[mqtt]\nserver = \"127.0.0.1:3333\" # 行内注释\nunknown_mqtt = \"keep\"\n"
            // 续行：video 节各配置项。
            "[video]\nring_size = 6\ndrop_watermark = 1\nupload_wait_ms = 0.5\n"
            // 续行：零拷贝关闭。
            "zero_copy = \"off\"\n"
            // 续行：render 节各配置项。
            "[render]\npresent_mode = \"mailbox\"\nmin_images = 3\ngpu_timestamps = true\n"
            // 续行：metrics 节各配置项。
            "[metrics]\njsonl = true\npath = \"metrics/test.jsonl\"\ninterval_ms = 500\n"
            // 续行：指标文件上限与备份数。
            "max_bytes = 4096\nbackup_count = 2\n"
            "[custom]\nkeep_me = 42\n";  // 混合已知键、未知键、自定义节和中文注释。
    WriteFile(directory.config_path(), original);  // 将完整样本写入临时 config.toml。

    const auto loaded = RoboGo::app::LoadPerformanceSettings();  // 从当前工作目录加载并清洗。
    Check(loaded.values.video_ring_size == 6, "file ring loaded");  // 验证 ring_size 映射。
    Check(loaded.values.video_drop_watermark == 1, "file watermark loaded");  // 验证丢帧水位映射。
    Check(loaded.values.upload_wait_ms == 0.5, "file wait loaded");  // 验证浮点等待时间。
    Check(loaded.values.video_zero_copy == "off", "file zero copy loaded");  // 验证零拷贝字符串。
    Check(loaded.values.present_mode == "mailbox", "file present loaded");  // 验证呈现模式。
    // 校验 render 节整数与布尔键正确加载。
    Check(loaded.values.swapchain_min_images == 3 && loaded.values.gpu_timestamps,
          "file render loaded");  // 同节整数与布尔键都应正确加载。
    // 校验 metrics 开关与三个数值字段正确加载。
    Check(loaded.values.metrics_jsonl && loaded.values.metrics_interval_ms == 500 &&
          // 条件续行：校验加载后的指标配置项。
          loaded.values.metrics_max_bytes == 4096 && loaded.values.metrics_backup_count == 2,
          "file metrics loaded");  // 指标开关及三个数值字段均应加载。

    Check(RoboGo::app::SaveConfiguredMqttServer("10.0.0.8:3333"), "save mqtt");  // 更新已知 MQTT 键。
    Check(RoboGo::app::SaveConfiguredRadarWireFormat("flat"), "save radar");  // 向缺失的 radar 节/键写入。
    const auto saved = ReadFile(directory.config_path());  // 读回保存后的完整文本。
    // 校验同节未知键被保留。
    Check(saved.find("unknown_mqtt = \"keep\"") != std::string::npos,
          "unknown mqtt key preserved");  // 更新已知键不能删除同节未知键。
    // 校验未识别的自定义节整体保留。
    Check(saved.find("[custom]\nkeep_me = 42") != std::string::npos,
          "unknown section preserved");  // 未识别的自定义节必须整体保留。
    Check(saved.find("ring_size = 6") != std::string::npos, "video section preserved");  // 视频节不能丢。
    // 校验 render 节仍存在。
    Check(saved.find("present_mode = \"mailbox\"") != std::string::npos,
          "render section preserved");  // 渲染节不能丢。
    Check(saved.find("max_bytes = 4096") != std::string::npos, "metrics section preserved");  // 指标节不能丢。
    // 校验服务器地址被更新为新值。
    Check(saved.find("server = \"10.0.0.8:3333\"") != std::string::npos,
          "mqtt value updated");  // 旧服务器地址应被新值替换。
    // 校验 radar 节已成功写入。
    Check(saved.find("wire_format = \"flat\"") != std::string::npos,
          "radar section appended");  // radar 配置应成功写入。
    Check(saved.find("顶部注释") != std::string::npos, "leading comment preserved");  // 文件头中文注释必须保留。

    WriteFile(directory.config_path(), "[video]\nring_size = 99\n[metrics]\njsonl = maybe\n");  // 构造非法数值和布尔文本。
    const auto invalid = RoboGo::app::LoadPerformanceSettings();  // 加载非法配置，不应崩溃。
    Check(invalid.values.video_ring_size == 4, "invalid file ring falls back");  // 99 应回退默认环大小。
    Check(!invalid.values.metrics_jsonl, "invalid bool retains default false");  // 非法布尔值保持默认 false。
    Check(!invalid.warnings.empty(), "invalid file reports warning");  // 非法文件必须产生可诊断告警。

    // 空行不能触发 front() 越界；目标节位于其他节之前且缺键时，新键必须留在本节内。
    WriteFile(directory.config_path(),
              // 参数续行：含未知键的配置文件内容。
              "[mqtt]\nserver = \"127.0.0.1:3333\"\n\nunknown = 1\n"
              "[video]\nring_size = 4\n[radar]\n\n[render]\npresent_mode = \"fifo\"\n");  // radar 为空且后接 render。
    // 校验空行/空节场景下保存成功。
    Check(RoboGo::app::SaveConfiguredRadarWireFormat("flat"),
          "save into missing key with blank line");  // 空行和空目标节不得导致保存失败。
    // 校验新键可被正确读回。
    Check(RoboGo::app::LoadConfiguredRadarWireFormat() == "flat",
          "inserted radar value reloads from correct section");  // 新键应能被后续加载读回。
    const std::string saved_nested = ReadFile(directory.config_path());  // 再次读取保存文本以检查节归属。
    const auto radar_at = saved_nested.find("[radar]");    // 定位目标节起点。
    const auto render_at = saved_nested.find("[render]");  // 定位后继节起点。
    // 校验 radar 节位于 render 节之前。
    Check(radar_at != std::string::npos && radar_at < render_at,
          "radar section inserted before following render section");  // 两个节都存在且顺序未乱。
    // 条件续行：radar 与 render 节均存在。
    if (radar_at != std::string::npos && render_at != std::string::npos) {
        const auto radar_body = saved_nested.substr(radar_at, render_at - radar_at);  // 截取 radar 到 render 之间的正文。
        // 条件续行：radar 节保留 flat 雷达格式。
        Check(radar_body.find("wire_format = \"flat\"") != std::string::npos,
              "missing key inserted inside target section");  // 新键不能落入后面的 render 节。
    }
    // 条件续行：保存结果保留未知键。
    Check(saved_nested.find("unknown = 1") != std::string::npos,
          "unknown key before next section preserved");  // 空行前的未知 MQTT 键也必须保留。
}

}  // namespace

// 依次运行清洗与文件往返测试，并以失败数决定进程退出码。
int main() {
    TestSanitize();       // 先验证不依赖文件系统的参数清洗。
    TestFileRoundTrip();  // 再验证真实 TOML 读写和临时目录清理。
    std::printf("config: %d checks, %d failed\n", checks, failures);  // 输出汇总供 CTest 日志使用。
    return failures == 0 ? 0 : 1;  // 任一断言失败即返回非 0。
}
