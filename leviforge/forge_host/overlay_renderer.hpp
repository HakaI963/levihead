#pragma once
/*
 * overlay_renderer.hpp -- Baritone-style 3D line/wireframe overlay renderer
 * for the real Minecraft Bedrock 1.26.66.1 (AArch64, GLES2).
 *
 * Self-contained: no engine headers, no GLES headers. GL entry points are
 * resolved at init() time with dlsym(RTLD_DEFAULT, ...), so the same header
 * compiles on a Linux host (syntax check) and inside the LeviControl mod.
 *
 * Draw model
 * ----------
 *   Every frame the caller supplies a view-projection matrix (column-major,
 *   world -> clip) plus the world-space primitives. Primitives are expanded
 *   into GL_LINES vertices, uploaded to one dynamic VBO and drawn in two
 *   passes:
 *
 *     pass 1  depth-tested      (GL_DEPTH_TEST enabled)
 *     pass 2  depth-ignoring    (GL_DEPTH_TEST disabled)
 *
 *   Which pass a primitive goes to is controlled per category by
 *   OverlaySettings (pathDepthTest, goalDepthTest, ...). If
 *   OverlaySettings::duplicateOnTop is true, depth-tested primitives are also
 *   re-drawn in the depth-ignoring pass.
 *
 * GL state touched by render() is saved and restored.
 *
 * Primary interface
 * -----------------
 *   renderer.render(context, playerEye, viewProj, pathPoints,
 *                   goal, breakPos, placePos, selection, settings);
 *
 * All optional positions use std::optional<BlockPos>.
 */

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <optional>
#include <vector>

#include <dlfcn.h>

#include "overlay_math.hpp"

namespace baritone {
namespace render {

// ---------------------------------------------------------------------------
// Minimal GLES2 surface (no <GLES2/gl2.h> so the module stays host-compilable)
// ---------------------------------------------------------------------------

namespace gl {

using GLenum = unsigned int;
using GLuint = unsigned int;
using GLint = int;
using GLsizei = int;
using GLfloat = float;
using GLboolean = unsigned char;
using GLchar = char;
using GLbitfield = unsigned int;
using GLsizeiptr = std::ptrdiff_t;

inline constexpr GLenum GL_LINES = 0x0001;
inline constexpr GLenum GL_DEPTH_TEST = 0x0B71;
inline constexpr GLenum GL_DEPTH_WRITEMASK = 0x0B72;
inline constexpr GLenum GL_DEPTH_FUNC = 0x0B74;
inline constexpr GLenum GL_BLEND = 0x0BE2;
inline constexpr GLenum GL_CULL_FACE = 0x0B44;
inline constexpr GLenum GL_LINE_WIDTH = 0x0B21;
inline constexpr GLenum GL_SCISSOR_TEST = 0x0C11;
inline constexpr GLenum GL_TEXTURE_2D = 0x0DE1;
inline constexpr GLenum GL_ACTIVE_TEXTURE = 0x84E0;
inline constexpr GLenum GL_TEXTURE_BINDING_2D = 0x8069;
inline constexpr GLenum GL_SRC_ALPHA = 0x0302;
inline constexpr GLenum GL_ONE_MINUS_SRC_ALPHA = 0x0303;
inline constexpr GLenum GL_BLEND_SRC_RGB = 0x80C9;
inline constexpr GLenum GL_BLEND_DST_RGB = 0x80C8;
inline constexpr GLenum GL_BLEND_SRC_ALPHA = 0x80CB;
inline constexpr GLenum GL_BLEND_DST_ALPHA = 0x80CA;
inline constexpr GLenum GL_FLOAT = 0x1406;
inline constexpr GLenum GL_FALSE = 0;
inline constexpr GLenum GL_TRUE = 1;
inline constexpr GLenum GL_VERTEX_SHADER = 0x8B31;
inline constexpr GLenum GL_FRAGMENT_SHADER = 0x8B30;
inline constexpr GLenum GL_COMPILE_STATUS = 0x8B81;
inline constexpr GLenum GL_LINK_STATUS = 0x8B82;
inline constexpr GLenum GL_CURRENT_PROGRAM = 0x8B8D;
inline constexpr GLenum GL_ARRAY_BUFFER = 0x8892;
inline constexpr GLenum GL_ARRAY_BUFFER_BINDING = 0x8894;
inline constexpr GLenum GL_STATIC_DRAW = 0x88E4;
inline constexpr GLenum GL_DYNAMIC_DRAW = 0x88E8;
inline constexpr GLenum GL_VERTEX_ATTRIB_ARRAY_ENABLED = 0x8622;
inline constexpr GLenum GL_VERTEX_ATTRIB_ARRAY_SIZE = 0x8623;
inline constexpr GLenum GL_VERTEX_ATTRIB_ARRAY_STRIDE = 0x8624;
inline constexpr GLenum GL_VERTEX_ATTRIB_ARRAY_TYPE = 0x8625;
inline constexpr GLenum GL_VERTEX_ATTRIB_ARRAY_NORMALIZED = 0x886A;
inline constexpr GLenum GL_VERTEX_ATTRIB_ARRAY_POINTER = 0x8645;
inline constexpr GLenum GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING = 0x889F;
inline constexpr GLenum GL_LEQUAL = 0x0203;

struct Api {
    // state
    void (*Enable)(GLenum) = nullptr;
    void (*Disable)(GLenum) = nullptr;
    void (*DepthMask)(GLboolean) = nullptr;
    void (*DepthFunc)(GLenum) = nullptr;
    void (*BlendFunc)(GLenum, GLenum) = nullptr;
    void (*LineWidth)(GLfloat) = nullptr;
    void (*GetIntegerv)(GLenum, GLint *) = nullptr;
    void (*GetBooleanv)(GLenum, GLboolean *) = nullptr;
    void (*GetFloatv)(GLenum, GLfloat *) = nullptr;
    // shaders
    GLuint (*CreateShader)(GLenum) = nullptr;
    void (*ShaderSource)(GLuint, GLsizei, const GLchar *const *, const GLint *) = nullptr;
    void (*CompileShader)(GLuint) = nullptr;
    void (*GetShaderiv)(GLuint, GLenum, GLint *) = nullptr;
    void (*GetShaderInfoLog)(GLuint, GLsizei, GLsizei *, GLchar *) = nullptr;
    void (*DeleteShader)(GLuint) = nullptr;
    GLuint (*CreateProgram)() = nullptr;
    void (*AttachShader)(GLuint, GLuint) = nullptr;
    void (*BindAttribLocation)(GLuint, GLuint, const GLchar *) = nullptr;
    void (*LinkProgram)(GLuint) = nullptr;
    void (*GetProgramiv)(GLuint, GLenum, GLint *) = nullptr;
    void (*GetProgramInfoLog)(GLuint, GLsizei, GLsizei *, GLchar *) = nullptr;
    void (*UseProgram)(GLuint) = nullptr;
    void (*DeleteProgram)(GLuint) = nullptr;
    GLint (*GetUniformLocation)(GLuint, const GLchar *) = nullptr;
    void (*UniformMatrix4fv)(GLint, GLsizei, GLboolean, const GLfloat *) = nullptr;
    // buffers / attributes
    void (*GenBuffers)(GLsizei, GLuint *) = nullptr;
    void (*BindBuffer)(GLenum, GLuint) = nullptr;
    void (*BufferData)(GLenum, GLsizeiptr, const void *, GLenum) = nullptr;
    void (*DeleteBuffers)(GLsizei, const GLuint *) = nullptr;
    void (*EnableVertexAttribArray)(GLuint) = nullptr;
    void (*DisableVertexAttribArray)(GLuint) = nullptr;
    void (*VertexAttribPointer)(GLuint, GLint, GLenum, GLboolean, GLsizei, const void *) = nullptr;
    void (*GetVertexAttribiv)(GLuint, GLenum, GLint *) = nullptr;
    void (*GetVertexAttribPointerv)(GLuint, GLenum, void **) = nullptr;
    void (*DrawArrays)(GLenum, GLint, GLsizei) = nullptr;

    bool load() {
        void *gles = dlopen("libGLESv2.so", RTLD_LAZY | RTLD_LOCAL);
        bool ok = true;
        auto get = [&](const char *name) -> void * {
            void *p = dlsym(RTLD_DEFAULT, name);
            if (!p && gles) p = dlsym(gles, name);
            if (!p) ok = false;
            return p;
        };
#define BT_LOAD(field, name) field = reinterpret_cast<decltype(field)>(get(name))
        BT_LOAD(Enable, "glEnable");
        BT_LOAD(Disable, "glDisable");
        BT_LOAD(DepthMask, "glDepthMask");
        BT_LOAD(DepthFunc, "glDepthFunc");
        BT_LOAD(BlendFunc, "glBlendFunc");
        BT_LOAD(LineWidth, "glLineWidth");
        BT_LOAD(GetIntegerv, "glGetIntegerv");
        BT_LOAD(GetBooleanv, "glGetBooleanv");
        BT_LOAD(GetFloatv, "glGetFloatv");
        BT_LOAD(CreateShader, "glCreateShader");
        BT_LOAD(ShaderSource, "glShaderSource");
        BT_LOAD(CompileShader, "glCompileShader");
        BT_LOAD(GetShaderiv, "glGetShaderiv");
        BT_LOAD(GetShaderInfoLog, "glGetShaderInfoLog");
        BT_LOAD(DeleteShader, "glDeleteShader");
        BT_LOAD(CreateProgram, "glCreateProgram");
        BT_LOAD(AttachShader, "glAttachShader");
        BT_LOAD(BindAttribLocation, "glBindAttribLocation");
        BT_LOAD(LinkProgram, "glLinkProgram");
        BT_LOAD(GetProgramiv, "glGetProgramiv");
        BT_LOAD(GetProgramInfoLog, "glGetProgramInfoLog");
        BT_LOAD(UseProgram, "glUseProgram");
        BT_LOAD(DeleteProgram, "glDeleteProgram");
        BT_LOAD(GetUniformLocation, "glGetUniformLocation");
        BT_LOAD(UniformMatrix4fv, "glUniformMatrix4fv");
        BT_LOAD(GenBuffers, "glGenBuffers");
        BT_LOAD(BindBuffer, "glBindBuffer");
        BT_LOAD(BufferData, "glBufferData");
        BT_LOAD(DeleteBuffers, "glDeleteBuffers");
        BT_LOAD(EnableVertexAttribArray, "glEnableVertexAttribArray");
        BT_LOAD(DisableVertexAttribArray, "glDisableVertexAttribArray");
        BT_LOAD(VertexAttribPointer, "glVertexAttribPointer");
        BT_LOAD(GetVertexAttribiv, "glGetVertexAttribiv");
        BT_LOAD(GetVertexAttribPointerv, "glGetVertexAttribPointerv");
        BT_LOAD(DrawArrays, "glDrawArrays");
#undef BT_LOAD
        return ok;
    }
};

} // namespace gl

// ---------------------------------------------------------------------------
// Public data model
// ---------------------------------------------------------------------------

/** One interleaved line vertex: position (3f) + colour (4f). */
struct LineVertex {
    float x, y, z;
    float r, g, b, a;
};

struct OverlaySettings {
    // Baritone-style feature switches.
    bool renderPath = true;
    bool renderGoal = true;
    bool renderSelectionBoxes = true;
    bool renderBreak = true;  // next block to break
    bool renderPlace = true;  // next block to place

    // Depth behaviour per category. true = depth-tested, false = always on top.
    bool pathDepthTest = true;
    bool goalDepthTest = true;
    bool selectionDepthTest = false;
    bool breakDepthTest = true;
    bool placeDepthTest = true;

    // If true, depth-tested primitives are additionally re-drawn in the
    // depth-ignoring pass (so they stay visible through terrain).
    bool duplicateOnTop = false;

    // 0 disables distance culling; otherwise primitives whose centre is
    // farther than maxDistance from playerEye are skipped.
    float maxDistance = 0.f;

    float lineWidth = 2.f;
    float boxInflate = 0.002f;

    Color pathColor = Color::magenta();
    Color nextSegmentColor = Color::red();
    Color goalColor = Color::green();
    Color breakColor = Color::red();
    Color placeColor = Color::blue();
    Color selectionColor = Color::cyan();
    bool highlightDepthTest = true;
    Color highlightColor = Color::cyan();
};

struct RenderContext {
    int viewportWidth = 0;   // 0 = leave the current viewport untouched
    int viewportHeight = 0;
};

/**
 * Everything the overlay needs for one frame. viewProj is a 16-float
 * column-major world -> clip matrix (the same layout as Mat4::m).
 */
struct OverlayFrame {
    const float *viewProj = nullptr;
    Vec3 playerEye{};
    const Vec3 *pathPoints = nullptr;
    std::size_t pathCount = 0;

    bool hasGoal = false;
    BlockPos goal{};
    bool hasBreak = false;
    BlockPos breakPos{};
    bool hasPlace = false;
    BlockPos placePos{};
    bool hasSelection = false;
    BlockPos selection{};

    // Top-N closest mine-target highlight boxes (cyan, depth-tested).
    const BlockPos *highlights = nullptr;
    std::size_t highlightCount = 0;
};

// ---------------------------------------------------------------------------
// OverlayRenderer
// ---------------------------------------------------------------------------

class OverlayRenderer {
public:
    OverlayRenderer() = default;
    ~OverlayRenderer() { shutdown(); }

    OverlayRenderer(const OverlayRenderer &) = delete;
    OverlayRenderer &operator=(const OverlayRenderer &) = delete;

    /** Resolve GL entry points, compile the shader, create the VBO. */
    bool init() {
        if (ready_) return true;
        if (!gl_.load()) return false;

        const char *vs = R"GLSL(#version 100
attribute vec3 aPos;
attribute vec4 aColor;
uniform mat4 uViewProj;
varying vec4 vColor;
void main() {
    gl_Position = uViewProj * vec4(aPos, 1.0);
    vColor = aColor;
}
)GLSL";
        const char *fs = R"GLSL(#version 100
precision mediump float;
varying vec4 vColor;
void main() {
    gl_FragColor = vColor;
}
)GLSL";

        const gl::GLuint v = compile(gl::GL_VERTEX_SHADER, vs);
        if (!v) return false;
        const gl::GLuint f = compile(gl::GL_FRAGMENT_SHADER, fs);
        if (!f) {
            gl_.DeleteShader(v);
            return false;
        }

        program_ = gl_.CreateProgram();
        if (!program_) {
            gl_.DeleteShader(v);
            gl_.DeleteShader(f);
            return false;
        }
        gl_.AttachShader(program_, v);
        gl_.AttachShader(program_, f);
        gl_.BindAttribLocation(program_, 0, "aPos");
        gl_.BindAttribLocation(program_, 1, "aColor");
        gl_.LinkProgram(program_);
        gl_.DeleteShader(v);
        gl_.DeleteShader(f);

        gl::GLint linked = 0;
        gl_.GetProgramiv(program_, gl::GL_LINK_STATUS, &linked);
        if (!linked) {
            logProgramError(program_);
            gl_.DeleteProgram(program_);
            program_ = 0;
            return false;
        }
        uniformViewProj_ = gl_.GetUniformLocation(program_, "uViewProj");

        gl_.GenBuffers(1, &vbo_);
        ready_ = vbo_ != 0;
        return ready_;
    }

    void shutdown() {
        if (!ready_) return;
        if (vbo_) {
            gl_.DeleteBuffers(1, &vbo_);
            vbo_ = 0;
        }
        if (program_) {
            gl_.DeleteProgram(program_);
            program_ = 0;
        }
        ready_ = false;
    }

    bool ready() const { return ready_; }

    /**
     * Primary interface requested by the Baritone port:
     *   render(context, playerEye, viewProj, pathPoints, goal, breakPos,
     *          placePos, selection)
     */
    void render(const RenderContext &context, const Vec3 &playerEye, const float *viewProj,
                const std::vector<Vec3> &pathPoints, const std::optional<BlockPos> &goal,
                const std::optional<BlockPos> &breakPos,
                const std::optional<BlockPos> &placePos,
                const std::optional<BlockPos> &selection,
                const OverlaySettings &settings = OverlaySettings{},
                const std::vector<BlockPos> &highlights = {}) {
        OverlayFrame frame;
        frame.viewProj = viewProj;
        frame.playerEye = playerEye;
        frame.pathPoints = pathPoints.empty() ? nullptr : pathPoints.data();
        frame.pathCount = pathPoints.size();
        frame.hasGoal = goal.has_value();
        if (goal) frame.goal = *goal;
        frame.hasBreak = breakPos.has_value();
        if (breakPos) frame.breakPos = *breakPos;
        frame.hasPlace = placePos.has_value();
        if (placePos) frame.placePos = *placePos;
        frame.hasSelection = selection.has_value();
        if (selection) frame.selection = *selection;
        frame.highlights = highlights.empty() ? nullptr : highlights.data();
        frame.highlightCount = highlights.size();
        renderFrame(context, frame, settings);
    }

    /** Struct-based core, used by the convenience overload above. */
    void renderFrame(const RenderContext &context, const OverlayFrame &frame,
                     const OverlaySettings &settings) {
        if (!ready_ || !frame.viewProj) return;

        (void)context; // viewport is left untouched; reserved for future use
        frameEye_ = frame.playerEye;
        depthVertices_.clear();
        overlayVertices_.clear();

        if (settings.renderPath) buildPath(frame, settings);
        if (settings.renderGoal && frame.hasGoal)
            addBox(frame.goal, settings.goalColor, settings.goalDepthTest, settings);
        if (settings.renderBreak && frame.hasBreak)
            addBox(frame.breakPos, settings.breakColor, settings.breakDepthTest, settings);
        if (settings.renderPlace && frame.hasPlace)
            addBox(frame.placePos, settings.placeColor, settings.placeDepthTest, settings);
        if (settings.renderSelectionBoxes && frame.hasSelection)
            addBox(frame.selection, settings.selectionColor, settings.selectionDepthTest,
                   settings);
        for (std::size_t hi = 0; hi < frame.highlightCount; ++hi)
            addBox(frame.highlights[hi], settings.highlightColor,
                   settings.highlightDepthTest, settings);

        if (depthVertices_.empty() && overlayVertices_.empty()) return;

        GlState saved;
        saved.save(gl_);

        gl_.UseProgram(program_);
        gl_.BindBuffer(gl::GL_ARRAY_BUFFER, vbo_);
        gl_.EnableVertexAttribArray(0);
        gl_.EnableVertexAttribArray(1);
        gl_.VertexAttribPointer(0, 3, gl::GL_FLOAT, gl::GL_FALSE,
                               static_cast<gl::GLsizei>(sizeof(LineVertex)),
                               reinterpret_cast<const void *>(offsetof(LineVertex, x)));
        gl_.VertexAttribPointer(1, 4, gl::GL_FLOAT, gl::GL_FALSE,
                               static_cast<gl::GLsizei>(sizeof(LineVertex)),
                               reinterpret_cast<const void *>(offsetof(LineVertex, r)));
        gl_.UniformMatrix4fv(uniformViewProj_, 1, gl::GL_FALSE, frame.viewProj);

        gl_.Disable(gl::GL_SCISSOR_TEST);
        gl_.Disable(gl::GL_CULL_FACE);
        gl_.Disable(gl::GL_TEXTURE_2D);
        gl_.Enable(gl::GL_BLEND);
        gl_.BlendFunc(gl::GL_SRC_ALPHA, gl::GL_ONE_MINUS_SRC_ALPHA);
        if (settings.lineWidth > 0.f) gl_.LineWidth(settings.lineWidth);

        if (!depthVertices_.empty()) {
            gl_.Enable(gl::GL_DEPTH_TEST);
            gl_.DepthFunc(gl::GL_LEQUAL);
            gl_.DepthMask(gl::GL_TRUE);
            draw(depthVertices_);
        }
        if (!overlayVertices_.empty()) {
            gl_.Disable(gl::GL_DEPTH_TEST);
            gl_.DepthMask(gl::GL_FALSE);
            draw(overlayVertices_);
        }

        saved.restore(gl_);
    }

    /** Draw caller-built line vertices in NDC space (identity view-proj). */
    void renderCustomVerts(const std::vector<LineVertex> &verts, float lineWidth = 3.f) {
        if (!ready_ || verts.empty()) return;
        GlState saved;
        saved.save(gl_);
        gl_.UseProgram(program_);
        gl_.BindBuffer(gl::GL_ARRAY_BUFFER, vbo_);
        gl_.EnableVertexAttribArray(0);
        gl_.EnableVertexAttribArray(1);
        gl_.VertexAttribPointer(0, 3, gl::GL_FLOAT, gl::GL_FALSE,
                               static_cast<gl::GLsizei>(sizeof(LineVertex)),
                               reinterpret_cast<const void *>(offsetof(LineVertex, x)));
        gl_.VertexAttribPointer(1, 4, gl::GL_FLOAT, gl::GL_FALSE,
                               static_cast<gl::GLsizei>(sizeof(LineVertex)),
                               reinterpret_cast<const void *>(offsetof(LineVertex, r)));
        static const float kIdentity[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
        gl_.UniformMatrix4fv(uniformViewProj_, 1, gl::GL_FALSE, kIdentity);
        gl_.Disable(gl::GL_SCISSOR_TEST);
        gl_.Disable(gl::GL_CULL_FACE);
        gl_.Disable(gl::GL_TEXTURE_2D);
        gl_.Enable(gl::GL_BLEND);
        gl_.BlendFunc(gl::GL_SRC_ALPHA, gl::GL_ONE_MINUS_SRC_ALPHA);
        gl_.Disable(gl::GL_DEPTH_TEST);
        gl_.DepthMask(gl::GL_FALSE);
        if (lineWidth > 0.f) gl_.LineWidth(lineWidth);
        draw(verts);
        saved.restore(gl_);
    }

    /** Number of line vertices queued by the last renderFrame() call. */
    std::size_t lastVertexCount() const { return lastVertexCount_; }

private:
    struct GlState {
        gl::GLint program = 0;
        gl::GLint arrayBuffer = 0;
        gl::GLint depthFunc = 0;
        gl::GLint blendSrcRgb = 0, blendDstRgb = 0, blendSrcAlpha = 0, blendDstAlpha = 0;
        gl::GLboolean depthTest = 0, depthMask = 1, blend = 0, cullFace = 0, scissor = 0;
        gl::GLfloat lineWidth = 1.f;

        struct Attrib {
            gl::GLint enabled = 0, size = 4, type = gl::GL_FLOAT, stride = 0,
                      normalized = 0, buffer = 0;
            void *pointer = nullptr;
        } attrib[2];

        void save(const gl::Api &g) {
            g.GetIntegerv(gl::GL_CURRENT_PROGRAM, &program);
            g.GetIntegerv(gl::GL_ARRAY_BUFFER_BINDING, &arrayBuffer);
            g.GetIntegerv(gl::GL_DEPTH_FUNC, &depthFunc);
            g.GetIntegerv(gl::GL_BLEND_SRC_RGB, &blendSrcRgb);
            g.GetIntegerv(gl::GL_BLEND_DST_RGB, &blendDstRgb);
            g.GetIntegerv(gl::GL_BLEND_SRC_ALPHA, &blendSrcAlpha);
            g.GetIntegerv(gl::GL_BLEND_DST_ALPHA, &blendDstAlpha);
            g.GetBooleanv(gl::GL_DEPTH_TEST, &depthTest);
            g.GetBooleanv(gl::GL_DEPTH_WRITEMASK, &depthMask);
            g.GetBooleanv(gl::GL_BLEND, &blend);
            g.GetBooleanv(gl::GL_CULL_FACE, &cullFace);
            g.GetBooleanv(gl::GL_SCISSOR_TEST, &scissor);
            g.GetFloatv(gl::GL_LINE_WIDTH, &lineWidth);
            for (gl::GLuint i = 0; i < 2; ++i) {
                Attrib &a = attrib[i];
                g.GetVertexAttribiv(i, gl::GL_VERTEX_ATTRIB_ARRAY_ENABLED, &a.enabled);
                g.GetVertexAttribiv(i, gl::GL_VERTEX_ATTRIB_ARRAY_SIZE, &a.size);
                g.GetVertexAttribiv(i, gl::GL_VERTEX_ATTRIB_ARRAY_TYPE, &a.type);
                g.GetVertexAttribiv(i, gl::GL_VERTEX_ATTRIB_ARRAY_STRIDE, &a.stride);
                g.GetVertexAttribiv(i, gl::GL_VERTEX_ATTRIB_ARRAY_NORMALIZED, &a.normalized);
                g.GetVertexAttribiv(i, gl::GL_VERTEX_ATTRIB_ARRAY_BUFFER_BINDING, &a.buffer);
                g.GetVertexAttribPointerv(i, gl::GL_VERTEX_ATTRIB_ARRAY_POINTER, &a.pointer);
            }
        }

        void restore(const gl::Api &g) const {
            g.UseProgram(static_cast<gl::GLuint>(program));
            g.BindBuffer(gl::GL_ARRAY_BUFFER, static_cast<gl::GLuint>(arrayBuffer));
            g.DepthFunc(static_cast<gl::GLenum>(depthFunc));
            g.BlendFunc(static_cast<gl::GLenum>(blendSrcRgb),
                        static_cast<gl::GLenum>(blendDstRgb));
            if (depthTest) g.Enable(gl::GL_DEPTH_TEST);
            else g.Disable(gl::GL_DEPTH_TEST);
            g.DepthMask(depthMask);
            if (blend) g.Enable(gl::GL_BLEND);
            else g.Disable(gl::GL_BLEND);
            if (cullFace) g.Enable(gl::GL_CULL_FACE);
            else g.Disable(gl::GL_CULL_FACE);
            if (scissor) g.Enable(gl::GL_SCISSOR_TEST);
            else g.Disable(gl::GL_SCISSOR_TEST);
            g.LineWidth(lineWidth);
            for (gl::GLuint i = 0; i < 2; ++i) {
                const Attrib &a = attrib[i];
                if (a.enabled) g.EnableVertexAttribArray(i);
                else g.DisableVertexAttribArray(i);
                g.BindBuffer(gl::GL_ARRAY_BUFFER, static_cast<gl::GLuint>(a.buffer));
                g.VertexAttribPointer(i, a.size, static_cast<gl::GLenum>(a.type),
                                      static_cast<gl::GLboolean>(a.normalized), a.stride,
                                      a.pointer);
            }
            g.BindBuffer(gl::GL_ARRAY_BUFFER, static_cast<gl::GLuint>(arrayBuffer));
        }
    };

    gl::GLuint compile(gl::GLenum type, const char *source) {
        const gl::GLuint sh = gl_.CreateShader(type);
        if (!sh) return 0;
        gl_.ShaderSource(sh, 1, &source, nullptr);
        gl_.CompileShader(sh);
        gl::GLint ok = 0;
        gl_.GetShaderiv(sh, gl::GL_COMPILE_STATUS, &ok);
        if (!ok) {
            gl::GLchar log[1024] = {};
            gl_.GetShaderInfoLog(sh, sizeof(log), nullptr, log);
            logShaderError(type, log);
            gl_.DeleteShader(sh);
            return 0;
        }
        return sh;
    }

    static void logShaderError(gl::GLenum type, const char *log) {
        std::fprintf(stderr, "[baritone-overlay] %s shader error: %s\n",
                     type == gl::GL_VERTEX_SHADER ? "vertex" : "fragment", log);
    }
    static void logProgramError(gl::GLuint program) {
        (void)program;
        std::fprintf(stderr, "[baritone-overlay] program link failed\n");
    }

    void draw(const std::vector<LineVertex> &verts) {
        gl_.BufferData(gl::GL_ARRAY_BUFFER,
                       static_cast<gl::GLsizeiptr>(verts.size() * sizeof(LineVertex)),
                       verts.data(), gl::GL_DYNAMIC_DRAW);
        gl_.DrawArrays(gl::GL_LINES, 0, static_cast<gl::GLsizei>(verts.size()));
        lastVertexCount_ = verts.size();
    }

    bool visible(const Vec3 &p, const OverlaySettings &s) const {
        if (s.maxDistance <= 0.f) return true;
        return length2(p - frameEye_) <= s.maxDistance * s.maxDistance;
    }

    void pushLine(const Vec3 &a, const Vec3 &b, const Color &c, bool depth) {
        auto &dst = depth ? depthVertices_ : overlayVertices_;
        dst.push_back({a.x, a.y, a.z, c.r, c.g, c.b, c.a});
        dst.push_back({b.x, b.y, b.z, c.r, c.g, c.b, c.a});
    }

    void buildPath(const OverlayFrame &frame, const OverlaySettings &s) {
        for (std::size_t i = 0; i + 1 < frame.pathCount; ++i) {
            const Vec3 &a = frame.pathPoints[i];
            const Vec3 &b = frame.pathPoints[i + 1];
            if (!visible(a, s) && !visible(b, s)) continue;
            const bool first = i == 0;
            const Color c = first ? s.nextSegmentColor : s.pathColor;
            pushLine(a, b, c, s.pathDepthTest);
            if (s.duplicateOnTop && s.pathDepthTest) { Color co = c; co.a = co.a < 0.22f ? co.a : 0.22f; pushLine(a, b, co, false); }
        }
    }

    void addBox(const BlockPos &p, const Color &c, bool depthTest,
                const OverlaySettings &s) {
        const float lo = -s.boxInflate;
        const float hi = 1.f + s.boxInflate;
        const Vec3 corners[8] = {
            {p.x + lo, p.y + lo, p.z + lo}, {p.x + hi, p.y + lo, p.z + lo},
            {p.x + hi, p.y + lo, p.z + hi}, {p.x + lo, p.y + lo, p.z + hi},
            {p.x + lo, p.y + hi, p.z + lo}, {p.x + hi, p.y + hi, p.z + lo},
            {p.x + hi, p.y + hi, p.z + hi}, {p.x + lo, p.y + hi, p.z + hi},
        };
        if (!visible(p.center(), s)) return;
        static constexpr int kEdges[12][2] = {
            {0, 1}, {1, 2}, {2, 3}, {3, 0}, // bottom
            {4, 5}, {5, 6}, {6, 7}, {7, 4}, // top
            {0, 4}, {1, 5}, {2, 6}, {3, 7}, // verticals
        };
        for (const auto &e : kEdges) {
            pushLine(corners[e[0]], corners[e[1]], c, depthTest);
            if (s.duplicateOnTop && depthTest) { Color co = c; co.a = co.a < 0.22f ? co.a : 0.22f; pushLine(corners[e[0]], corners[e[1]], co, false); }
        }
    }

    gl::Api gl_{};
    bool ready_ = false;
    gl::GLuint program_ = 0;
    gl::GLuint vbo_ = 0;
    gl::GLint uniformViewProj_ = -1;
    std::vector<LineVertex> depthVertices_;
    std::vector<LineVertex> overlayVertices_;
    std::size_t lastVertexCount_ = 0;
    Vec3 frameEye_{};
};

} // namespace render
} // namespace baritone
