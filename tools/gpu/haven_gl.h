// haven-local: minimal OpenGL 4.3 loader for the GPU GS & native GL renderers (no GL headers needed).
#pragma once
#include <cstddef>
#include <cstdint>

typedef unsigned int GLenum; typedef unsigned int GLuint; typedef int GLint; typedef int GLsizei;
typedef unsigned char GLboolean; typedef unsigned int GLbitfield; typedef char GLchar; typedef float GLfloat;
typedef ptrdiff_t GLsizeiptr; typedef ptrdiff_t GLintptr; typedef struct __GLsync *GLsync; typedef uint64_t GLuint64;

#ifdef _WIN32
#define HAVEN_GLAPI __stdcall
#else
#define HAVEN_GLAPI
#endif

enum : GLenum
{
    HGL_FALSE = 0, HGL_TRUE = 1,
    HGL_VERTEX_SHADER = 0x8B31, HGL_FRAGMENT_SHADER = 0x8B30, HGL_COMPUTE_SHADER = 0x91B9,
    HGL_COMPILE_STATUS = 0x8B81, HGL_LINK_STATUS = 0x8B82, HGL_INFO_LOG_LENGTH = 0x8B84,
    HGL_ARRAY_BUFFER = 0x8892, HGL_SHADER_STORAGE_BUFFER = 0x90D2,
    HGL_COPY_READ_BUFFER = 0x8F36, HGL_COPY_WRITE_BUFFER = 0x8F37,
    HGL_DYNAMIC_DRAW = 0x88E8, HGL_STREAM_DRAW = 0x88E0, HGL_DYNAMIC_READ = 0x88E9,
    HGL_STATIC_DRAW = 0x88E4, HGL_DYNAMIC_COPY = 0x88EA, HGL_STREAM_READ = 0x88E1,
    HGL_SHADER_STORAGE_BARRIER_BIT = 0x00002000, HGL_BUFFER_UPDATE_BARRIER_BIT = 0x00000200,
    HGL_TEXTURE_FETCH_BARRIER_BIT = 0x00000008, HGL_SHADER_IMAGE_ACCESS_BARRIER_BIT = 0x00000020,
    HGL_FRAMEBUFFER_BARRIER_BIT = 0x00000400, HGL_ALL_BARRIER_BITS = 0xFFFFFFFF,
    HGL_VERSION = 0x1F02, HGL_RENDERER = 0x1F01, HGL_VENDOR = 0x1F00, HGL_NO_ERROR = 0,
    HGL_R32UI = 0x8236, HGL_RGBA8 = 0x8058, HGL_DEPTH_COMPONENT32F = 0x8CAC, HGL_DEPTH32F_STENCIL8 = 0x8CAD,
    HGL_DEPTH_COMPONENT = 0x1902, HGL_DEPTH_STENCIL_TEXTURE_MODE = 0x90EA,
    HGL_RED_INTEGER = 0x8D94, HGL_RGBA = 0x1908, HGL_UNSIGNED_INT = 0x1405, HGL_FLOAT = 0x1406, HGL_UNSIGNED_BYTE = 0x1401,
    HGL_MAP_READ_BIT = 0x0001, HGL_SYNC_GPU_COMMANDS_COMPLETE = 0x9117,
    HGL_SYNC_FLUSH_COMMANDS_BIT = 0x00000001, HGL_TIMEOUT_EXPIRED = 0x911B,
    HGL_ALREADY_SIGNALED = 0x911A, HGL_CONDITION_SATISFIED = 0x911C,
    HGL_TIME_ELAPSED = 0x88BF, HGL_TIMESTAMP = 0x8E28, HGL_QUERY_RESULT = 0x8866, HGL_QUERY_RESULT_AVAILABLE = 0x8867,
    // Graphics pipeline enums
    HGL_TRIANGLES = 0x0004,
    HGL_TEXTURE_2D = 0x0DE1, HGL_TEXTURE_2D_MULTISAMPLE = 0x9100, HGL_TEXTURE0 = 0x84C0, HGL_TEXTURE1 = 0x84C1,
    HGL_TEXTURE_MIN_FILTER = 0x2801, HGL_TEXTURE_MAG_FILTER = 0x2800,
    HGL_TEXTURE_WRAP_S = 0x2802, HGL_TEXTURE_WRAP_T = 0x2803,
    HGL_NEAREST = 0x2600, HGL_LINEAR = 0x2601, HGL_LINEAR_MIPMAP_LINEAR = 0x2703,
    HGL_TEXTURE_MAX_ANISOTROPY_EXT = 0x84FE, HGL_MAX_TEXTURE_MAX_ANISOTROPY_EXT = 0x84FF,
    HGL_REPEAT = 0x2901, HGL_CLAMP_TO_EDGE = 0x812F,
    HGL_FRAMEBUFFER = 0x8D40, HGL_READ_FRAMEBUFFER = 0x8CA8, HGL_DRAW_FRAMEBUFFER = 0x8CA9,
    HGL_RENDERBUFFER = 0x8D41, HGL_MAX_SAMPLES = 0x8D57, HGL_MULTISAMPLE = 0x809D,
    HGL_COLOR_ATTACHMENT0 = 0x8CE0, HGL_DEPTH_ATTACHMENT = 0x8D00, HGL_DEPTH_STENCIL_ATTACHMENT = 0x821A,
    HGL_FRAMEBUFFER_COMPLETE = 0x8CD5,
    HGL_DEPTH_TEST = 0x0B71, HGL_STENCIL_TEST = 0x0B90, HGL_SCISSOR_TEST = 0x0C11, HGL_BLEND = 0x0BE2, HGL_CULL_FACE = 0x0B44,
    HGL_DEPTH_BUFFER_BIT = 0x00000100, HGL_STENCIL_BUFFER_BIT = 0x00000400, HGL_COLOR_BUFFER_BIT = 0x00004000,
    HGL_KEEP = 0x1E00, HGL_REPLACE = 0x1E01, HGL_INCR = 0x1E02, HGL_DECR = 0x1E03, HGL_INVERT = 0x150A,
    HGL_DEPTH_CLAMP = 0x864F,
    HGL_NEVER = 0x0200, HGL_LESS = 0x0201, HGL_EQUAL = 0x0202, HGL_LEQUAL = 0x0203,
    HGL_GREATER = 0x0204, HGL_NOTEQUAL = 0x0205, HGL_GEQUAL = 0x0206, HGL_ALWAYS = 0x0207,
    HGL_ZERO = 0, HGL_ONE = 1,
    HGL_SRC_COLOR = 0x0300, HGL_ONE_MINUS_SRC_COLOR = 0x0301,
    HGL_SRC_ALPHA = 0x0302, HGL_ONE_MINUS_SRC_ALPHA = 0x0303,
    HGL_DST_ALPHA = 0x0304, HGL_ONE_MINUS_DST_ALPHA = 0x0305,
    HGL_DST_COLOR = 0x0306, HGL_ONE_MINUS_DST_COLOR = 0x0307,
    HGL_SRC1_COLOR = 0x88F9, HGL_ONE_MINUS_SRC1_COLOR = 0x88FA,
    HGL_SRC1_ALPHA = 0x8589, HGL_ONE_MINUS_SRC1_ALPHA = 0x88FB,
    HGL_FUNC_ADD = 0x8006, HGL_FUNC_SUBTRACT = 0x800A, HGL_FUNC_REVERSE_SUBTRACT = 0x800B,
    HGL_WRITE_ONLY = 0x88B9, HGL_READ_ONLY = 0x88B8, HGL_READ_WRITE = 0x88BA,
};

#define HAVEN_GL_FUNCS(X)                                                                                         \
    X(GLuint, CreateShader, (GLenum))                                                                             \
    X(void, ShaderSource, (GLuint, GLsizei, const GLchar *const *, const GLint *))                               \
    X(void, CompileShader, (GLuint))                                                                              \
    X(void, GetShaderiv, (GLuint, GLenum, GLint *))                                                               \
    X(void, GetShaderInfoLog, (GLuint, GLsizei, GLsizei *, GLchar *))                                             \
    X(void, DeleteShader, (GLuint))                                                                               \
    X(GLuint, CreateProgram, ())                                                                                  \
    X(void, AttachShader, (GLuint, GLuint))                                                                       \
    X(void, LinkProgram, (GLuint))                                                                                \
    X(void, GetProgramiv, (GLuint, GLenum, GLint *))                                                              \
    X(void, GetProgramInfoLog, (GLuint, GLsizei, GLsizei *, GLchar *))                                            \
    X(void, UseProgram, (GLuint))                                                                                 \
    X(void, DeleteProgram, (GLuint))                                                                              \
    X(GLint, GetUniformLocation, (GLuint, const GLchar *))                                                        \
    X(void, Uniform1i, (GLint, GLint))                                                                            \
    X(void, Uniform2i, (GLint, GLint, GLint))                                                                     \
    X(void, Uniform1ui, (GLint, GLuint))                                                                          \
    X(void, Uniform4ui, (GLint, GLuint, GLuint, GLuint, GLuint))                                                  \
    X(void, Uniform1uiv, (GLint, GLsizei, const GLuint *))                                                        \
    X(void, Uniform1f, (GLint, GLfloat))                                                                          \
    X(void, Uniform2f, (GLint, GLfloat, GLfloat))                                                                 \
    X(void, Uniform4f, (GLint, GLfloat, GLfloat, GLfloat, GLfloat))                                               \
    X(void, GenBuffers, (GLsizei, GLuint *))                                                                      \
    X(void, DeleteBuffers, (GLsizei, const GLuint *))                                                             \
    X(void, BindBuffer, (GLenum, GLuint))                                                                         \
    X(void, BufferData, (GLenum, GLsizeiptr, const void *, GLenum))                                               \
    X(void, BufferSubData, (GLenum, GLintptr, GLsizeiptr, const void *))                                          \
    X(void, GetBufferSubData, (GLenum, GLintptr, GLsizeiptr, void *))                                             \
    X(void, BindBufferBase, (GLenum, GLuint, GLuint))                                                             \
    X(void, BindBufferRange, (GLenum, GLuint, GLuint, GLintptr, GLsizeiptr))                                      \
    X(void, CopyBufferSubData, (GLenum, GLenum, GLintptr, GLintptr, GLsizeiptr))                                  \
    X(void, ClearBufferSubData, (GLenum, GLenum, GLintptr, GLsizeiptr, GLenum, GLenum, const void *))              \
    X(void, DispatchCompute, (GLuint, GLuint, GLuint))                                                            \
    X(void, MemoryBarrier, (GLbitfield))                                                                          \
    X(void, Finish, ())                                                                                           \
    X(void, Flush, ())                                                                                            \
    X(GLenum, GetError, ())                                                                                       \
    X(GLsync, FenceSync, (GLenum, GLbitfield))                                                                    \
    X(GLenum, ClientWaitSync, (GLsync, GLbitfield, GLuint64))                                                     \
    X(void, WaitSync, (GLsync, GLbitfield, GLuint64))                                                             \
    X(void, DeleteSync, (GLsync))                                                                                 \
    X(void, GenQueries, (GLsizei, GLuint *))                                                                      \
    X(void, BeginQuery, (GLenum, GLuint))                                                                         \
    X(void, EndQuery, (GLenum))                                                                                   \
    X(void, QueryCounter, (GLuint, GLenum))                                                                       \
    X(void, GetQueryObjectiv, (GLuint, GLenum, GLint *))                                                          \
    X(void, GetQueryObjectui64v, (GLuint, GLenum, GLuint64 *))                                                    \
    X(const unsigned char *, GetString, (GLenum))                                                                 \
    X(void, GenVertexArrays, (GLsizei, GLuint *))                                                                 \
    X(void, BindVertexArray, (GLuint))                                                                            \
    X(void, EnableVertexAttribArray, (GLuint))                                                                    \
    X(void, VertexAttribPointer, (GLuint, GLint, GLenum, GLboolean, GLsizei, const void *))                       \
    X(void, VertexAttribIPointer, (GLuint, GLint, GLenum, GLsizei, const void *))                                 \
    X(void, DrawArrays, (GLenum, GLint, GLsizei))                                                                 \
    X(void, GenFramebuffers, (GLsizei, GLuint *))                                                                 \
    X(void, DeleteFramebuffers, (GLsizei, const GLuint *))                                                        \
    X(void, BindFramebuffer, (GLenum, GLuint))                                                                    \
    X(void, FramebufferTexture2D, (GLenum, GLenum, GLenum, GLuint, GLint))                                        \
    X(GLenum, CheckFramebufferStatus, (GLenum))                                                                   \
    X(void, Viewport, (GLint, GLint, GLsizei, GLsizei))                                                           \
    X(void, Scissor, (GLint, GLint, GLsizei, GLsizei))                                                            \
    X(void, Enable, (GLenum))                                                                                     \
    X(void, Disable, (GLenum))                                                                                    \
    X(void, DepthFunc, (GLenum))                                                                                  \
    X(void, DepthMask, (GLboolean))                                                                               \
    X(void, StencilFunc, (GLenum, GLint, GLuint))                                                                 \
    X(void, StencilOp, (GLenum, GLenum, GLenum))                                                                  \
    X(void, StencilMask, (GLuint))                                                                                \
    X(void, ClearColor, (GLfloat, GLfloat, GLfloat, GLfloat))                                                     \
    X(void, ClearStencil, (GLint))                                                                                \
    X(void, Clear, (GLbitfield))                                                                                  \
    X(void, ColorMask, (GLboolean, GLboolean, GLboolean, GLboolean))                                              \
    X(void, BlendFuncSeparate, (GLenum, GLenum, GLenum, GLenum))                                                  \
    X(void, BlendEquationSeparate, (GLenum, GLenum))                                                              \
    X(void, GenTextures, (GLsizei, GLuint *))                                                                     \
    X(void, DeleteTextures, (GLsizei, const GLuint *))                                                            \
    X(void, BindTexture, (GLenum, GLuint))                                                                        \
    X(void, ActiveTexture, (GLenum))                                                                              \
    X(void, TexStorage2D, (GLenum, GLsizei, GLenum, GLsizei, GLsizei))                                            \
    X(void, TexStorage2DMultisample, (GLenum, GLsizei, GLenum, GLsizei, GLsizei, GLboolean))                      \
    X(void, TexSubImage2D, (GLenum, GLint, GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, const void *))         \
    X(void, TexParameteri, (GLenum, GLenum, GLint))                                                               \
    X(void, TexParameterf, (GLenum, GLenum, GLfloat))                                                             \
    X(void, GenerateMipmap, (GLenum))                                                                             \
    X(void, GenRenderbuffers, (GLsizei, GLuint *))                                                                \
    X(void, DeleteRenderbuffers, (GLsizei, const GLuint *))                                                       \
    X(void, BindRenderbuffer, (GLenum, GLuint))                                                                   \
    X(void, RenderbufferStorageMultisample, (GLenum, GLsizei, GLenum, GLsizei, GLsizei))                          \
    X(void, FramebufferRenderbuffer, (GLenum, GLenum, GLenum, GLuint))                                            \
    X(void, BlitFramebuffer, (GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLint, GLbitfield, GLenum))        \
    X(void, GetIntegerv, (GLenum, GLint *))                                                                       \
    X(void, GetFloatv, (GLenum, GLfloat *))                                                                       \
    X(void, BindImageTexture, (GLuint, GLuint, GLint, GLboolean, GLint, GLenum, GLenum))

struct HavenGL
{
#define HAVEN_GL_DECLARE(ret, name, args) ret(HAVEN_GLAPI *name) args = nullptr;
    HAVEN_GL_FUNCS(HAVEN_GL_DECLARE)
#undef HAVEN_GL_DECLARE

    // getProc: glfwGetProcAddress / eglGetProcAddress. Returns false if anything is missing.
    template <typename GetProc>
    bool load(GetProc &&getProc, const char **missing)
    {
#define HAVEN_GL_LOAD(ret, name, args)                                                  \
    name = reinterpret_cast<ret(HAVEN_GLAPI *) args>(getProc("gl" #name));              \
    if (!name)                                                                           \
    {                                                                                    \
        if (missing) *missing = "gl" #name;                                              \
        return false;                                                                    \
    }
        HAVEN_GL_FUNCS(HAVEN_GL_LOAD)
#undef HAVEN_GL_LOAD
        return true;
    }
};
