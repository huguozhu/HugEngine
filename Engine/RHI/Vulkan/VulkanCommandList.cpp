// ============================================================
// VulkanCommandList.cpp — Vulkan 命令缓冲录制核心
//
// 拆分:
//   VulkanCommandList_RenderPass.cpp — BeginRenderPass / OffscreenPass
//   VulkanCommandList_Submit.cpp      — Submit / 跨队列同步 / Timeline
// ============================================================
#include "RHI/RHI.h"
#include "RHI/SwapChain.h"
#include "RHI/CommandList.h"
#include "RHI/Buffer.h"
#include "RHI/Shader.h"
#include "RHI/TextureLayoutTracker.h"   // 纹理布局追踪（跨帧真实布局，供 RenderGraph 查询）
#include "RHI/ThreadAffinity.h"         // T0.1：命令录制只允许在拥有线程（渲染线程）
#include "Core/Log.h"
#include "Core/Assert.h"
#include "Core/CVar.h"

#include "VulkanPlatform.h"
#include <vulkan/vulkan.h>

#include <algorithm>
#include <cstdlib>   // std::getenv（HE_TRACE_FB 帧缓冲追踪开关）
#include <vector>
#include <cstring>
#include <cstdio>

#include "VulkanCommandList.h"
#include "VulkanDevice.h"
#include "VulkanQueryPool.h"

namespace {

// DrawCall 级调试 marker 开关（r.Debug.DrawMarker 0 关闭；默认开启）
// 关闭后 EmitDrawLabel 不再插入任何瞬时标签，渲染开销为零
he::CVar<bool> cvDrawMarker("r.Debug.DrawMarker", true,
    "DrawCall 级调试 marker：RenderDoc 中标记每个 Draw/Dispatch");

} // namespace

namespace he::rhi {

// ============================================================
// ResourceState → VkImageLayout 映射（支持位组合，写状态优先）
// ============================================================
static VkImageLayout ToVkImageLayout(ResourceState state) {
    u32 s = u32(state);
    if (s & u32(ResourceState::DepthStencilWrite)) return VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    if (s & u32(ResourceState::DepthStencilRead))  return VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
    if (s & u32(ResourceState::RenderTarget))       return VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    if (s & u32(ResourceState::ShaderResource))     return VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    if (s & u32(ResourceState::Present))            return VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    if (s & u32(ResourceState::UnorderedAccess))    return VK_IMAGE_LAYOUT_GENERAL;
    if (s & u32(ResourceState::CopySrc))            return VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    if (s & u32(ResourceState::CopyDst))            return VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    return VK_IMAGE_LAYOUT_UNDEFINED;
}

// PipelineStage → VkPipelineStageFlags 映射
static VkPipelineStageFlags ToVkPipelineStageFlags(PipelineStage stage) {
    VkPipelineStageFlags flags = 0;
    u32 s = u32(stage);
    if (s & u32(PipelineStage::ColorAttachmentOutput))   flags |= VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    // 间接参数读取 / 顶点输入阶段：此前缺这两项，「计算写间接命令 → 间接绘制」的屏障在 Vulkan 下
    // 不等间接参数读取（逐实例剔除的实例数被读成清零后的 0，实例化网格时有时无）
    if (s & u32(PipelineStage::DrawIndirect))            flags |= VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT;
    if (s & u32(PipelineStage::VertexInput))             flags |= VK_PIPELINE_STAGE_VERTEX_INPUT_BIT;
    if (s & u32(PipelineStage::FragmentShader))          flags |= VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    if (s & u32(PipelineStage::ComputeShader))           flags |= VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
    if (s & u32(PipelineStage::Transfer))                flags |= VK_PIPELINE_STAGE_TRANSFER_BIT;
    if (s & u32(PipelineStage::EarlyFragmentTests))      flags |= VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT;
    if (s & u32(PipelineStage::LateFragmentTests))       flags |= VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
    if (s & u32(PipelineStage::VertexShader))             flags |= VK_PIPELINE_STAGE_VERTEX_SHADER_BIT;
    if (s & u32(PipelineStage::RayTracingShader))          flags |= VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR;
    if (s & u32(PipelineStage::AccelerationStructureBuild)) flags |= VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;
    // 【§14.8 任务 22】Mesh / Task 阶段：Nanite 的硬光栅读数缓冲由 mesh 着色器原子累加，
    //   清零屏障的 dstStage 必须覆盖它（见 `RHI/Types.h` 里 PipelineStage 的说明）。
    if (s & u32(PipelineStage::MeshShader))                flags |= VK_PIPELINE_STAGE_MESH_SHADER_BIT_EXT;
    if (s & u32(PipelineStage::TaskShader))                flags |= VK_PIPELINE_STAGE_TASK_SHADER_BIT_EXT;
    return flags ? flags : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
}

// ResourceState → VkAccessFlags 映射
static VkAccessFlags ToVkAccessFlags(ResourceState state) {
    VkAccessFlags flags = 0;
    u32 s = u32(state);
    if (s & u32(ResourceState::DepthStencilWrite)) flags |= VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    if (s & u32(ResourceState::DepthStencilRead))  flags |= VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
    if (s & u32(ResourceState::ShaderResource))     flags |= VK_ACCESS_SHADER_READ_BIT;
    if (s & u32(ResourceState::RenderTarget))       flags |= VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    if (s & u32(ResourceState::UnorderedAccess))    flags |= VK_ACCESS_SHADER_WRITE_BIT;
    if (s & u32(ResourceState::CopySrc))            flags |= VK_ACCESS_TRANSFER_READ_BIT;
    if (s & u32(ResourceState::CopyDst))            flags |= VK_ACCESS_TRANSFER_WRITE_BIT;
    if (s & u32(ResourceState::IndirectArgument))   flags |= VK_ACCESS_INDIRECT_COMMAND_READ_BIT;   // 间接参数读取
    return flags ? flags : VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
}

// ============================================================
// 构造/析构
// ============================================================

VulkanCommandList::VulkanCommandList(VkDevice device, VkQueue queue, u32 queueFamily,
                                     VulkanDevice* vulkanDevice)
    : m_Device(device), m_Queue(queue), m_QueueFamily(queueFamily)
    , m_VulkanDevice(vulkanDevice)
{
    // 创建三缓冲命令池 + 命令缓冲 + 栅栏
    for (u32 i = 0; i < kMaxFramesInFlight; ++i) {
        VkCommandPoolCreateInfo poolInfo{};
        poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        poolInfo.queueFamilyIndex = m_QueueFamily;
        poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        vkCreateCommandPool(m_Device, &poolInfo, nullptr, &m_CmdPools[i]);

        VkCommandBufferAllocateInfo allocInfo{};
        allocInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        allocInfo.commandPool = m_CmdPools[i];
        allocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        allocInfo.commandBufferCount = 1;
        vkAllocateCommandBuffers(m_Device, &allocInfo, &m_CmdBuffers[i]);

        VkFenceCreateInfo fenceInfo{};
        fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        fenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        vkCreateFence(m_Device, &fenceInfo, nullptr, &m_Fences[i]);
    }
}

// 辅助命令缓冲构造（预分配 kMaxSecondaryCBs 个 sec CB，避免复用冲突）
VulkanCommandList::VulkanCommandList(VkDevice device, u32 queueFamily,
                                     VulkanDevice* vulkanDevice)
    : m_Device(device), m_QueueFamily(queueFamily), m_VulkanDevice(vulkanDevice)
{
    VkCommandPoolCreateInfo poolInfo{};
    poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    poolInfo.queueFamilyIndex = m_QueueFamily;
    poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    vkCreateCommandPool(m_Device, &poolInfo, nullptr, &m_SecondaryPool);

    VkCommandBufferAllocateInfo allocInfo{};
    allocInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    allocInfo.commandPool = m_SecondaryPool;
    allocInfo.level = VK_COMMAND_BUFFER_LEVEL_SECONDARY;
    allocInfo.commandBufferCount = kMaxSecondaryCBs;
    vkAllocateCommandBuffers(m_Device, &allocInfo, m_SecCmdBuffers);
    m_SecSlot = 0;
}

VulkanCommandList::~VulkanCommandList() {
    // 等待 GPU 完成所有工作，确保本对象自己的资源（池/栅栏）可以安全释放
    vkDeviceWaitIdle(m_Device);

    // ── 注意：**不要**在这里清空设备级的延迟销毁队列 ──
    //
    // 曾经这里调用 GetDeferredDestroy().FlushAll()，实测造成启动期 110 次校验错误：
    // RenderGraph::ExecuteWithAsyncCompute 每帧创建一个**临时** Compute 命令列表
    // （device->CreateCommandList(QueueType::Compute)），它在帧中途析构时即执行到这里——
    // 而此刻主命令缓冲仍在录制、且已绑定本帧离屏 pass 创建并"待延迟销毁"的 framebuffer。
    // FlushAll() 会把它们立即销毁（HE_TRACE_FB 实测 delay=0 的同帧销毁），于是校验层报
    // "vkCmdBeginRenderPass(): ... command buffer ... was in an invalid state ...
    //  VkFramebuffer ... was destroyed"。
    //
    // 该队列由 VulkanDevice 拥有，`VulkanDevice::Shutdown()` 已在 vkDeviceWaitIdle 之后
    // 统一 FlushAll()，因此这里无需（也不应）代它清理。
    //
    // 另注：本析构里的 vkDeviceWaitIdle 对"每帧创建的临时命令列表"意味着每帧一次 GPU 停顿，
    // 属独立的性能问题，另行处理（不在本次修复范围）。

    // 【诊断】析构里是**立即销毁**（未走延迟队列）——若在校验层报"FB 被销毁"时命中这里，
    // 说明存在"命令列表析构早于命令缓冲完成"的生命周期问题。见 HE_TRACE_FB。
    if (std::getenv("HE_TRACE_FB")) {
        for (auto& fb : m_Framebuffers) {
            if (fb) HE_CORE_WARN("[FB] {:<20} handle={} frame={}", "destroy(dtor-now)", (void*)fb,
                                 m_VulkanDevice ? m_VulkanDevice->GetCurrentFrame() : 0);
        }
        if (m_CurrentOffscreenFB) {
            HE_CORE_WARN("[FB] {:<20} handle={} frame={}", "destroy(dtor-now)", (void*)m_CurrentOffscreenFB,
                         m_VulkanDevice ? m_VulkanDevice->GetCurrentFrame() : 0);
        }
    }
    for (auto& fb : m_Framebuffers) vkDestroyFramebuffer(m_Device, fb, nullptr);
    if (m_CurrentOffscreenFB) { vkDestroyFramebuffer(m_Device, m_CurrentOffscreenFB, nullptr); }
    if (m_LoadRenderPass) { vkDestroyRenderPass(m_Device, m_LoadRenderPass, nullptr); }
    if (m_DummyDepthView)   { vkDestroyImageView(m_Device, m_DummyDepthView, nullptr); }
    if (m_DummyDepthImage)  { vkDestroyImage(m_Device, m_DummyDepthImage, nullptr); }
    if (m_DummyDepthMemory) { vkFreeMemory(m_Device, m_DummyDepthMemory, nullptr); }
    if (m_SecondaryPool) {
        vkDestroyCommandPool(m_Device, m_SecondaryPool, nullptr);
    } else {
        for (u32 i = 0; i < kMaxFramesInFlight; ++i) {
            if (m_Fences[i])    vkDestroyFence(m_Device, m_Fences[i], nullptr);
            if (m_CmdPools[i])  vkDestroyCommandPool(m_Device, m_CmdPools[i], nullptr);
        }
    }
}

// ============================================================
// 辅助命令缓冲（Secondary CB）
// ============================================================

void VulkanCommandList::BeginSecondary(IRHIPipelineState* pso) {
    if (m_StreamMode) {
        // L4-3 skip: BeginSecondary is not yet representable in the command stream.
        return;
    }
    // 【MTCR】这里是**唯一**允许非拥有线程发起的录制入口：次级列表按设计由 JobSystem worker
    // 独占（每条列表自带 VkCommandPool 与 3 个 sec CB，同一时刻只有一条线程录它），故改用两级
    // 归属里的"录制者"断言 —— worker 必须在任务体开头构造 `rhi::SecondaryRecordScope` 才放行。
    // 提交侧（Submit / Present / AcquireNextImage / 主列表 Begin-End / 设备销毁）仍只有拥有线程，
    // 边界见 `RHI/ThreadAffinity.h` 文件头。
    HE_ASSERT_RECORD_THREAD();
    u32 idx = m_SecSlot % kMaxSecondaryCBs;

    auto* vkPSO = static_cast<VulkanPipelineState*>(pso);
    VkCommandBufferInheritanceInfo inheritInfo{};
    inheritInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO;
    inheritInfo.renderPass = vkPSO->GetRenderPass();
    inheritInfo.subpass = 0;
    inheritInfo.framebuffer = VK_NULL_HANDLE;

    VkCommandBufferBeginInfo beginInfo{};
    beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    beginInfo.flags = VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT
                    | VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    beginInfo.pInheritanceInfo = &inheritInfo;

    vkBeginCommandBuffer(m_SecCmdBuffers[idx], &beginInfo);
    m_CmdBuffers[m_FrameIndex] = m_SecCmdBuffers[idx];
    m_CurrentPipeline   = vkPSO->GetPipeline();
    m_CurrentLayout     = vkPSO->GetPipelineLayout();
    m_CurrentRenderPass = vkPSO->GetRenderPass();
    vkCmdBindPipeline(m_SecCmdBuffers[idx], VK_PIPELINE_BIND_POINT_GRAPHICS,
                      m_CurrentPipeline);
    m_SecActive = idx;
    m_IsRecording = true;
}

void VulkanCommandList::ExecuteSecondary(IRHICommandList* secondary) {
    if (m_StreamMode) {
        // L4-3：把"执行次级列表"记进流。次级列表本身由录制者线程真实录制（不进流模式），
        // 所以回放侧只需再次执行它即可。
        m_Stream.Enqueue(RHICommandType::ExecuteSecondary, RHICommandExecuteSecondary{ secondary });
        return;
    }
    auto* vkSec = static_cast<VulkanCommandList*>(secondary);
    vkCmdExecuteCommands(m_CmdBuffers[m_FrameIndex], 1,
                         &vkSec->m_SecCmdBuffers[vkSec->m_SecActive]);
}

// ============================================================
// UI 叠加（ImGui）
// ============================================================
void VulkanCommandList::DrawOverlay() {
    if (!m_VulkanDevice) return;
    if (m_StreamMode) {
        // 【A2】流模式：源列表此刻没有任何已开始录制的 VkCommandBuffer（render pass 也还在
        // 流里），唯一能画 UI 的时机是影子列表回放、且回放正处在同一个 render pass 内部。
        // 于是只记录一条无载荷命令，由回放侧调用上层的叠加记录器。
        // 模式 2（RHI 线程提交）下回放可能晚于上层下一帧的 ImGui::NewFrame，draw data 已失效，
        // 因此显式拒绝并给出一次明确日志，绝不静默画错或画到错误位置。
        if (m_VulkanDevice->HasSubmitRouter()) {
            static bool s_warnedOverlayThread = false;
            if (!s_warnedOverlayThread) {
                s_warnedOverlayThread = true;
                HE_CORE_WARN("Vulkan 命令流模式 + 多线程提交：UI 叠加需要回放时的 draw data，"
                             "而回放可能晚于下一帧的 ImGui::NewFrame ⇒ 本帧跳过 UI（其余画面正常）");
            }
            return;
        }
        m_Stream.Enqueue(RHICommandType::CmdDrawOverlay, u32{0});
        return;
    }
    m_VulkanDevice->InvokeOverlayRecorder(m_CmdBuffers[m_FrameIndex]);
}

// ============================================================
// Begin / End
// ============================================================

void VulkanCommandList::Begin() {
    // L4-3: replay lists run on the submit thread; normal lists on the render thread.
    if (m_IsReplayList) { HE_ASSERT_SUBMIT_THREAD(); } else { HE_ASSERT_RENDER_THREAD(); }
    if (m_StreamMode) {
        // 【L4-3】流模式：不 vkWaitForFences / 不 vkResetCommandPool / 不 vkBeginCommandBuffer。
        // 帧槽位与栅栏由执行侧（RHI 线程在 ExecuteSubmit 里新建的那条真实命令列表）负责。
        m_Stream.Reset();
        m_IsRecording = true;
        return;
    }
    // 等待当前帧槽位的 GPU 栅栏
    vkWaitForFences(m_Device, 1, &m_Fences[m_FrameIndex], VK_TRUE, UINT64_MAX);

    // 推进延迟销毁队列（fence 已等待，GPU 保证完成）。
    // AdvanceDeferredDestroy 内部有帧 ID 去重，多 CommandList 时只执行一次。
    if (m_VulkanDevice) {
        m_VulkanDevice->AdvanceFrame();
        m_VulkanDevice->AdvanceDeferredDestroy(m_VulkanDevice->GetCurrentFrame());
    }

    // 延迟销毁旧 Framebuffer — 与 BeginRenderPass 内重建保持一致
    if (m_FramebuffersNeedRebuild) {
        auto* queue = m_VulkanDevice ? &m_VulkanDevice->GetDeferredDestroy() : nullptr;
        for (VkFramebuffer fb : m_Framebuffers) {
            if (fb && queue) {
                VkDevice dev = m_Device;
                VulkanDevice* vd = m_VulkanDevice;
                const u64 enq = vd ? vd->GetCurrentFrame() : 0;
                queue->Enqueue([dev, fb, vd, enq]() {
                    // 【诊断】切换 FE 追踪：见 VulkanCommandList_RenderPass.cpp 顶部说明
                    if (std::getenv("HE_TRACE_FB")) {
                        HE_CORE_WARN("[FB] {:<20} handle={} enqueueFrame={} execFrame={} delay={}",
                                     "destroy(swap-rebuild)", (void*)fb, enq,
                                     vd ? vd->GetCurrentFrame() : 0,
                                     (vd ? vd->GetCurrentFrame() : 0) - enq);
                    }
                    vkDestroyFramebuffer(dev, fb, nullptr);
                });
            }
        }
        m_Framebuffers.clear();
    }

    vkResetCommandPool(m_Device, m_CmdPools[m_FrameIndex], 0);

    VkCommandBufferBeginInfo beginInfo{};
    beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    vkBeginCommandBuffer(m_CmdBuffers[m_FrameIndex], &beginInfo);
    m_IsRecording = true;
}

void VulkanCommandList::BeginLightweight() {
    HE_ASSERT_RENDER_THREAD();   // T0.1：轻量录制（一次性小上传）同样只允许在拥有线程
    // 仅开始录制，不推进帧计数器也不等待栅栏。
    // 用于 AsyncCompute 等内部临时命令列表，避免双 Begin 导致
    // AdvanceFrame 每帧调用两次 → 延迟销毁队列提前触发。
    vkResetCommandPool(m_Device, m_CmdPools[m_FrameIndex], 0);

    VkCommandBufferBeginInfo beginInfo{};
    beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    vkBeginCommandBuffer(m_CmdBuffers[m_FrameIndex], &beginInfo);
    m_IsRecording = true;
}

void VulkanCommandList::End() {
    if (m_StreamMode) {
        // 【L4-3】流模式：命令只是被 append 进 `m_Stream`，End 只标记录制结束；
        // 真正回放 + End 由 RHI 线程的 ExecuteSubmit 完成。
        m_IsRecording = false;
        return;
    }
    // 次级列表走 MTCR 的"录制者"断言（与 BeginSecondary 配对）；主列表仍是拥有线程独占。
    if (m_SecondaryPool) {
        HE_ASSERT_RECORD_THREAD();
        vkEndCommandBuffer(m_SecCmdBuffers[m_SecActive]);
        ++m_SecSlot;
    } else {
        // L4-3: replay lists run on the submit thread.
        if (m_IsReplayList) { HE_ASSERT_SUBMIT_THREAD(); } else { HE_ASSERT_RENDER_THREAD(); }
        vkEndCommandBuffer(m_CmdBuffers[m_FrameIndex]);
    }
    m_IsRecording = false;
}

// ============================================================
// 状态设置
// ============================================================

void VulkanCommandList::SetViewport(const Viewport& vp) {
    if (m_StreamMode) { m_Stream.Enqueue(RHICommandType::SetViewport, RHICommandSetViewport{ vp.x, vp.y, vp.width, vp.height, vp.minDepth, vp.maxDepth }); return; }
    VkViewport vkViewport{};
    vkViewport.x = vp.x;
    vkViewport.y = vp.y;
    vkViewport.width = vp.width;
    vkViewport.height = vp.height;
    vkViewport.minDepth = vp.minDepth;
    vkViewport.maxDepth = vp.maxDepth;
    vkCmdSetViewport(m_CmdBuffers[m_FrameIndex], 0, 1, &vkViewport);
}

// 【方案 A】Vulkan 的 NDC 的 y 向下 ⇒ 用负视口高度翻转 Y；D3D12 后端则用正高度、不翻。
void VulkanCommandList::SetFullscreenViewport(u32 width, u32 height) {
    const float w = static_cast<float>(width);
    const float h = static_cast<float>(height);
    SetViewport(Viewport{0.0f, h, w, -h, 0.0f, 1.0f});   // 负高度 = 翻转 Y
    SetScissor(ScissorRect{0, 0, width, height});
}

void VulkanCommandList::SetScissor(const ScissorRect& sc) {
    if (m_StreamMode) { m_Stream.Enqueue(RHICommandType::SetScissor, RHICommandSetScissor{ sc.x, sc.y, sc.width, sc.height }); return; }
    VkRect2D vkScissor{};
    vkScissor.offset = {sc.x, sc.y};
    vkScissor.extent = {sc.width, sc.height};
    vkCmdSetScissor(m_CmdBuffers[m_FrameIndex], 0, 1, &vkScissor);
}

void VulkanCommandList::SetSwapChain(IRHISwapChain* swapchain) {
    m_pSwapChain = static_cast<VulkanSwapChain*>(swapchain);

    // 用交换链的**实际**图像数（= max(kSwapchainImageCount, caps.minImageCount)）：
    // 原先写死 kSwapchainImageCount，若实际图像数更大，m_SwapchainViews 会少建视图，
    // 之后按 m_CurrentImage 索引时就越界。
    u32 count = m_pSwapChain->GetImageCount();
    m_SwapchainViews.resize(count);
    for (u32 i = 0; i < count; ++i)
        m_SwapchainViews[i] = m_pSwapChain->GetImageView(i);
    m_SwapchainExtent = {m_pSwapChain->GetWidth(), m_pSwapChain->GetHeight()};
    m_FramebuffersNeedRebuild = true;
}

void VulkanCommandList::SetPipeline(IRHIPipelineState* pso) {
    if (m_StreamMode) {
        // L4-3：只记录"要绑哪个 PSO"，真正的 vkCmdBindPipeline 由回放侧执行。
        // 但**本列表的状态也要同步更新**：后续的 BeginRenderPass 载荷要携带正确的 render pass，
        // 视图/布局/绑定点也依赖这些成员（否则会带出过期的 render pass，导致附件数不匹配）。
        auto* vkPsoStream = static_cast<VulkanPipelineState*>(pso);
        m_CurrentPipeline  = vkPsoStream->GetPipeline();
        m_CurrentLayout    = vkPsoStream->GetPipelineLayout();
        m_CurrentBindPoint = vkPsoStream->GetBindPoint();
        if (VkRenderPass rp = vkPsoStream->GetRenderPass()) m_CurrentRenderPass = rp;
        m_Stream.Enqueue(RHICommandType::SetPipeline, RHICommandSetPipeline{ pso });
        return;
    }
    auto* vkPso = static_cast<VulkanPipelineState*>(pso);
    m_CurrentPipeline   = vkPso->GetPipeline();
    if (m_IsReplayList) {
        // 回放侧逐条打印会淹没日志（每帧上千行）；只在需要追查回放顺序时才打开
        static const bool s_logReplay = (std::getenv("HE_L43_VERBOSE") != nullptr);
        if (s_logReplay) {
            HE_CORE_INFO("[L4-3] SetPipeline replay pso={} vkPipeline={} rp={}",
                         (void*)pso, (void*)m_CurrentPipeline, (void*)m_CurrentRenderPass);
        }
    }
    m_CurrentLayout     = vkPso->GetPipelineLayout();
    m_CurrentBindPoint  = vkPso->GetBindPoint();

    // 仅图形管线有有效的 VkRenderPass；Compute/RayTracing 管线返回 VK_NULL_HANDLE
    // 避免 Compute PSO 的 SetPipeline 将 m_CurrentRenderPass 重置为 NULL，
    // 导致后续 BeginRenderPass 因 "no render pass set" 而失败
    VkRenderPass rp = vkPso->GetRenderPass();
    if (rp != VK_NULL_HANDLE) {
        m_CurrentRenderPass = rp;
        m_FramebuffersNeedRebuild = true;  // 仅图形管线切换时需要重建 Framebuffer
    }


    if (m_IsRecording) {
        vkCmdBindPipeline(m_CmdBuffers[m_FrameIndex], m_CurrentBindPoint,
                         m_CurrentPipeline);
    }
}

void VulkanCommandList::SetVertexBuffer(IRHIBuffer* buffer, u32 binding) {
    if (m_StreamMode) {
        // L4-3 stream mode: record the binding; the replay list does not know about it otherwise.
        m_Stream.Enqueue(RHICommandType::SetVertexBuffer, RHICommandSetVertexBuffer{ buffer, binding, 0u });
        return;
    }
    auto* vkBuf = static_cast<VulkanBuffer*>(buffer);
    m_CurrentVB = vkBuf->GetHandle();
    m_VBBinding = binding;
}

void VulkanCommandList::SetIndexBuffer(IRHIBuffer* buffer, u32 offset) {
    if (m_StreamMode) {
        // L4-3 stream mode: index type (U16/U32) is inferred at replay time from the buffer size.
        m_Stream.Enqueue(RHICommandType::SetIndexBuffer, RHICommandSetIndexBuffer{ buffer, offset });
        return;
    }
    auto* vkBuf = static_cast<VulkanBuffer*>(buffer);
    m_CurrentIB = vkBuf->GetHandle();
    m_IBOffset  = offset;
    m_CurrentIndexType = (vkBuf->GetSize() >= 4) ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16;
}

// ============================================================
// Draw / Dispatch
// ============================================================

void VulkanCommandList::Draw(u32 vertexCount, u32 instanceCount,
                              u32 firstVertex, u32 firstInstance) {
    if (m_StreamMode) {
        // L4-3: record the draw only; bindings are replayed by the submit thread.
        m_Stream.Enqueue(RHICommandType::CmdDraw,
                         RHICommandDraw{ vertexCount, instanceCount, firstVertex, firstInstance });
        return;
    }
    EmitDrawLabel();  // 自动插入 DrawCall 级调试 marker（若已设置）
    if (m_CurrentVB) {
        VkDeviceSize offset = 0;
        vkCmdBindVertexBuffers(m_CmdBuffers[m_FrameIndex], m_VBBinding, 1, &m_CurrentVB, &offset);
    }
    vkCmdDraw(m_CmdBuffers[m_FrameIndex], vertexCount, instanceCount, firstVertex, firstInstance);
}

void VulkanCommandList::DrawIndexed(u32 indexCount, u32 instanceCount,
                                     u32 firstIndex, i32 vertexOffset, u32 firstInstance) {
    if (m_StreamMode) {
        // L4-3: in stream mode record the draw only; bindings are replayed by the submit thread.
        // 载荷已带起始实例，回放时原样传入
        m_Stream.Enqueue(RHICommandType::DrawIndexed,
                         RHICommandDrawIndexed{ indexCount, firstIndex, vertexOffset, instanceCount, firstInstance });
        return;
    }
    EmitDrawLabel();  // 自动插入 DrawCall 级调试 marker（若已设置）
    if (m_CurrentIB)
        vkCmdBindIndexBuffer(m_CmdBuffers[m_FrameIndex], m_CurrentIB, m_IBOffset, m_CurrentIndexType);
    if (m_CurrentVB) {
        VkDeviceSize offset = 0;
        vkCmdBindVertexBuffers(m_CmdBuffers[m_FrameIndex], m_VBBinding, 1, &m_CurrentVB, &offset);
    }
    vkCmdDrawIndexed(m_CmdBuffers[m_FrameIndex], indexCount, instanceCount,
                     firstIndex, vertexOffset, firstInstance);
}

void VulkanCommandList::DrawIndexedIndirect(rhi::IRHIBuffer* buffer, u64 offset,
                                             u32 drawCount, u32 stride) {
    if (m_StreamMode) {
        // L4-3：间接绘制进流（缓冲句柄 + 偏移/数量/步长都是纯数据）。
        m_Stream.Enqueue(RHICommandType::CmdDrawIndexedIndirect,
                         RHICommandDrawIndexedIndirect{ buffer, offset, drawCount, stride });
        return;
    }
    EmitDrawLabel();  // 自动插入 DrawCall 级调试 marker（若已设置）
    auto* vkBuf = static_cast<VulkanBuffer*>(buffer);
    // 索引/顶点缓冲绑定：SetVertexBuffer / SetIndexBuffer 只记录，绑定在绘制时下发（与 DrawIndexed 一致）。
    // 此前这里漏了，间接绘制用的是上一次绘制留下的缓冲（实测逐实例剔除后的实例化网格画成别的网格的尖刺）
    if (m_CurrentIB)
        vkCmdBindIndexBuffer(m_CmdBuffers[m_FrameIndex], m_CurrentIB, m_IBOffset, m_CurrentIndexType);
    if (m_CurrentVB) {
        VkDeviceSize vbOffset = 0;
        vkCmdBindVertexBuffers(m_CmdBuffers[m_FrameIndex], m_VBBinding, 1, &m_CurrentVB, &vbOffset);
    }
    vkCmdDrawIndexedIndirect(m_CmdBuffers[m_FrameIndex], vkBuf->GetHandle(),
                              (VkDeviceSize)offset, drawCount, stride);
}

// 带 GPU 侧计数的间接绘制（§14.8 任务 3 的绘制端）
//
// 与 DrawIndexedIndirect 的差异只有一处：绘制条数由 countBuffer 的 u32 值决定，
// maxDrawCount 退化为「命令缓冲容量上限」。两个缓冲都必须带 INDIRECT_BUFFER usage。
void VulkanCommandList::DrawIndexedIndirectCount(rhi::IRHIBuffer* buffer, u64 offset,
                                                  rhi::IRHIBuffer* countBuffer, u64 countOffset,
                                                  u32 maxDrawCount, u32 stride) {
    if (m_StreamMode) {
        // L4-3：GPU 计数间接绘制进流（缓冲句柄 + 偏移/上限/步长均为纯数据）。
        m_Stream.Enqueue(RHICommandType::CmdDrawIndexedIndirectCount,
                         RHICommandDrawIndexedIndirectCount{ buffer, countBuffer, offset, countOffset, maxDrawCount, stride });
        return;
    }
    EmitDrawLabel();  // 自动插入 DrawCall 级调试 marker（若已设置）

    // 设备未启用 drawIndirectCount 时直接跳过：此时调用 vkCmdDrawIndexedIndirectCount
    // 属于「使用了未启用的特性」，校验层会报错、驱动行为未定义 —— 宁可少画也不崩。
    if (m_VulkanDevice && !m_VulkanDevice->SupportsDrawIndirectCount()) {
        HE_CORE_WARN("DrawIndexedIndirectCount: 设备未启用 drawIndirectCount 特性，本次绘制已跳过");
        return;
    }
    if (!buffer || !countBuffer) {
        HE_CORE_WARN("DrawIndexedIndirectCount: 间接命令缓冲或计数缓冲为空，本次绘制已跳过");
        return;
    }

    auto* vkBuf   = static_cast<VulkanBuffer*>(buffer);
    auto* vkCount = static_cast<VulkanBuffer*>(countBuffer);

    // 索引/顶点缓冲绑定：与 DrawIndexed 一致。间接命令里的 firstIndex/vertexOffset 仍会
    // 去索引当前绑定的缓冲，因此不能像 DrawIndexedIndirect 那样依赖调用方"碰巧绑过"。
    if (m_CurrentIB)
        vkCmdBindIndexBuffer(m_CmdBuffers[m_FrameIndex], m_CurrentIB, m_IBOffset, m_CurrentIndexType);
    if (m_CurrentVB) {
        VkDeviceSize vbOffset = 0;
        vkCmdBindVertexBuffers(m_CmdBuffers[m_FrameIndex], m_VBBinding, 1, &m_CurrentVB, &vbOffset);
    }

    vkCmdDrawIndexedIndirectCount(m_CmdBuffers[m_FrameIndex], vkBuf->GetHandle(),
                                   (VkDeviceSize)offset, vkCount->GetHandle(),
                                   (VkDeviceSize)countOffset, maxDrawCount, stride);
}

// ============================================================
// ExecuteGeneratedCommands — DGC 执行入口
// ============================================================
void VulkanCommandList::ExecuteGeneratedCommands(const DGCExecuteDesc& desc) {
    if (m_StreamMode) {
        // L4-3 skip: ExecuteGeneratedCommands is not yet representable in the command stream.
        return;
    }
    EmitDrawLabel();  // 自动插入 DrawCall 级调试 marker（若已设置）
    if (!m_VulkanDevice || !m_VulkanDevice->GetCaps().supportsDGC) {
        HE_CORE_WARN("ExecuteGeneratedCommands: 设备不支持 DGC");
        return;
    }

    VkCommandBuffer cb = m_CmdBuffers[m_FrameIndex];
    const auto& dgcFuncs = m_VulkanDevice->GetDGCFuncs();

    VkIndirectCommandsLayoutEXT layout =
        reinterpret_cast<VkIndirectCommandsLayoutEXT>(desc.indirectCommandsLayout);
    VkIndirectExecutionSetEXT executionSet =
        reinterpret_cast<VkIndirectExecutionSetEXT>(desc.indirectExecutionSet);

    VkGeneratedCommandsInfoEXT genInfo{};
    genInfo.sType              = VK_STRUCTURE_TYPE_GENERATED_COMMANDS_INFO_EXT;
    genInfo.shaderStages       = VK_SHADER_STAGE_VERTEX_BIT
                                 | VK_SHADER_STAGE_FRAGMENT_BIT;
    genInfo.indirectExecutionSet   = executionSet;
    genInfo.indirectCommandsLayout = layout;
    genInfo.indirectAddress        = desc.sequencesBufferAddr;
    genInfo.indirectAddressSize    = desc.maxSequenceCount * kDGCDrawIndexedIndirectStride;
    genInfo.preprocessAddress      = desc.preprocessBufferAddr;
    genInfo.preprocessSize         = desc.preprocessBufferSize;
    genInfo.maxSequenceCount       = desc.maxSequenceCount;
    genInfo.sequenceCountAddress   = desc.sequenceCountAddr;
    genInfo.maxDrawCount           = desc.maxDrawCount;

    dgcFuncs.vkCmdExecuteGeneratedCommandsEXT(cb, VK_FALSE, &genInfo);
}

void VulkanCommandList::SetPushConstants(u32 offset, u32 size, const void* data) {
    if (m_StreamMode) {
        // L4-3: the caller's data may live on the render thread's stack, so copy it into the stream arena.
        RHICommandSetPushConstants pc{};
        pc.size   = size;
        pc.offset = offset;   // 回放时按原偏移写入
        if (size != 0u && data) {
            void* dst = m_Stream.AllocArena(size, 16);
            std::memcpy(dst, data, size);
            pc.arenaOffset = m_Stream.ArenaOffsetOf(dst);
        }
        m_Stream.Enqueue(RHICommandType::SetPushConstants, pc);
        return;
    }
    VkShaderStageFlags stage;
    if (m_CurrentBindPoint == VK_PIPELINE_BIND_POINT_COMPUTE) {
        stage = VK_SHADER_STAGE_COMPUTE_BIT;
    } else if (m_CurrentBindPoint == VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR) {
        stage = VK_SHADER_STAGE_RAYGEN_BIT_KHR
              | VK_SHADER_STAGE_MISS_BIT_KHR
              | VK_SHADER_STAGE_CLOSEST_HIT_BIT_KHR
              | VK_SHADER_STAGE_ANY_HIT_BIT_KHR
              | VK_SHADER_STAGE_CALLABLE_BIT_KHR;
    } else {
        // 【§14.8 任务 22】图形管线一律带上 **Mesh / Task** 位。
        // 【为什么必须带】`push constant` 的可见阶段由这里给出的 stageFlags 决定；而任务 22 的
        //   硬光栅是**图形管线里的 mesh 着色器**，它自己要读 push constant（阈值 / vpRows /
        //   meshMaxExtent / materialCount）。若这里只发 VS|FS，mesh 阶段就读不到任何 push
        //   constant（校验层会直接报 vkCmdPushConstants 的 stageFlags 与静态使用不匹配）。
        // 【为什么改这里而不是给 mesh 单独开一条分支】Vulkan 要求发出去的 stageFlags 是
        //   **管线布局 stageFlags 的子集**，所以唯一稳的写法是"布局与发送用同一份并集"：
        //   `VulkanPipeline.cpp` 里传统分支与 mesh 分支的 push range 都拓宽到同一份并集
        //   （多声明一个阶段只是"允许"，不影响任何既有行为），这里也就照同一份并集发。
        stage = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT
              | VK_SHADER_STAGE_MESH_BIT_EXT | VK_SHADER_STAGE_TASK_BIT_EXT;
    }
    vkCmdPushConstants(m_CmdBuffers[m_FrameIndex], m_CurrentLayout,
                      stage, offset, size, data);
}

void VulkanCommandList::Dispatch(u32 groupCountX, u32 groupCountY, u32 groupCountZ) {
    if (m_StreamMode) {
        // L4-3：计算分派进流（此前的"破帧"很可能是读回为零造成的假象，现已修复）。
        m_Stream.Enqueue(RHICommandType::CmdDispatch, RHICommandDispatch{ groupCountX, groupCountY, groupCountZ, 0u });
        return;
    }
    EmitDrawLabel();  // 自动插入 DrawCall 级调试 marker（若已设置）
    // 【空缓冲保护】某些执行路径（例如帧图内部的 compute pass）拿到的命令列表可能
    // 还没 Begin 过，此时 m_CmdBuffers[frameIndex] 是 VK_NULL_HANDLE。
    // 直接 vkCmdDispatch(null) 会让驱动读 [0 + 0x3c] 崩溃（真机 Mali 实测 SIGSEGV）。
    // 这里跳过并只告警一次：把"少一个 pass"降级成可见问题，而不是闪退。
    if (m_CmdBuffers[m_FrameIndex] == VK_NULL_HANDLE) {
        static bool s_warnedNullDispatch = false;
        if (!s_warnedNullDispatch) {
            s_warnedNullDispatch = true;
            HE_CORE_WARN("[Vulkan] Dispatch 被跳过：命令缓冲为空（frameIndex={}, stream={}）",
                         m_FrameIndex, m_StreamMode ? 1 : 0);
        }
        return;
    }
    vkCmdDispatch(m_CmdBuffers[m_FrameIndex], groupCountX, groupCountY, groupCountZ);
}

void VulkanCommandList::DispatchIndirect(IRHIBuffer* buffer, u64 offset) {
    if (m_StreamMode) {
        m_Stream.Enqueue(RHICommandType::CmdDispatchIndirect, RHICommandDispatchIndirect{ buffer, offset });
        return;
    }
    EmitDrawLabel();  // 自动插入 DrawCall 级调试 marker（若已设置）
    auto* vkBuf = static_cast<VulkanBuffer*>(buffer);
    vkCmdDispatchIndirect(m_CmdBuffers[m_FrameIndex], vkBuf->GetHandle(), offset);
}

void VulkanCommandList::BindDescriptorSet(u32 setIndex, DescriptorSetHandle setHandle) {
    if (m_StreamMode) {
        // L4-3：记录 set 索引 + 句柄；回放侧再解析成 VkDescriptorSet 并绑定。
        m_Stream.Enqueue(RHICommandType::SetDescriptorSet,
                         RHICommandSetDescriptorSet{ setIndex, 0u, static_cast<u64>(setHandle) });
        return;
    }
    if (!m_VulkanDevice) return;
    VkDescriptorSet ds = m_VulkanDevice->ResolveDescriptorSet(setHandle);
    if (ds == VK_NULL_HANDLE) return;
    vkCmdBindDescriptorSets(m_CmdBuffers[m_FrameIndex], m_CurrentBindPoint,
                            m_CurrentLayout, setIndex, 1, &ds, 0, nullptr);
}

// ── GPU Timestamp Query ──
void VulkanCommandList::WriteTimestamp(IRHIQueryPool* pool, u32 queryIndex) {
    if (m_StreamMode) {
        // L4-3（有意不接入）：时间戳属于 profiling，流模式下整体关闭。
        return;
    }
    auto* vkPool = static_cast<VulkanQueryPool*>(pool);
    vkCmdWriteTimestamp(m_CmdBuffers[m_FrameIndex],
        VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, vkPool->GetHandle(), queryIndex);
}

void VulkanCommandList::ResetQueryPool(IRHIQueryPool* pool) {
    if (m_StreamMode) {
        // L4-3（有意不接入）：同 BeginQuery。
        return;
    }
    auto* vkPool = static_cast<VulkanQueryPool*>(pool);
    vkCmdResetQueryPool(m_CmdBuffers[m_FrameIndex], vkPool->GetHandle(), 0, vkPool->GetQueryCount());
}

// 每个查询的结果个数：管线统计池选了 6 个计数器（见 VulkanQueryPool），时间戳为 1 个
static u32 QueryValueCount(const IRHIQueryPool* pool) {
    return (pool && pool->GetQueryType() == QueryType::PipelineStatistics) ? 6u : 1u;
}

void VulkanCommandList::GetQueryResults(IRHIQueryPool* pool, u32 first, u32 count, u64* data) {
    const u32 per = QueryValueCount(pool);   // count 是查询个数，每个查询写 per 个 u64
    if (m_StreamMode) {
        // L4-3: queries are never recorded in stream mode; VK_QUERY_RESULT_WAIT_BIT would block forever.
        if (data) std::memset(data, 0, sizeof(u64) * per * count);
        return;
    }
    auto* vkPool = static_cast<VulkanQueryPool*>(pool);
    vkGetQueryPoolResults(m_Device, vkPool->GetHandle(), first, count,
        sizeof(u64) * per * count, data, sizeof(u64) * per,
        VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
}

bool VulkanCommandList::TryGetQueryResults(IRHIQueryPool* pool, u32 first, u32 count, u64* data) {
    if (m_StreamMode) { return false; }   // L4-3: same as GetQueryResults
    auto* vkPool = static_cast<VulkanQueryPool*>(pool);
    if (!data || count == 0) return false;
    // WITH_AVAILABILITY：每个查询返回 (per 个结果, 是否可用)；**不等待**
    const u32 per    = QueryValueCount(pool);
    const u32 stride = per + 1;
    std::vector<u64> raw(size_t(count) * stride, 0);
    vkGetQueryPoolResults(m_Device, vkPool->GetHandle(), first, count,
        sizeof(u64) * stride * count, raw.data(), sizeof(u64) * stride,
        VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
    bool allAvailable = true;
    for (u32 i = 0; i < count; ++i) {
        for (u32 j = 0; j < per; ++j) data[size_t(i) * per + j] = raw[size_t(i) * stride + j];
        if (raw[size_t(i) * stride + per] == 0) allAvailable = false;
    }
    return allAvailable;
}

// ── GPU 通用查询（BeginQuery / EndQuery）──
void VulkanCommandList::BeginQuery(IRHIQueryPool* pool, u32 queryIndex) {
    if (m_StreamMode) {
        // L4-3（有意不接入）：查询类命令在流模式下不录制 —— profiling 在流模式关闭，
        // 且 GetQueryResults/TryGetQueryResults 已短路返回，接入只会增加无用的命令。
        return;
    }
    auto* vkPool = static_cast<VulkanQueryPool*>(pool);
    vkCmdBeginQuery(m_CmdBuffers[m_FrameIndex], vkPool->GetHandle(), queryIndex, 0);
}

void VulkanCommandList::EndQuery(IRHIQueryPool* pool, u32 queryIndex) {
    if (m_StreamMode) {
        // L4-3（有意不接入）：同 BeginQuery。
        return;
    }
    auto* vkPool = static_cast<VulkanQueryPool*>(pool);
    vkCmdEndQuery(m_CmdBuffers[m_FrameIndex], vkPool->GetHandle(), queryIndex);
}

// ── Debug Label（VK_EXT_debug_utils 调试标签）──
void VulkanCommandList::BeginDebugLabel(const char* name, const float color[4]) {
    // 【L4-3】流模式：标签也进流，由影子列表在回放时下发。此前直接对未开始录制的
    // 命令缓冲调用 vkCmdBeginDebugUtilsLabelEXT（每个 pass 一次，校验层会持续报错）。
    if (m_StreamMode) {
        RHICommandSetDebugLabel l{};
        if (name) std::strncpy(l.text, name, sizeof(l.text) - 1);
        m_Stream.Enqueue(RHICommandType::CmdBeginDebugLabel, l);
        return;
    }
    // 记录当前 Pass 标签（即使设备没有 debug-utils 扩展也记录，供 HE_TRACE_BARRIERS 用）
    if (name) {
        std::snprintf(m_CurrentPassLabel, kPassLabelMaxLen, "%s", name);
    } else {
        m_CurrentPassLabel[0] = '\0';
    }
    if (!m_VulkanDevice) return;
    auto fn = m_VulkanDevice->GetCmdBeginDebugLabelFn();
    if (!fn) return;

    VkDebugUtilsLabelEXT label{};
    label.sType      = VK_STRUCTURE_TYPE_DEBUG_UTILS_LABEL_EXT;
    label.pLabelName = name;
    if (color) {
        label.color[0] = color[0];
        label.color[1] = color[1];
        label.color[2] = color[2];
        label.color[3] = color[3];
    } else {
        // 默认蓝色：便于在 RenderDoc 中区分不同 Pass
        label.color[0] = 0.3f;
        label.color[1] = 0.5f;
        label.color[2] = 0.9f;
        label.color[3] = 1.0f;
    }
    fn(m_CmdBuffers[m_FrameIndex], &label);
}

void VulkanCommandList::EndDebugLabel() {
    // 【L4-3】流模式：与 BeginDebugLabel 成对进流，回放侧配对下发
    if (m_StreamMode) {
        m_Stream.Enqueue(RHICommandType::CmdEndDebugLabel, u32{0});
        return;
    }
    if (!m_VulkanDevice) return;
    auto fn = m_VulkanDevice->GetCmdEndDebugLabelFn();
    if (fn) fn(m_CmdBuffers[m_FrameIndex]);
}

void VulkanCommandList::InsertDebugLabel(const char* name, const float color[4]) {
    // 【L4-3】流模式：逐绘制标记进流（回放时插入到影子列表）
    if (m_StreamMode) {
        RHICommandSetDebugLabel l{};
        if (name) std::strncpy(l.text, name, sizeof(l.text) - 1);
        m_Stream.Enqueue(RHICommandType::CmdInsertDebugLabel, l);
        return;
    }
    if (!m_VulkanDevice) return;
    auto fn = m_VulkanDevice->GetCmdInsertDebugLabelFn();
    if (!fn) return;

    VkDebugUtilsLabelEXT label{};
    label.sType      = VK_STRUCTURE_TYPE_DEBUG_UTILS_LABEL_EXT;
    label.pLabelName = name;
    if (color) {
        label.color[0] = color[0];
        label.color[1] = color[1];
        label.color[2] = color[2];
        label.color[3] = color[3];
    }
    fn(m_CmdBuffers[m_FrameIndex], &label);
}

// ── DrawCall 级 Debug Marker（状态式，一次性语义）──
void VulkanCommandList::SetDrawDebugLabel(const char* name, const float color[4]) {
    // 空标签视为清除，避免残留到下一个 Draw
    if (!name || !name[0]) { m_DrawLabelSet = false; return; }
    strncpy(m_DrawLabel, name, kDrawLabelMaxLen - 1);
    m_DrawLabel[kDrawLabelMaxLen - 1] = '\0';  // 截断保护
    if (color) {
        m_DrawLabelColor[0] = color[0];
        m_DrawLabelColor[1] = color[1];
        m_DrawLabelColor[2] = color[2];
        m_DrawLabelColor[3] = color[3];
    }
    m_DrawLabelSet = true;
}

void VulkanCommandList::ClearDrawDebugLabel() {
    m_DrawLabelSet = false;
}

void VulkanCommandList::EmitDrawLabel() {
    // 一次性语义：插入后自动清除，防止跨 Pass 泄漏脏标签
    if (!m_DrawLabelSet) return;
    m_DrawLabelSet = false;
    if (cvDrawMarker.Get())
        InsertDebugLabel(m_DrawLabel, m_DrawLabelColor);
}

// ============================================================
// Copy
// ============================================================

void VulkanCommandList::CopyBuffer(IRHIBuffer* src, IRHIBuffer* dst,
                                    u64 size, u64 srcOffset, u64 dstOffset) {
    if (m_StreamMode) {
        m_Stream.Enqueue(RHICommandType::CmdCopyBuffer,
                         RHICommandCopyBuffer{ src, dst, size, srcOffset, dstOffset });
        return;
    }
    auto* vkSrc = static_cast<VulkanBuffer*>(src);
    auto* vkDst = static_cast<VulkanBuffer*>(dst);

    VkBufferCopy region{};
    region.srcOffset = srcOffset;
    region.dstOffset = dstOffset;
    region.size      = size;

    vkCmdCopyBuffer(m_CmdBuffers[m_FrameIndex], vkSrc->GetHandle(), vkDst->GetHandle(), 1, &region);
}

void VulkanCommandList::CopyTextureToTexture(IRHITexture* src, IRHITexture* dst) {
    if (m_StreamMode) {
        m_Stream.Enqueue(RHICommandType::CmdCopyTextureToTexture,
                         RHICommandCopyTextureToTexture{ src, dst });
        return;
    }
    auto* vkSrc = static_cast<VulkanTexture*>(src);
    auto* vkDst = static_cast<VulkanTexture*>(dst);
    // 拷贝目标被写入确定内容：登记为"已写入"（供「采样了从未写入的纹理」检测使用，§9.2-S）
    MarkViewWritten(vkDst->GetNativeHandle());
    u32 w = vkSrc->GetWidth(), h = vkSrc->GetHeight();

    VkImageMemoryBarrier preBarriers[2]{};
    preBarriers[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    preBarriers[0].srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
    preBarriers[0].dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    preBarriers[0].oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    preBarriers[0].newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    preBarriers[0].image = vkSrc->GetImage();
    preBarriers[0].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

    preBarriers[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    preBarriers[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    preBarriers[1].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    preBarriers[1].newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    preBarriers[1].image = vkDst->GetImage();
    preBarriers[1].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

    vkCmdPipelineBarrier(m_CmdBuffers[m_FrameIndex],
        VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
        0, 0, nullptr, 0, nullptr, 2, preBarriers);

    VkImageCopy region{};
    region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.extent = {w, h, 1};
    vkCmdCopyImage(m_CmdBuffers[m_FrameIndex],
        vkSrc->GetImage(), VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        vkDst->GetImage(), VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

    VkImageMemoryBarrier postBarriers[2]{};
    postBarriers[0].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    postBarriers[0].srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    postBarriers[0].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    postBarriers[0].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    postBarriers[0].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    postBarriers[0].image = vkSrc->GetImage();
    postBarriers[0].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

    postBarriers[1].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    postBarriers[1].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    postBarriers[1].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    postBarriers[1].oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    postBarriers[1].newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    postBarriers[1].image = vkDst->GetImage();
    postBarriers[1].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

    vkCmdPipelineBarrier(m_CmdBuffers[m_FrameIndex],
        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
        0, 0, nullptr, 0, nullptr, 2, postBarriers);
}

// ============================================================
// CopyTextureToBuffer — 纹理 → 缓冲 读回
//
// 供"结果校验"类功能使用（例如 GI 白炉测试要读回指定像素亮度做数值断言）。
// 布局流程：当前真实布局 → TRANSFER_SRC → 拷贝 → 还原为 SHADER_READ_ONLY。
// 当前布局优先取追踪器记录（跨帧持久纹理的真实布局），没记录过才按"被采样"假设。
// ============================================================
void VulkanCommandList::CopyTextureToBuffer(IRHITexture* src, IRHIBuffer* dst,
                                            u32 x, u32 y, u32 width, u32 height,
                                            u64 bufferOffset) {
    if (m_StreamMode) {
        // L4-3：转储读回依赖这个拷贝，必须进流（否则读回缓冲区恒为零）。
        m_Stream.Enqueue(RHICommandType::CmdCopyTextureToBuffer,
                         RHICommandCopyTextureToBuffer{ src, dst, x, y, width, height, 0u, bufferOffset });
        return;
    }
    if (!src || !dst) return;
    auto* vkTex = static_cast<VulkanTexture*>(src);
    auto* vkBuf = static_cast<VulkanBuffer*>(dst);
    if (!vkTex->GetImage()) return;

    const u32 w = (width  == 0) ? vkTex->GetWidth()  : width;
    const u32 h = (height == 0) ? vkTex->GetHeight() : height;

    void* view = reinterpret_cast<void*>(vkTex->GetImageView());

    // 源纹理当前布局：优先用追踪到的真实布局
    VkImageLayout oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    rhi::ResourceState tracked;
    if (QueryTrackedTextureLayout(view, tracked)) {
        VkImageLayout mapped = ToVkImageLayout(tracked);
        if (mapped != VK_IMAGE_LAYOUT_UNDEFINED) oldLayout = mapped;
    }

    VkImageMemoryBarrier pre{};
    pre.sType               = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    pre.srcAccessMask       = VK_ACCESS_MEMORY_READ_BIT;
    pre.dstAccessMask       = VK_ACCESS_TRANSFER_READ_BIT;
    pre.oldLayout           = oldLayout;
    pre.newLayout           = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    pre.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    pre.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    pre.image               = vkTex->GetImage();
    pre.subresourceRange    = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };

    vkCmdPipelineBarrier(m_CmdBuffers[m_FrameIndex],
        VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
        0, 0, nullptr, 0, nullptr, 1, &pre);

    VkBufferImageCopy region{};
    region.bufferOffset      = bufferOffset;
    region.bufferRowLength   = 0;   // 0 = 紧凑排布（行距 = imageExtent.width × 纹素字节数）
    region.bufferImageHeight = 0;
    region.imageSubresource  = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
    region.imageOffset       = { static_cast<int32_t>(x), static_cast<int32_t>(y), 0 };
    region.imageExtent       = { w, h, 1 };

    vkCmdCopyImageToBuffer(m_CmdBuffers[m_FrameIndex], vkTex->GetImage(),
                           VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, vkBuf->GetHandle(), 1, &region);

    // 还原为可采样布局，并同步追踪器（后续 pass 采样/再次读回都依赖它）
    VkImageMemoryBarrier post = pre;
    post.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    post.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    post.oldLayout     = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    post.newLayout     = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    vkCmdPipelineBarrier(m_CmdBuffers[m_FrameIndex],
        VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
        0, 0, nullptr, 0, nullptr, 1, &post);

    TrackTextureLayout(view, rhi::ResourceState::ShaderResource);
}

// ============================================================
// ClearDepthStencil — 清除深度/模板纹理
// 布局流程：UNDEFINED → TRANSFER_DST（写入确定值）→ DEPTH_STENCIL_ATTACHMENT
// 供粒子 Pass 等需要每帧重置深度附件内容的场景使用
// ============================================================
void VulkanCommandList::ClearDepthStencil(IRHITexture* texture, float depth) {
    if (m_StreamMode) {
        m_Stream.Enqueue(RHICommandType::CmdClearDepthStencil,
                         RHICommandClearDepthStencil{ texture, depth, 0u });
        return;
    }
    if (!texture) return;
    auto* vkTex = static_cast<VulkanTexture*>(texture);
    VkImage image = vkTex->GetImage();
    if (!image) return;

    // 清除即写入确定值：登记为"已写入"（供「采样了从未写入的纹理」检测使用，§9.2-S）
    MarkViewWritten(vkTex->GetNativeHandle());

    VkCommandBuffer cb = m_CmdBuffers[m_FrameIndex];

    // ── 1. Undefined → TransferDst（丢弃旧内容，准备写入确定值）──
    VkImageMemoryBarrier preBarrier{};
    preBarrier.sType               = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    preBarrier.srcAccessMask       = 0;
    preBarrier.dstAccessMask       = VK_ACCESS_TRANSFER_WRITE_BIT;
    preBarrier.oldLayout           = VK_IMAGE_LAYOUT_UNDEFINED;
    preBarrier.newLayout           = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    preBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    preBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    preBarrier.image               = image;
    preBarrier.subresourceRange    = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0, 0, nullptr, 0, nullptr, 1, &preBarrier);

    // ── 2. 清除深度（默认远平面 1.0，保证所有粒子通过深度测试）──
    VkClearDepthStencilValue dsv{};
    dsv.depth   = depth;
    dsv.stencil = 0;
    vkCmdClearDepthStencilImage(cb, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                &dsv, 1, &preBarrier.subresourceRange);

    // ── 3. TransferDst → DepthStencilAttachment（供后续渲染 Pass 深度测试）──
    VkImageMemoryBarrier postBarrier{};
    postBarrier.sType               = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    postBarrier.srcAccessMask       = VK_ACCESS_TRANSFER_WRITE_BIT;
    postBarrier.dstAccessMask       = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT
                                    | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    postBarrier.oldLayout           = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    postBarrier.newLayout           = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    postBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    postBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    postBarrier.image               = image;
    postBarrier.subresourceRange    = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                         0, 0, nullptr, 0, nullptr, 1, &postBarrier);

    // ── 4. 同步布局追踪器 ──
    // 上面两步转换不经过 PipelineBarrier，追踪器不知道这张图已经停在 DEPTH_STENCIL_ATTACHMENT。
    // 不同步的后果（B1 实测，05 开粒子）：紧随其后的 BeginOffscreenPass 会调
    // EnsureDepthAttachmentLayout，它按"追踪器记的上帧状态 = DepthStencilRead"发一条
    // oldLayout=DEPTH_STENCIL_READ_ONLY 的屏障，而图的**真实**布局是 ATTACHMENT ⇒
    // VUID-VkImageMemoryBarrier-oldLayout-01197 + VUID-vkCmdBeginRenderPass-initialLayout-00895。
    TrackTextureLayout(reinterpret_cast<void*>(vkTex->GetImageView()),
                       rhi::ResourceState::DepthStencilWrite);
}

// ============================================================
// Pipeline Barrier
// ============================================================

void VulkanCommandList::PipelineBarrier(
    PipelineStage srcStage, PipelineStage dstStage,
    ResourceState srcState, ResourceState dstState)
{
    if (m_StreamMode) {
        // L4-3: record the barrier; the replay list issues the real vkCmdPipelineBarrier.
        m_Stream.Enqueue(RHICommandType::CmdPipelineBarrier,
                         RHICommandPipelineBarrier{ static_cast<u32>(srcStage), static_cast<u32>(dstStage),
                                                    static_cast<u32>(srcState), static_cast<u32>(dstState) });
        return;
    }
    VkMemoryBarrier memoryBarrier{};
    memoryBarrier.sType         = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    memoryBarrier.srcAccessMask = ToVkAccessFlags(srcState);
    memoryBarrier.dstAccessMask = ToVkAccessFlags(dstState);
    // 目标阶段含间接参数读取时补全访问位：调用方常写「→ DrawIndirect | VertexShader，状态 ShaderResource」，
    // 只有 SHADER_READ 时间接命令的读取不在内存依赖内。实测（Intel Arc，参数缓冲在主机可见内存、由计算
    // 着色器原子累加）只补 INDIRECT_COMMAND_READ 仍会读到清零后的实例数，补上 MEMORY_WRITE / MEMORY_READ 才稳定
    if (u32(dstStage) & u32(PipelineStage::DrawIndirect)) {
        memoryBarrier.srcAccessMask |= VK_ACCESS_MEMORY_WRITE_BIT;
        memoryBarrier.dstAccessMask |= VK_ACCESS_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_MEMORY_READ_BIT;
    }

    vkCmdPipelineBarrier(m_CmdBuffers[m_FrameIndex],
        ToVkPipelineStageFlags(srcStage), ToVkPipelineStageFlags(dstStage),
        0, 1, &memoryBarrier, 0, nullptr, 0, nullptr);
}

void VulkanCommandList::PipelineBarrier(
    PipelineStage srcStage, PipelineStage dstStage,
    ResourceState srcState, ResourceState dstState,
    IRHITexture* texture)
{
    // 【L4-3】流模式：带纹理的屏障此前**没有**进流分支 —— 录制期直接对一条尚未
    // vkBeginCommandBuffer 的命令缓冲下发 vkCmdPipelineBarrier，既触发校验错误，
    // 又让回放侧完全收不到布局转换（图像停留在旧布局，绘制/呈现读到未定义内容，
    // 表现为抓帧全黑）。现在把「纹理 + 四个状态字段」编码进流，由影子列表回放时
    // 走下面同一段逻辑（含布局追踪器纠偏），语义与直接录制完全一致。
    if (m_StreamMode) {
        m_Stream.Enqueue(RHICommandType::CmdPipelineBarrierTexture,
                         RHICommandPipelineBarrierTexture{
                             texture, static_cast<u32>(srcStage), static_cast<u32>(dstStage),
                             static_cast<u32>(srcState), static_cast<u32>(dstState) });
        return;
    }
    if (!texture) return;
    auto* vkTex = static_cast<VulkanTexture*>(texture);

    // 根据纹理格式确定正确的深度/颜色 layout 和 aspect
    Format fmt = vkTex->GetFormat();
    bool isDepth = (fmt == Format::D32_FLOAT || fmt == Format::D24_UNORM_S8_UINT ||
                    fmt == Format::D16_UNORM || fmt == Format::D32_FLOAT_S8_UINT);
    VkImageAspectFlags aspect = isDepth ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT;

    VkImageMemoryBarrier imageBarrier{};
    imageBarrier.sType               = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    imageBarrier.srcAccessMask       = ToVkAccessFlags(srcState);
    imageBarrier.dstAccessMask       = ToVkAccessFlags(dstState);
    imageBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    imageBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    imageBarrier.image = vkTex->GetImage();

    // 深度纹理不能使用颜色类 layout，需替换为深度对应 layout
    //
    // 实测背景（VUID-vkCmdBeginRenderPass-initialLayout-00900）：
    // 引擎里采样深度贴图（阴影贴图等）时会走 `ResourceState::ShaderResource`
    // → ToVkImageLayout 得到 VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL（颜色布局），
    // 于是深度图的实际布局变成 SHADER_READ_ONLY_OPTIMAL，随后该图作为深度附件
    // 开始 render pass 时（initialLayout 要求 DEPTH_STENCIL_ATTACHMENT）即报错。
    // 这里统一做深度感知的重映射，作为单一收口点。
    auto fixLayout = [&](ResourceState state) -> VkImageLayout {
        VkImageLayout layout = ToVkImageLayout(state);
        if (isDepth) {
            if (layout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL)
                return VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
            if (layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL)
                return VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
        }
        return layout;
    };
    imageBarrier.oldLayout = fixLayout(srcState);
    imageBarrier.newLayout = fixLayout(dstState);

    // ── 用「追踪到的真实布局」纠正 oldLayout ──
    // 调用方声明的 srcState 可能与图片的真实布局不符（实测 Lighting 与 TAA_Resolve 处
    // 每帧各触发一次 VUID-VkImageMemoryBarrier-oldLayout-01197）。既然 RHI 自己记录了
    // 每个图的真实布局（见 RHI/TextureLayoutTracker.h），就在这里以真实布局为准，
    // 使 barrier 永远合法；未记录过（新资源）时才回退到调用方声明。
    {
        rhi::ResourceState trackedState;
        void* view = reinterpret_cast<void*>(vkTex->GetImageView());
        if (QueryTrackedTextureLayout(view, trackedState)) {
            const VkImageLayout trackedLayout = fixLayout(trackedState);
            if (trackedLayout != imageBarrier.oldLayout) {
                imageBarrier.oldLayout = trackedLayout;
            }
        }
    }
    imageBarrier.subresourceRange = {
        aspect,
        0, vkTex->GetMipLevels(),
        0, vkTex->GetArrayLayers()
    };

    // 屏障诊断（HE_TRACE_BARRIERS=1）：打印"哪个 Pass 对哪张图做了什么转换"。
    // 用于定位 VUID-VkImageMemoryBarrier-oldLayout-* 这类"声明布局与实际不符"的问题。
    {
        static const bool s_traceBarriers = (std::getenv("HE_TRACE_BARRIERS") != nullptr);
        if (s_traceBarriers) {
            HE_CORE_WARN("[barrier] pass=\"{}\" image={} old={} new={} srcState=0x{:x} dstState=0x{:x}",
                         m_CurrentPassLabel[0] ? m_CurrentPassLabel : "<none>",
                         static_cast<const void*>(vkTex->GetImage()),
                         static_cast<int>(imageBarrier.oldLayout),
                         static_cast<int>(imageBarrier.newLayout),
                         static_cast<u32>(srcState), static_cast<u32>(dstState));
        }
    }

    // 记录该图转换后的真实布局：RenderGraph 对导入纹理（跨帧持久资源）在每帧开始时
    // 需要知道真实布局，否则会假设 Undefined 而漏发 barrier（详见 TextureLayoutTracker.h）
    TrackTextureLayout(reinterpret_cast<void*>(vkTex->GetImageView()), dstState);

    vkCmdPipelineBarrier(m_CmdBuffers[m_FrameIndex],
        ToVkPipelineStageFlags(srcStage), ToVkPipelineStageFlags(dstStage),
        0, 0, nullptr, 0, nullptr, 1, &imageBarrier);
}

// ============================================================
// Mesh Shader 命令
// ============================================================

void VulkanCommandList::DrawMeshTasks(u32 groupCountX, u32 groupCountY, u32 groupCountZ) {
    EmitDrawLabel();  // 自动插入 DrawCall 级调试 marker（若已设置）
    // 【L4-3】流模式：网格着色器绘制此前没有进流分支，07.Nanite 在流模式下会整帧
    // 对未开始录制的命令缓冲下发 vkCmdDrawMeshTasksEXT（校验错误 + 回放侧丢命令）。
    if (m_StreamMode) {
        m_Stream.Enqueue(RHICommandType::CmdDrawMeshTasks,
                         RHICommandDrawMeshTasks{ groupCountX, groupCountY, groupCountZ, 0u });
        return;
    }
    if (!m_VulkanDevice->m_CmdDrawMeshTasks) {
        HE_CORE_WARN("DrawMeshTasks: 设备不支持 Mesh Shader");
        return;
    }
    VkCommandBuffer cb = m_CmdBuffers[m_FrameIndex];
    m_VulkanDevice->m_CmdDrawMeshTasks(cb, groupCountX, groupCountY, groupCountZ);
}

void VulkanCommandList::DrawMeshTasksIndirect(IRHIBuffer* buffer, u64 offset,
                                               u32 drawCount, u32 stride) {
    EmitDrawLabel();  // 自动插入 DrawCall 级调试 marker（若已设置）
    // 【L4-3】流模式：同 DrawMeshTasks，进流后由影子列表回放（载荷复用 DrawIndexedIndirect）
    if (m_StreamMode) {
        m_Stream.Enqueue(RHICommandType::CmdDrawMeshTasksIndirect,
                         RHICommandDrawIndexedIndirect{ buffer, offset, drawCount, stride });
        return;
    }
    if (!m_VulkanDevice->m_CmdDrawMeshTasksIndirect) {
        HE_CORE_WARN("DrawMeshTasksIndirect: 设备不支持 Mesh Shader");
        return;
    }
    auto* vkBuf = static_cast<VulkanBuffer*>(buffer);
    VkCommandBuffer cb = m_CmdBuffers[m_FrameIndex];
    m_VulkanDevice->m_CmdDrawMeshTasksIndirect(cb, vkBuf->GetHandle(), offset, drawCount, stride);
}

// 【§14.8 任务 22】带 GPU 侧计数的间接 mesh 绘制
//
// 与 `DrawIndexedIndirectCount` 同一套防护：函数指针缺失（设备/驱动没提供
// `vkCmdDrawMeshTasksIndirectCountEXT`）或缓冲为空时**告警并跳过**，绝不崩。
void VulkanCommandList::DrawMeshTasksIndirectCount(IRHIBuffer* buffer, u64 offset,
                                                   IRHIBuffer* countBuffer, u64 countOffset,
                                                   u32 maxDrawCount, u32 stride) {
    EmitDrawLabel();
    // 【L4-3】流模式：进流后由影子列表回放（载荷复用 DrawIndexedIndirectCount）
    if (m_StreamMode) {
        m_Stream.Enqueue(RHICommandType::CmdDrawMeshTasksIndirectCount,
                         RHICommandDrawIndexedIndirectCount{ buffer, countBuffer, offset, countOffset,
                                                             maxDrawCount, stride });
        return;
    }
    if (!m_VulkanDevice->m_CmdDrawMeshTasksIndirectCount) {
        HE_CORE_WARN("DrawMeshTasksIndirectCount: 设备未提供 vkCmdDrawMeshTasksIndirectCountEXT，"
                     "本次绘制已跳过");
        return;
    }
    if (!buffer || !countBuffer) {
        HE_CORE_WARN("DrawMeshTasksIndirectCount: 间接命令缓冲或计数缓冲为空，本次绘制已跳过");
        return;
    }
    auto* vkBuf   = static_cast<VulkanBuffer*>(buffer);
    auto* vkCount = static_cast<VulkanBuffer*>(countBuffer);
    VkCommandBuffer cb = m_CmdBuffers[m_FrameIndex];
    m_VulkanDevice->m_CmdDrawMeshTasksIndirectCount(cb, vkBuf->GetHandle(), offset,
                                                    vkCount->GetHandle(), countOffset,
                                                    maxDrawCount, stride);
}

// ============================================================
// Ray Tracing 命令
// ============================================================

void VulkanCommandList::BuildBLAS(IRHIAccelerationStructure* blas, IRHIBuffer* scratchBuffer,
                                   const BLASBuildDesc& desc, bool update) {
    // 【L4-3】流模式：BLAS 构建此前没有进流分支，光追场景（05 / 任何 RT pass）在流模式下
    // 的加速结构因此从未被构建（回放侧收不到构建命令），光线全部未命中。这里把几何描述
    // 按 D3D12 侧同一套编码写进流（几何数组超过 64B 内联上限，走 arena）。
    if (m_StreamMode) {
        if (!blas) return;
        const u32 geoCount = static_cast<u32>(desc.geometries.size());
        if (geoCount == 0u) return;
        void* dst = m_Stream.AllocArena(sizeof(RHIBLASGeometry) * geoCount, 8);
        auto* geos = static_cast<RHIBLASGeometry*>(dst);
        for (u32 i = 0; i < geoCount; ++i) {
            const RTGeometryDesc& s = desc.geometries[i];
            RHIBLASGeometry& d = geos[i];
            d.vertexBuffer      = s.vertexBuffer;
            d.indexBuffer       = s.indexBuffer;
            d.transformBuffer   = s.transformBuffer;
            d.vertexStride      = s.vertexStride;
            d.vertexFormat      = static_cast<u32>(s.vertexFormat);
            d.indexFormat       = static_cast<u32>(s.indexFormat);
            d.maxVertex         = s.maxVertex;
            d.maxPrimitiveCount = s.maxPrimitiveCount;
            d.type              = static_cast<u32>(s.type);
        }
        RHICommandBuildBLAS p{};
        p.blas           = blas;
        p.scratch        = scratchBuffer;
        p.geometryOffset = m_Stream.ArenaOffsetOf(geos);
        p.geometryCount  = geoCount;
        p.flags          = static_cast<u32>(static_cast<u8>(desc.flags));
        p.update         = update ? 1u : 0u;
        m_Stream.EnqueueArena(RHICommandType::CmdBuildBLAS, p);
        return;
    }
    auto* vkBLAS  = static_cast<VulkanAccelerationStructure*>(blas);
    auto* vkScratch = static_cast<VulkanBuffer*>(scratchBuffer);
    auto& rt = m_VulkanDevice->GetRTDispatch();
    VkCommandBuffer cb = m_CmdBuffers[m_FrameIndex];

    std::vector<VkAccelerationStructureGeometryKHR> vkGeometries;
    std::vector<VkAccelerationStructureBuildRangeInfoKHR> rangeInfos;
    std::vector<u32> maxPrimCounts;

    for (auto& g : desc.geometries) {
        auto* vkVB = static_cast<VulkanBuffer*>(g.vertexBuffer);
        auto* vkIB = static_cast<VulkanBuffer*>(g.indexBuffer);
        auto* vkTF = g.transformBuffer ? static_cast<VulkanBuffer*>(g.transformBuffer) : nullptr;

        VkAccelerationStructureGeometryKHR vkGeo{};
        vkGeo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
        vkGeo.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
        vkGeo.geometry.triangles.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR;
        vkGeo.geometry.triangles.vertexFormat  = ToVkFormat(g.vertexFormat);
        vkGeo.geometry.triangles.vertexData.deviceAddress = vkVB->GetDeviceAddress();
        vkGeo.geometry.triangles.vertexStride  = g.vertexStride;
        vkGeo.geometry.triangles.maxVertex     = g.maxVertex;
        vkGeo.geometry.triangles.indexType     = (g.indexFormat == Format::R32_UINT)
                                                  ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16;
        vkGeo.geometry.triangles.indexData.deviceAddress  = vkIB ? vkIB->GetDeviceAddress() : 0;
        vkGeo.geometry.triangles.transformData.deviceAddress = vkTF ? vkTF->GetDeviceAddress() : 0;
        vkGeo.flags = VK_GEOMETRY_OPAQUE_BIT_KHR;
        vkGeometries.push_back(vkGeo);

        VkAccelerationStructureBuildRangeInfoKHR range{};
        range.primitiveCount  = g.maxPrimitiveCount;
        range.primitiveOffset = 0;
        range.firstVertex     = 0;
        range.transformOffset = 0;
        rangeInfos.push_back(range);
        maxPrimCounts.push_back(g.maxPrimitiveCount);
    }

    VkAccelerationStructureBuildGeometryInfoKHR buildInfo{};
    buildInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
    buildInfo.type                      = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
    buildInfo.flags                     = ToVkBuildFlags(desc.flags);
    buildInfo.mode                      = update
        ? VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR
        : VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    buildInfo.srcAccelerationStructure  = update ? vkBLAS->GetHandle() : VK_NULL_HANDLE;
    buildInfo.dstAccelerationStructure  = vkBLAS->GetHandle();
    buildInfo.geometryCount             = static_cast<u32>(vkGeometries.size());
    buildInfo.pGeometries               = vkGeometries.data();
    // 【对齐】VkAccelerationStructureBuildGeometryInfoKHR::scratchData 必须按
    // minAccelerationStructureScratchOffsetAlignment 对齐（本机为 128）；缓冲本身按
    // size + alignment - 1 分配（见 RTPass），因此这里上取整不会越界。
    {
        u64 align = m_VulkanDevice->GetCaps().minASScratchAlignment;
        if (align == 0) align = 1;
        buildInfo.scratchData.deviceAddress =
            (vkScratch->GetDeviceAddress() + align - 1) & ~(align - 1);
    }

    VkAccelerationStructureBuildRangeInfoKHR* pRangeInfos = rangeInfos.data();
    rt.cmdBuildAS(cb, 1, &buildInfo, &pRangeInfos);
}

void VulkanCommandList::BuildTLAS(IRHIAccelerationStructure* tlas, IRHIBuffer* scratchBuffer,
                                   IRHIBuffer* instanceBuffer, u32 instanceCount, bool update) {
    if (m_StreamMode) {
        m_Stream.Enqueue(RHICommandType::CmdBuildTLAS,
                         RHICommandBuildTLAS{ tlas, scratchBuffer, instanceBuffer, instanceCount, update ? 1u : 0u, 0u });
        return;
    }
    auto* vkTLAS    = static_cast<VulkanAccelerationStructure*>(tlas);
    auto* vkScratch = static_cast<VulkanBuffer*>(scratchBuffer);
    auto* vkInstBuf = static_cast<VulkanBuffer*>(instanceBuffer);
    auto& rt = m_VulkanDevice->GetRTDispatch();
    VkCommandBuffer cb = m_CmdBuffers[m_FrameIndex];

    VkAccelerationStructureGeometryKHR geoInfo{};
    geoInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR;
    geoInfo.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
    geoInfo.geometry.instances.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR;
    geoInfo.geometry.instances.arrayOfPointers = VK_FALSE;
    geoInfo.geometry.instances.data.deviceAddress = vkInstBuf->GetDeviceAddress();

    VkAccelerationStructureBuildGeometryInfoKHR buildInfo{};
    buildInfo.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR;
    buildInfo.type                      = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
    buildInfo.flags                     = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
    buildInfo.mode                      = update
        ? VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR
        : VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    buildInfo.srcAccelerationStructure  = update ? vkTLAS->GetHandle() : VK_NULL_HANDLE;
    buildInfo.dstAccelerationStructure  = vkTLAS->GetHandle();
    buildInfo.geometryCount             = 1;
    buildInfo.pGeometries               = &geoInfo;
    {
        u64 align = m_VulkanDevice->GetCaps().minASScratchAlignment;
        if (align == 0) align = 1;
        buildInfo.scratchData.deviceAddress =
            (vkScratch->GetDeviceAddress() + align - 1) & ~(align - 1);
    }

    VkAccelerationStructureBuildRangeInfoKHR range{};
    range.primitiveCount  = instanceCount;
    range.primitiveOffset = 0;
    range.firstVertex     = 0;
    range.transformOffset = 0;

    VkAccelerationStructureBuildRangeInfoKHR* pRange = &range;
    rt.cmdBuildAS(cb, 1, &buildInfo, &pRange);

    VkMemoryBarrier barrier{};
    barrier.sType         = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    barrier.srcAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_WRITE_BIT_KHR;
    barrier.dstAccessMask = VK_ACCESS_ACCELERATION_STRUCTURE_READ_BIT_KHR;
    vkCmdPipelineBarrier(cb,
        VK_PIPELINE_STAGE_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
        VK_PIPELINE_STAGE_RAY_TRACING_SHADER_BIT_KHR,
        0, 1, &barrier, 0, nullptr, 0, nullptr);
}

void VulkanCommandList::BindRTPipeline(IRHIRayTracingPipelineState* rtPSO) {
    if (m_StreamMode) {
        m_Stream.Enqueue(RHICommandType::CmdBindRTPipeline, RHICommandBindRTPipeline{ rtPSO });
        return;
    }
    auto* vkPSO = static_cast<VulkanRTPipelineState*>(rtPSO);
    VkCommandBuffer cb = m_CmdBuffers[m_FrameIndex];

    m_CurrentPipeline       = vkPSO->GetPipeline();
    m_CurrentLayout         = vkPSO->GetPipelineLayout();
    m_CurrentBindPoint      = VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR;

    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_RAY_TRACING_KHR, vkPSO->GetPipeline());
}

void VulkanCommandList::TraceRays(const SBTDesc& sbt, u32 width, u32 height, u32 depth) {
    EmitDrawLabel();  // 自动插入 DrawCall 级调试 marker（若已设置）
    // 【A2】流模式：光线派发此前没有进流分支 —— 录制期直接对一条尚未 vkBeginCommandBuffer
    // 的命令缓冲调用 vkCmdTraceRaysKHR（校验层原文："was called before vkBeginCommandBuffer()"），
    // 回放侧又收不到这条命令，光追输出恒为空。与 D3D12 侧同一套语义：SBT 四槽位与派发尺寸
    // 写进流 arena，影子列表回放时再下发。
    if (m_StreamMode) {
        if (!sbt.buffer) return;
        RHICommandTraceRays p{};
        p.buffer         = sbt.buffer;
        p.rayGenOffset   = sbt.rayGen.handleOffset;   p.rayGenStride   = sbt.rayGen.stride;
        p.missOffset     = sbt.miss.handleOffset;     p.missStride     = sbt.miss.stride;
        p.hitOffset      = sbt.hit.handleOffset;      p.hitStride      = sbt.hit.stride;
        p.callableOffset = sbt.callable.handleOffset; p.callableStride = sbt.callable.stride;
        p.width  = width;
        p.height = height;
        p.depth  = depth;
        m_Stream.EnqueueArena(RHICommandType::CmdTraceRays, p);
        return;
    }
    auto& rt = m_VulkanDevice->GetRTDispatch();
    VkCommandBuffer cb = m_CmdBuffers[m_FrameIndex];

    auto* vkBuf = static_cast<VulkanBuffer*>(sbt.buffer);
    u64 baseAddr = vkBuf->GetDeviceAddress();
    u64 bufSize  = vkBuf->GetSize();

    auto makeRegion = [&](const SBTSlot& slot, u64 nextOffset) -> VkStridedDeviceAddressRegionKHR {
        VkStridedDeviceAddressRegionKHR region{};
        if (slot.stride == 0) return region;
        region.deviceAddress = baseAddr + slot.handleOffset;
        region.stride        = slot.stride;
        u64 endOffset = (nextOffset > slot.handleOffset) ? nextOffset : bufSize;
        region.size = (endOffset > slot.handleOffset) ? (endOffset - slot.handleOffset) : slot.stride;
        return region;
    };

    u64 offsets[4] = {
        sbt.rayGen.stride   ? sbt.rayGen.handleOffset   : ~0ull,
        sbt.miss.stride     ? sbt.miss.handleOffset     : ~0ull,
        sbt.hit.stride      ? sbt.hit.handleOffset      : ~0ull,
        sbt.callable.stride ? sbt.callable.handleOffset : ~0ull,
    };
    std::sort(offsets, offsets + 4);

    auto getNext = [&](u64 myOffset) -> u64 {
        for (u64 o : offsets) if (o > myOffset && o != ~0ull) return o;
        return bufSize;
    };

    auto rayGenRegion   = makeRegion(sbt.rayGen,   getNext(sbt.rayGen.handleOffset));
    auto missRegion     = makeRegion(sbt.miss,     getNext(sbt.miss.handleOffset));
    auto hitRegion      = makeRegion(sbt.hit,      getNext(sbt.hit.handleOffset));
    auto callableRegion = makeRegion(sbt.callable, getNext(sbt.callable.handleOffset));

    rt.cmdTraceRays(cb,
        &rayGenRegion, &missRegion, &hitRegion, &callableRegion,
        width, height, depth);
}

} // namespace he::rhi
