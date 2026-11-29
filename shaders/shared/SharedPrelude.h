// Dual-compiled C++23 / GLSL 450 prelude for shaders/shared/*.h single-source GPU DTOs.
// Rule: NEVER use bare vec3 or mat3 in any shared struct; pad explicitly to 16-byte boundaries.
#ifndef AR_SHADERS_SHARED_PRELUDE_H
#define AR_SHADERS_SHARED_PRELUDE_H

#if defined(__cplusplus)
#include <cstddef>
#include <cstdint>
#include <type_traits>

#include "core/Math.h"

#define AR_SHARED_NAMESPACE_BEGIN namespace ar::gpu {
#define AR_SHARED_NAMESPACE_END }
#define AR_GPU_STRUCT(Name) struct alignas(16) Name
#define AR_GPU_PUSH_STRUCT(Name) struct alignas(4) Name
#define AR_GPU_CONST(Type, Name, Value) inline constexpr Type Name = Value
#define AR_GPU_STATIC_ASSERT(Expr, Msg) static_assert(Expr, Msg)

namespace ar::gpu {
using ar_uint = std::uint32_t;
using ar_int = std::int32_t;
using ar_float = float;
using ar_vec2 = glm::vec2;
using ar_vec4 = glm::vec4;
using ar_uvec4 = glm::uvec4;
using ar_ivec4 = glm::ivec4;
using ar_mat4 = glm::mat4;
} // namespace ar::gpu
#else
#define AR_SHARED_NAMESPACE_BEGIN
#define AR_SHARED_NAMESPACE_END
#define AR_GPU_STRUCT(Name) struct Name
#define AR_GPU_PUSH_STRUCT(Name) struct Name
#define AR_GPU_CONST(Type, Name, Value) const Type Name = Value
#define AR_GPU_STATIC_ASSERT(Expr, Msg)

#define ar_uint uint
#define ar_int int
#define ar_float float
#define ar_vec2 vec2
#define ar_vec4 vec4
#define ar_uvec4 uvec4
#define ar_ivec4 ivec4
#define ar_mat4 mat4
#endif

#endif // AR_SHADERS_SHARED_PRELUDE_H
