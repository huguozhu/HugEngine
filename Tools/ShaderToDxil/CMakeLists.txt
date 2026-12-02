# ============================================================================
#  ShaderToDxil：把 slangc 产出的 HLSL 补丁后编译成 DXIL（D3D12 后端用）
#
#  补丁实现放在 ShaderPatch.cpp。工具由着色器构建链调用。
# ============================================================================
add_executable(ShaderToDxil main.cpp ShaderPatch.h ShaderPatch.cpp)
set_target_properties(ShaderToDxil PROPERTIES RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>")
