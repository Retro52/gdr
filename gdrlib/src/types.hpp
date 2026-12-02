#pragma once

#include <glm/vec2.hpp>
#include <glm/vec3.hpp>
#include <glm/vec4.hpp>
#include <glm/fwd.hpp>
#include <pod_types.hpp>

#include <limits>

using vec2 = glm::vec2;
using vec3 = glm::vec3;
using vec4 = glm::vec4;

using f64vec2 = glm::f64vec2;
using f64vec3 = glm::f64vec3;
using f64vec4 = glm::f64vec4;

using ivec2 = glm::ivec2;
using ivec3 = glm::ivec3;
using ivec4 = glm::ivec4;

using u16vec2 = glm::u16vec2;
using u16vec3 = glm::u16vec3;
using u16vec4 = glm::u16vec4;

using uvec2 = glm::uvec2;
using uvec3 = glm::uvec3;
using uvec4 = glm::uvec4;

using u64vec2 = glm::u64vec2;
using u64vec3 = glm::u64vec3;
using u64vec4 = glm::u64vec4;

constexpr u32 kU32Max = std::numeric_limits<u32>::max();
constexpr u64 kU64Max = std::numeric_limits<u64>::max();

constexpr f32 kF32Max = std::numeric_limits<f32>::max();
constexpr f64 kF64Max = std::numeric_limits<f64>::max();
