// linux_platform_backend_frame.cpp：每帧渲染——ImGui 绘制数据录制、命令提交与呈现，以及键鼠输入捕获。
//
// 上下游：应用主循环在 BeginFrame 成功后调用 RenderFrame；本文件向 Vulkan 队列提交
// ImGui 绘制、视频采样与合并上传，再通过 FramePresent 呈现到 GLFW 窗口。
// 关键约束：获取交换链图像失败时必须取消 pending 上传；复用帧资源前等待 fence；
// 时间线等待值、信号值与数组计数必须一致；窗口最小化时不进入渲染。
//
// 从 linux_platform_backend.cpp 拆出，Impl 声明见 linux_platform_backend_internal.hpp。
#include "linux_platform_backend_internal.hpp"

namespace RoboGo::platform {

    /**
     * @brief 渲染并提交本帧，同时清理颜色为不透明黑。
     * @param draw_data 当前帧 ImGui 绘制数据。
     * @note 思路：尺寸非法时直接返回；否则设置清屏色并调用 FrameRender/FramePresent。
     */
    void PlatformBackend::Impl::RenderFrame(ImDrawData *draw_data) {
        // 尺寸非法（窗口不可见）
        if (draw_data->DisplaySize.x <= 0.0f || draw_data->DisplaySize.y <= 0.0f) {
            // 直接跳过本帧渲染
            return;
        }

        // 清屏色设为不透明黑色（RGBA）。
        main_window_data_.ClearValue.color.float32[0] = 0.0f;
        // 清屏色 G 分量
        main_window_data_.ClearValue.color.float32[1] = 0.0f;
        // 清屏色 B 分量
        main_window_data_.ClearValue.color.float32[2] = 0.0f;
        // 清屏色 A 分量（1.0 表示完全不透明）
        main_window_data_.ClearValue.color.float32[3] = 1.0f;
        // 录制并提交本帧渲染命令
        FrameRender(draw_data);
        // 将完成的帧呈现到屏幕
        FramePresent();
        // 首帧已经提交：X11 下此刻才把窗口映射出来，用户第一眼看到的就是完整界面。
        // 即使本次呈现因尺寸/驱动原因被跳过也照常显示，避免窗口永远不出现。
        if (defer_show_until_first_frame_ && !window_revealed_ && window_ != nullptr) {
            // 映射窗口（创建时用了 GLFW_VISIBLE=FALSE）
            glfwShowWindow(window_);
            // 标记已显示，后续帧不再重复调用
            window_revealed_ = true;
        }
        // 只有 GPU 时间戳池实际可用时才轮询旧帧结果并推进槽位。
        if (gpu_timestamps_.enabled()) {
            // 在 Present 之后非阻塞读取两帧前的查询，未就绪的区间留待后续处理。
            gpu_timestamps_.Poll(device_);
            // 轮询结束后切到下一帧槽，并清理新槽的上传结果状态。
            gpu_timestamps_.AdvanceFrame();
        }
    }

    /**
     * @brief 切换游戏输入捕获模式（隐藏并锁定鼠标）。
     * @param enabled true 隐藏并锁定光标（游戏操控），false 恢复普通光标。
     * @note 思路：enabled 为真时把 GLFW 光标模式设为 DISABLED（隐藏并捕获），否则恢复为 NORMAL。
     */
    void PlatformBackend::Impl::SetGameInputCapture(const bool enabled) {
        // 窗口无效或状态未变化时无需处理
        if (window_ == nullptr || game_input_captured_ == enabled) {
            // 窗口无效或状态已一致，无需处理
            return;
        }

        // 按开关设置光标模式：DISABLED 隐藏并捕获，NORMAL 恢复普通光标
        glfwSetInputMode(window_, GLFW_CURSOR, enabled ? GLFW_CURSOR_DISABLED : GLFW_CURSOR_NORMAL);
        // 开启捕获时的日志分支
        if (enabled) {
            // 调试日志：已进入隐藏并锁定鼠标的模式
            SPDLOG_DEBUG("已启用Linux隐藏并锁定鼠标模式");
        // 关闭捕获的分支
        } else {
            // 调试日志：已恢复普通鼠标模式
            SPDLOG_DEBUG("已恢复Linux鼠标模式");
        }
        // 记录当前捕获状态
        game_input_captured_ = enabled;
    }

    /**
     * @brief 渲染一帧——获取交换链图像、录制命令缓冲、提交渲染命令。
     * @param draw_data 当前帧 ImGui 绘制数据。
     * @note 思路：获取下一图像（过期则标记重建并返回），等待/重置 fence 与命令池，开渲染通道绘制后提交命令。
     */
    void PlatformBackend::Impl::FrameRender(ImDrawData *draw_data) {
        // 取当前信号量，并请求交换链中下一帧可用图像。
        // 图像获取信号量
        VkSemaphore image_acquired_semaphore = main_window_data_.FrameSemaphores[main_window_data_.SemaphoreIndex].ImageAcquiredSemaphore;
        // 渲染完成信号量
        VkSemaphore render_complete_semaphore = main_window_data_.FrameSemaphores[main_window_data_.SemaphoreIndex].RenderCompleteSemaphore;
        // 向交换链请求一张可用图像
        VkResult err = vkAcquireNextImageKHR(device_,
                                             // 目标交换链
                                             main_window_data_.Swapchain,
                                             // 超时时间：无限等待
                                             UINT64_MAX,
                                             // 图像可用时触发该信号量，供后续提交阶段等待
                                             image_acquired_semaphore,
                                             // 不使用围栏，这里依靠信号量做同步
                                             VK_NULL_HANDLE,
                                             // 输出本次取得的图像下标
                                             &main_window_data_.FrameIndex);
        // 交换链过期或次优时标记重建；仅过期则本帧直接返回。
        if (err == VK_ERROR_OUT_OF_DATE_KHR || err == VK_SUBOPTIMAL_KHR) {
            // 标记需要重建交换链
            swap_chain_rebuild_ = true;
        }
        // 交换链已过期，本帧无法渲染
        if (err == VK_ERROR_OUT_OF_DATE_KHR) {
            // 本次拷贝尚未进入任何已提交的主命令缓冲；作废 pending，防止重建后写到新槽。
            if (textures_) textures_->CancelPendingUpload();
            // 本帧直接返回，等下帧重建后再画
            return;
        }
        // 次优属于可接受结果，其它错误才需要检查
        if (err != VK_SUBOPTIMAL_KHR) {
            // 检查并上报真正的错误
            CheckVkResult(err);
        }

        // 取当前帧数据（含命令缓冲/围栏/帧缓冲）
        ImGui_ImplVulkanH_Frame *frame = &main_window_data_.Frames[main_window_data_.FrameIndex];
        // 等待该帧的 fence（上一轮渲染完成），再重置以便本帧复用。
        err = vkWaitForFences(device_, 1, &frame->Fence, VK_TRUE, UINT64_MAX);
        // 检查等待围栏的结果
        CheckVkResult(err);
        // 复位围栏，允许本帧重新提交时再次发信号
        err = vkResetFences(device_, 1, &frame->Fence);
        // 检查复位结果
        CheckVkResult(err);

        // 重置命令池后开始录制一次性命令缓冲。
        err = vkResetCommandPool(device_, frame->CommandPool, 0);
        // 检查命令池重置结果
        CheckVkResult(err);

        // 命令缓冲开始信息（清零）
        VkCommandBufferBeginInfo begin_info = {};
        // 填写结构体类型
        begin_info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        // 一次性提交：录完立即使用，不重复录制
        begin_info.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        // 开始录制命令缓冲
        err = vkBeginCommandBuffer(frame->CommandBuffer, &begin_info);
        // 检查开始结果
        CheckVkResult(err);
        // 渲染通道开始前写入 render 区间起点，并重置本槽 render 专用查询。
        gpu_timestamps_.BeginRender(frame->CommandBuffer);
        // 检查是否已有视频帧完成 staging 拷贝、等待并入本次主渲染提交。
        const bool merged_upload = textures_ && textures_->HasPendingUpload();
        // 存在 pending 上传时，把对应布局迁移、拷贝和时间戳命令录到当前主命令缓冲。
        if (merged_upload) {
            // 忽略录制函数的布尔返回值；pending 索引已由 HasPendingUpload 确认，失败时需作者确认是否仍应继续提交。
            (void)textures_->RecordPendingUpload(
                    // 命令缓冲参数指定拷贝命令的录制目标。
                    frame->CommandBuffer,
                    // 启用 GPU 计时时传入当前查询池，否则让录制路径跳过时间戳。
                    gpu_timestamps_.enabled() ? gpu_timestamps_.pool_handle() : VK_NULL_HANDLE,
                    // 上传区间使用当前帧槽的 query 0/1，与 render 的 query 2/3 分开。
                    gpu_timestamps_.enabled() ? gpu_timestamps_.upload_first_query() : 0);
        }

        // 配置渲染通道（渲染目标、区域、清屏值）并开/关渲染通道，由 ImGui Vulkan 后端绘制。
        VkRenderPassBeginInfo render_pass_info = {};
        // 填写结构体类型
        render_pass_info.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        // 使用交换链窗口的渲染通道
        render_pass_info.renderPass = main_window_data_.RenderPass;
        // 绑定本帧对应的帧缓冲
        render_pass_info.framebuffer = frame->Framebuffer;
        // 渲染区域宽度等于窗口宽度
        render_pass_info.renderArea.extent.width = main_window_data_.Width;
        // 渲染区域高度等于窗口高度
        render_pass_info.renderArea.extent.height = main_window_data_.Height;
        // 只有一个颜色附件需要清屏
        render_pass_info.clearValueCount = 1;
        // 指向清屏颜色（前面设为不透明黑）
        render_pass_info.pClearValues = &main_window_data_.ClearValue;
        // 进入渲染通道，之后的绘制都写入本帧帧缓冲
        vkCmdBeginRenderPass(frame->CommandBuffer, &render_pass_info, VK_SUBPASS_CONTENTS_INLINE);

        // 由 ImGui 的 Vulkan 后端录制实际的绘制命令
        ImGui_ImplVulkan_RenderDrawData(draw_data, frame->CommandBuffer);
        // 退出渲染通道
        vkCmdEndRenderPass(frame->CommandBuffer);
        // 渲染通道结束后写入 render 区间终点。
        gpu_timestamps_.EndRender(frame->CommandBuffer);

        // 提交命令：等待“图像获取”信号；时间线可用时，同时等待本帧视频纹理上传完成。
        // 时间线可用时，主提交才能携带上传完成等待和渲染完成信号值。
        const bool timeline_enabled = textures_ && textures_->timeline_supported();
        // 仅在时间线路径使用共享信号量；回退路径保持空句柄。
        const VkSemaphore timeline_semaphore =
                // 纹理管理器未创建或时间线初始化失败时均不启用额外等待。
                timeline_enabled ? textures_->timeline_semaphore() : VK_NULL_HANDLE;
        // 固定三项依次为图像获取、独立视频上传完成、合并上传前的旧渲染读取；未使用项的值保持 0。
        VkSemaphore wait_semaphores[3] = {image_acquired_semaphore, timeline_semaphore,
                                          // 数组长度必须与等待阶段和等待值数组一致。
                                          timeline_semaphore};
        // 图像获取在颜色附件输出阶段等待，独立上传在片元采样前等待，合并拷贝在传输阶段等待旧渲染。
        VkPipelineStageFlags wait_stages[3] = {
                // 第一项对应交换链图像可用信号量。
                VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                // 第二项保证当前显示视频纹理的拷贝先于片元着色器采样。
                VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                // 第三项保证合并拷贝覆写槽位前，上一次可能读取该槽的渲染已结束。
                VK_PIPELINE_STAGE_TRANSFER_BIT};
        // 普通二值信号量对应值保持 0；时间线项在启用后填入实际单调递增值。
        uint64_t wait_values[3] = {0, 0, 0};
        // 默认只等待交换链图像获取信号量。
        uint32_t wait_count = 1;
        // 后续上传依赖只在时间线可用时加入提交。
        if (timeline_enabled) {
            // 读取当前显示槽最近一次独立拷贝的时间线完成值。
            const uint64_t upload_value = textures_->CurrentVideoUploadValue();
            // 仅在确有上传值且不是同命令缓冲的合并拷贝时等待，避免对未提交值或自身做无效等待。
            if (upload_value > 0 && !merged_upload) {
                // 片元着色器采样前等待独立上传拷贝完成
                wait_values[1] = upload_value;
                // 启用第二项片元着色器等待。
                wait_count = 2;
            }
            // 合并上传不等待自己的 upload_value，而是等待该槽上一次渲染读取完成。
            if (merged_upload) {
                // 同一命令缓冲内的拷贝必须等该槽上一次渲染读取结束；屏障负责后续采样顺序。
                // 取得 pending 槽记录的 last_render_value；0 表示无需等待先前渲染。
                wait_values[2] = textures_->PendingUploadRenderValue();
                // 只有旧渲染值非 0 才加入第三个等待项，否则保留等待计数 2。
                if (wait_values[2] > 0) wait_count = 3;
            }
        }

        // 为本次主渲染分配全局递增时间线值；非时间线路径为 0。
        const uint64_t render_value = timeline_enabled ? textures_->AllocateTimelineValue() : 0;
        // 提交完成时同时通知呈现用二值信号量和可选的渲染时间线信号量。
        VkSemaphore signal_semaphores[2] = {render_complete_semaphore, timeline_semaphore};
        // 二值信号量值保持 0，时间线信号量使用本次渲染值。
        uint64_t signal_values[2] = {0, render_value};

        // 时间线提交扩展用于提供等待值和信号值。
        VkTimelineSemaphoreSubmitInfo timeline_submit = {};
        // 填写扩展结构类型，并通过 submit_info.pNext 链接到提交信息。
        timeline_submit.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
        // 只有时间线启用时才填充非零的等待/信号值计数。
        if (timeline_enabled) {
            // 等待数量与 submit_info.waitSemaphoreCount 保持一致。
            timeline_submit.waitSemaphoreValueCount = wait_count;
            // 提供三个等待槽位对应的时间线数值数组。
            timeline_submit.pWaitSemaphoreValues = wait_values;
            // 主提交固定发出渲染完成和时间线两个信号。
            timeline_submit.signalSemaphoreValueCount = 2;
            // 提供渲染时间线的目标值；二值信号量对应项为 0。
            timeline_submit.pSignalSemaphoreValues = signal_values;
        }

        // 提交信息（清零）
        VkSubmitInfo submit_info = {};
        // 填写结构体类型
        submit_info.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        // 等待图像获取（以及可选的上传完成）
        submit_info.waitSemaphoreCount = wait_count;
        // 等待信号量数组
        submit_info.pWaitSemaphores = wait_semaphores;
        // 各信号量对应的等待阶段
        submit_info.pWaitDstStageMask = wait_stages;
        // 提交 1 个命令缓冲
        submit_info.commandBufferCount = 1;
        // 指向本帧命令缓冲
        submit_info.pCommandBuffers = &frame->CommandBuffer;
        // 时间线路径需要同时发出呈现完成信号和渲染时间线值。
        if (timeline_enabled) {
            // 渲染完成 + 渲染时间线
            submit_info.signalSemaphoreCount = 2;
            // 信号量数组
            submit_info.pSignalSemaphores = signal_semaphores;
            // 附带时间线等待/信号值
            submit_info.pNext = &timeline_submit;
        // 无时间线时退回 ImGui 原有的单信号量提交。
        } else {
            // 回退路径只发渲染完成信号量
            submit_info.signalSemaphoreCount = 1;
            // 供呈现阶段等待
            submit_info.pSignalSemaphores = &render_complete_semaphore;
        }

        // 结束主命令缓冲录制，之后才能提交到队列。
        err = vkEndCommandBuffer(frame->CommandBuffer);
        // 检查录制结果
        CheckVkResult(err);
        // 提交到队列，GPU 完成时给本帧围栏发信号
        err = vkQueueSubmit(queue_, 1, &submit_info, frame->Fence);
        // 检查提交结果
        CheckVkResult(err);
        // 只有时间线提交成功后记录渲染值并确认 pending 状态。
        if (timeline_enabled) {
            // 记录本帧渲染值：后续独立上传据此等待 GPU 读取结束。
            textures_->RecordVideoRenderValue(render_value);
            // 合并上传与主渲染同批完成，因此以同一 render_value 更新该槽 upload_value 并清除 pending。
            if (merged_upload) textures_->CompletePendingUpload(render_value);
        }
    }

    /**
     * @brief 将已渲染完成的帧呈现到屏幕，并轮转信号量索引。
     * @note 思路：若需重建交换链则跳过；否则用“渲染完成”信号量提交呈现，处理过期/次优，并递增 SemaphoreIndex。
     */
    void PlatformBackend::Impl::FramePresent() {
        // 需要重建交换链时跳过呈现
        if (swap_chain_rebuild_) {
            // 直接返回，等下一帧重建后再呈现
            return;
        }

        // 本帧渲染完成信号量
        VkSemaphore render_complete_semaphore = main_window_data_.FrameSemaphores[main_window_data_.SemaphoreIndex].RenderCompleteSemaphore;
        // 呈现信息（清零）
        VkPresentInfoKHR present_info = {};
        // 填写结构体类型
        present_info.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
        // 呈现前等待 1 个信号量
        present_info.waitSemaphoreCount = 1;
        // 等待渲染完成信号量
        present_info.pWaitSemaphores = &render_complete_semaphore;
        // 只呈现 1 个交换链
        present_info.swapchainCount = 1;
        // 指向交换链
        present_info.pSwapchains = &main_window_data_.Swapchain;
        // 要呈现的图像下标
        present_info.pImageIndices = &main_window_data_.FrameIndex;
        // 提交呈现请求
        VkResult err = vkQueuePresentKHR(queue_, &present_info);
        // 过期或次优都标记需要重建
        if (err == VK_ERROR_OUT_OF_DATE_KHR || err == VK_SUBOPTIMAL_KHR) {
            // 置重建标志
            swap_chain_rebuild_ = true;
        }
        // 过期则本帧到此结束
        if (err == VK_ERROR_OUT_OF_DATE_KHR) {
            // 直接返回
            return;
        }
        // 非次优的其它错误才需要上报
        if (err != VK_SUBOPTIMAL_KHR) {
            // 检查并上报错误
            CheckVkResult(err);
        }
        // 轮转信号量索引（双缓冲）
        main_window_data_.SemaphoreIndex = (main_window_data_.SemaphoreIndex + 1) % main_window_data_.SemaphoreCount;
    }

}  // namespace RoboGo::platform
