#pragma once
/*
 * overlay_math.hpp -- tiny dependency-free 3D math used by the Baritone
 * Bedrock overlay renderer and the camera probe.
 *
 * Conventions:
 *   - Vec3 / Vec4 are plain floats.
 *   - Mat4 is COLUMN-MAJOR: element (row, col) is m[col * 4 + row].
 *     This is the layout glUniformMatrix4fv(..., transpose = GL_FALSE)
 *     expects, and the layout Minecraft/RenderDragon matrices use.
 *   - BlockPos is an integer block coordinate (block min corner).
 */

#include <cmath>
#include <cstdint>

namespace baritone {
namespace render {

struct Vec3 {
    float x{0.f}, y{0.f}, z{0.f};

    constexpr Vec3() = default;
    constexpr Vec3(float x_, float y_, float z_) : x(x_), y(y_), z(z_) {}

    float &operator[](int i) { return (&x)[i]; }
    const float &operator[](int i) const { return (&x)[i]; }
};

struct Vec4 {
    float x{0.f}, y{0.f}, z{0.f}, w{0.f};

    constexpr Vec4() = default;
    constexpr Vec4(float x_, float y_, float z_, float w_) : x(x_), y(y_), z(z_), w(w_) {}
    constexpr Vec4(const Vec3 &v, float w_) : x(v.x), y(v.y), z(v.z), w(w_) {}

    float &operator[](int i) { return (&x)[i]; }
    const float &operator[](int i) const { return (&x)[i]; }

    Vec3 xyz() const { return {x, y, z}; }
};

inline Vec3 operator+(const Vec3 &a, const Vec3 &b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
inline Vec3 operator-(const Vec3 &a, const Vec3 &b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
inline Vec3 operator*(const Vec3 &a, float s) { return {a.x * s, a.y * s, a.z * s}; }
inline float dot(const Vec3 &a, const Vec3 &b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline Vec3 cross(const Vec3 &a, const Vec3 &b) {
    return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}
inline float length2(const Vec3 &v) { return dot(v, v); }
inline float length(const Vec3 &v) { return std::sqrt(length2(v)); }
inline Vec3 normalize(const Vec3 &v) {
    const float l = length(v);
    return l > 1.0e-20f ? v * (1.f / l) : Vec3{};
}
inline bool finite(const Vec3 &v) {
    return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
}

struct BlockPos {
    std::int32_t x{0}, y{0}, z{0};

    constexpr BlockPos() = default;
    constexpr BlockPos(std::int32_t x_, std::int32_t y_, std::int32_t z_) : x(x_), y(y_), z(z_) {}

    static BlockPos fromWorld(float wx, float wy, float wz) {
        return BlockPos(static_cast<std::int32_t>(std::floor(wx)),
                        static_cast<std::int32_t>(std::floor(wy)),
                        static_cast<std::int32_t>(std::floor(wz)));
    }
    Vec3 center() const {
        return {static_cast<float>(x) + 0.5f, static_cast<float>(y) + 0.5f,
                static_cast<float>(z) + 0.5f};
    }
    bool operator==(const BlockPos &o) const { return x == o.x && y == o.y && z == o.z; }
};

/** RGBA, 0..1. */
struct Color {
    float r{1.f}, g{1.f}, b{1.f}, a{1.f};

    constexpr Color() = default;
    constexpr Color(float r_, float g_, float b_, float a_ = 1.f) : r(r_), g(g_), b(b_), a(a_) {}

    static constexpr Color red() { return {1.f, 0.f, 0.f, 1.f}; }
    static constexpr Color magenta() { return {1.f, 0.f, 1.f, 1.f}; }
    static constexpr Color green() { return {0.f, 1.f, 0.f, 1.f}; }
    static constexpr Color blue() { return {0.f, 0.4f, 1.f, 1.f}; }
    static constexpr Color cyan() { return {0.f, 1.f, 1.f, 1.f}; }
    static constexpr Color white() { return {1.f, 1.f, 1.f, 1.f}; }
};

struct Mat4 {
    // Column-major: m[col * 4 + row].
    float m[16]{};

    static Mat4 identity() {
        Mat4 r;
        r.m[0] = r.m[5] = r.m[10] = r.m[15] = 1.f;
        return r;
    }

    static Mat4 zero() { return Mat4{}; }

    float &at(int row, int col) { return m[col * 4 + row]; }
    float at(int row, int col) const { return m[col * 4 + row]; }

    Mat4 operator*(const Mat4 &o) const {
        Mat4 r;
        for (int c = 0; c < 4; ++c) {
            for (int row = 0; row < 4; ++row) {
                float sum = 0.f;
                for (int k = 0; k < 4; ++k) sum += m[k * 4 + row] * o.m[c * 4 + k];
                r.m[c * 4 + row] = sum;
            }
        }
        return r;
    }

    Vec4 operator*(const Vec4 &v) const {
        return {m[0] * v.x + m[4] * v.y + m[8] * v.z + m[12] * v.w,
                m[1] * v.x + m[5] * v.y + m[9] * v.z + m[13] * v.w,
                m[2] * v.x + m[6] * v.y + m[10] * v.z + m[14] * v.w,
                m[3] * v.x + m[7] * v.y + m[11] * v.z + m[15] * v.w};
    }

    Vec3 transformPoint(const Vec3 &p) const {
        const Vec4 r = (*this) * Vec4(p, 1.f);
        return {r.x, r.y, r.z};
    }

    /** Right-handed GL perspective projection, looking down -Z. */
    static Mat4 perspective(float fovyRadians, float aspect, float zNear, float zFar) {
        Mat4 r;
        const float f = 1.f / std::tan(fovyRadians * 0.5f);
        r.m[0] = f / (aspect > 1.0e-6f ? aspect : 1.f);
        r.m[5] = f;
        r.m[10] = (zFar + zNear) / (zNear - zFar);
        r.m[11] = -1.f;
        r.m[14] = (2.f * zFar * zNear) / (zNear - zFar);
        return r;
    }

    static Mat4 lookAt(const Vec3 &eye, const Vec3 &center, const Vec3 &up) {
        const Vec3 f = normalize(center - eye);
        const Vec3 s = normalize(cross(f, up));
        const Vec3 u = cross(s, f);
        Mat4 r = identity();
        r.m[0] = s.x;  r.m[4] = s.y;  r.m[8]  = s.z;
        r.m[1] = u.x;  r.m[5] = u.y;  r.m[9]  = u.z;
        r.m[2] = -f.x; r.m[6] = -f.y; r.m[10] = -f.z;
        r.m[12] = -dot(s, eye);
        r.m[13] = -dot(u, eye);
        r.m[14] = dot(f, eye);
        r.m[15] = 1.f;
        return r;
    }
};

/**
 * Minecraft/Bedrock look direction from yaw/pitch in degrees.
 * yaw 0 faces +Z, yaw +90 faces -X; positive pitch looks down.
 */
inline Vec3 minecraftLookDirection(float yawDeg, float pitchDeg) {
    constexpr float kDeg2Rad = 3.14159265358979323846f / 180.f;
    const float yaw = yawDeg * kDeg2Rad;
    const float pitch = pitchDeg * kDeg2Rad;
    const float cp = std::cos(pitch);
    return {-std::sin(yaw) * cp, -std::sin(pitch), std::cos(yaw) * cp};
}

/** Fallback view-projection when no engine matrix is available. */
inline Mat4 buildViewProjection(const Vec3 &eye, float yawDeg, float pitchDeg,
                                float fovYDeg, float aspect, float zNear, float zFar) {
    constexpr float kDeg2Rad = 3.14159265358979323846f / 180.f;
    const Vec3 dir = minecraftLookDirection(yawDeg, pitchDeg);
    const Mat4 view = Mat4::lookAt(eye, eye + dir, {0.f, 1.f, 0.f});
    const Mat4 proj = Mat4::perspective(fovYDeg * kDeg2Rad, aspect, zNear, zFar);
    return proj * view;
}

} // namespace render
} // namespace baritone
