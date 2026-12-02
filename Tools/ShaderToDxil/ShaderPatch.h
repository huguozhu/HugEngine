#pragma once

// ============================================================================
//  ShaderPatch —— ShaderToDxil 的 HLSL 文本补丁（从 main.cpp 拆出，便于单元测试）
//
//  输入都是 `slangc -target hlsl` 的输出文本（带 `#line` 指回 Slang 源文件）。
//  D3D12（DXIL）：语义注入、uint8_t 替换、实例号改写。
//  两者分开的是：循环属性处理、寄存器分配。
// ============================================================================

#include <string>
#include <vector>

namespace shaderpatch {

// ---------------------------------------------------------------------------
//  D3D12 共用
// ---------------------------------------------------------------------------

/// 给 HLSL 里所有 Output/Input 结构体的无语义成员注入语义（VS 输出位置 → SV_Position，其余 TEXCOORDn）
std::string InjectSemantics(std::string src, bool isVertexStage);

/// uint8_t → uint：Slang 用 uint8_t 表达 8 位整数，HLSL 编译器不认识
void PatchUint8(std::string& s);

/// 顶点着色器的 SV_InstanceID 改为逐实例顶点属性 HE_INSTANCEINDEX（含起始实例，与 Vulkan 一致）
void PatchInstanceId(std::string& s);

// ---------------------------------------------------------------------------
//  D3D12（DXIL）专用
// ---------------------------------------------------------------------------

/// 给 `for (` 循环加 [loop]（D3D12 现有行为，保持不变）
void PatchLoops(std::string& s);

/// 按源码 [[vk::binding(B, S)]] 生成 register(<t|u|s>B, spaceS)；描述符集 cbuffer 为 b(B+8)
std::string PatchRegisters(const std::string& src);

} // namespace shaderpatch
