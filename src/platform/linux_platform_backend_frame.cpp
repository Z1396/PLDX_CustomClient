// linux_platform_backend_frame.cpp：每帧渲染——ImGui 绘制数据录制、命令提交与呈现，以及键鼠输入捕获。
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
        if (gpu_timestamps_.enabled()) {
            gpu_timestamps_.Poll(device_);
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
        gpu_timestamps_.BeginRender(frame->CommandBuffer);
        const bool merged_upload = textures_ && textures_->HasPendingUpload();
        if (merged_upload) {
            (void)textures_->RecordPendingUpload(
                    frame->CommandBuffer,
                    gpu_timestamps_.enabled() ? gpu_timestamps_.pool_handle() : VK_NULL_HANDLE,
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
        gpu_timestamps_.EndRender(frame->CommandBuffer);

        // 提交命令：等待“图像获取”信号；时间线可用时，同时等待本帧视频纹理上传完成。
        const bool timeline_enabled = textures_ && textures_->timeline_supported();
        const VkSemaphore timeline_semaphore =
                timeline_enabled ? textures_->timeline_semaphore() : VK_NULL_HANDLE;
        VkSemaphore wait_semaphores[3] = {image_acquired_semaphore, timeline_semaphore,
                                          timeline_semaphore};
        VkPipelineStageFlags wait_stages[3] = {
                VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT};
        uint64_t wait_values[3] = {0, 0, 0};
        uint32_t wait_count = 1;
        if (timeline_enabled) {
            const uint64_t upload_value = textures_->CurrentVideoUploadValue();
            if (upload_value > 0 && !merged_upload) {
                // 片元着色器采样前等待独立上传拷贝完成
                wait_values[1] = upload_value;
                wait_count = 2;
            }
            if (merged_upload) {
                // 同一命令缓冲内的拷贝必须等该槽上一次渲染读取结束；屏障负责后续采样顺序。
                wait_values[2] = textures_->PendingUploadRenderValue();
                if (wait_values[2] > 0) wait_count = 3;
            }
        }

        const uint64_t render_value = timeline_enabled ? textures_->AllocateTimelineValue() : 0;
        VkSemaphore signal_semaphores[2] = {render_complete_semaphore, timeline_semaphore};
        uint64_t signal_values[2] = {0, render_value};

        VkTimelineSemaphoreSubmitInfo timeline_submit = {};
        timeline_submit.sType = VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO;
        if (timeline_enabled) {
            timeline_submit.waitSemaphoreValueCount = wait_count;
            timeline_submit.pWaitSemaphoreValues = wait_values;
            timeline_submit.signalSemaphoreValueCount = 2;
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
        if (timeline_enabled) {
            // 渲染完成 + 渲染时间线
            submit_info.signalSemaphoreCount = 2;
            // 信号量数组
            submit_info.pSignalSemaphores = signal_semaphores;
            // 附带时间线等待/信号值
            submit_info.pNext = &timeline_submit;
        } else {
            // 回退路径只发渲染完成信号量
            submit_info.signalSemaphoreCount = 1;
            // 供呈现阶段等待
            submit_info.pSignalSemaphores = &render_complete_semaphore;
        }

        err = vkEndCommandBuffer(frame->CommandBuffer);
        // 检查录制结果
        CheckVkResult(err);
        // 提交到队列，GPU 完成时给本帧围栏发信号
        err = vkQueueSubmit(queue_, 1, &submit_info, frame->Fence);
        // 检查提交结果
        CheckVkResult(err);
        if (timeline_enabled) {
            // 记录本帧渲染值：后续独立上传据此等待 GPU 读取结束。
            textures_->RecordVideoRenderValue(render_value);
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
