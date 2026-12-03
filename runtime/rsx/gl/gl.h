// Minimal OpenGL 4.5 core loader (opengl32 exports 1.1; everything newer via wglGetProcAddress).
#pragma once
#include <windows.h>
#include <GL/gl.h>

#include <cstddef>
#include <cstdint>

typedef char GLchar;
typedef ptrdiff_t GLintptr;
typedef ptrdiff_t GLsizeiptr;
typedef uint64_t GLuint64;
typedef void(APIENTRY* GLDEBUGPROC)(GLenum, GLenum, GLuint, GLenum, GLsizei, const GLchar*, const void*);

#define GL_ARRAY_BUFFER 0x8892
#define GL_ELEMENT_ARRAY_BUFFER 0x8893
#define GL_UNIFORM_BUFFER 0x8A11
#define GL_SHADER_STORAGE_BUFFER 0x90D2
#define GL_TEXTURE_BUFFER 0x8C2A
#define GL_STREAM_DRAW 0x88E0
#define GL_DYNAMIC_DRAW 0x88E8
#define GL_STATIC_DRAW 0x88E4
#define GL_FRAGMENT_SHADER 0x8B30
#define GL_VERTEX_SHADER 0x8B31
#define GL_COMPILE_STATUS 0x8B81
#define GL_LINK_STATUS 0x8B82
#define GL_SHADER_TYPE 0x8B4F
#define GL_INFO_LOG_LENGTH 0x8B84
#define GL_FRAMEBUFFER 0x8D40
#define GL_READ_FRAMEBUFFER 0x8CA8
#define GL_DRAW_FRAMEBUFFER 0x8CA9
#define GL_COLOR_ATTACHMENT0 0x8CE0
#define GL_DEPTH_ATTACHMENT 0x8D00
#define GL_STENCIL_ATTACHMENT 0x8D20
#define GL_DEPTH_STENCIL_ATTACHMENT 0x821A
#define GL_FRAMEBUFFER_COMPLETE 0x8CD5
#define GL_DEPTH24_STENCIL8 0x88F0
#define GL_DEPTH_STENCIL 0x84F9
#define GL_UNSIGNED_INT_24_8 0x84FA
#define GL_DEPTH_COMPONENT16 0x81A5
#define GL_DEPTH_COMPONENT24 0x81A6
#define GL_RGBA8 0x8058
#define GL_RGBA16F 0x881A
#define GL_RGBA32F 0x8814
#define GL_R32F 0x822E
#define GL_RG16F 0x822F
#define GL_R16F 0x822D
#define GL_RGB565 0x8D62
#define GL_RGB5_A1 0x8057
#define GL_RGBA4 0x8056
#define GL_R8 0x8229
#define GL_RG8 0x822B
#define GL_RED 0x1903
#define GL_RG 0x8227
#define GL_BGRA 0x80E1
#define GL_HALF_FLOAT 0x140B
#define GL_UNSIGNED_INT_8_8_8_8 0x8035
#define GL_UNSIGNED_INT_8_8_8_8_REV 0x8367
#define GL_UNSIGNED_SHORT_5_6_5 0x8363
#define GL_UNSIGNED_SHORT_1_5_5_5_REV 0x8366
#define GL_UNSIGNED_SHORT_4_4_4_4 0x8033
#define GL_UNSIGNED_SHORT_5_5_5_1 0x8034
#define GL_COMPRESSED_RGBA_S3TC_DXT1_EXT 0x83F1
#define GL_COMPRESSED_RGBA_S3TC_DXT3_EXT 0x83F2
#define GL_COMPRESSED_RGBA_S3TC_DXT5_EXT 0x83F3
#define GL_TEXTURE0 0x84C0
#define GL_TEXTURE_CUBE_MAP 0x8513
#define GL_TEXTURE_CUBE_MAP_POSITIVE_X 0x8515
#define GL_TEXTURE_3D 0x806F
#define GL_TEXTURE_WRAP_R 0x8072
#define GL_CLAMP_TO_EDGE 0x812F
#define GL_CLAMP_TO_BORDER 0x812D
#define GL_TEXTURE_BORDER_COLOR 0x1004
#define GL_MIRRORED_REPEAT 0x8370
#define GL_MIRROR_CLAMP_TO_EDGE 0x8743
#define GL_TEXTURE_MAX_LEVEL 0x813D
#define GL_TEXTURE_BASE_LEVEL 0x813C
#define GL_TEXTURE_LOD_BIAS 0x8501
#define GL_TEXTURE_MIN_LOD 0x813A
#define GL_TEXTURE_CUBE_MAP_SEAMLESS 0x884F
#define GL_LOWER_LEFT 0x8CA1
#define GL_ZERO_TO_ONE 0x935F
#define GL_TEXTURE_MAX_LOD 0x813B
#define GL_TEXTURE_MAX_ANISOTROPY 0x84FE
#define GL_TEXTURE_SWIZZLE_RGBA 0x8E46
#define GL_TEXTURE_COMPARE_MODE 0x884C
#define GL_TEXTURE_COMPARE_FUNC 0x884D
#define GL_COMPARE_REF_TO_TEXTURE 0x884E
#define GL_FUNC_ADD 0x8006
#define GL_FUNC_SUBTRACT 0x800A
#define GL_FUNC_REVERSE_SUBTRACT 0x800B
#define GL_MIN 0x8007
#define GL_MAX 0x8008
#define GL_CONSTANT_COLOR 0x8001
#define GL_ONE_MINUS_CONSTANT_COLOR 0x8002
#define GL_CONSTANT_ALPHA 0x8003
#define GL_ONE_MINUS_CONSTANT_ALPHA 0x8004
#define GL_INCR_WRAP 0x8507
#define GL_DECR_WRAP 0x8508
#define GL_PRIMITIVE_RESTART 0x8F9D
#define GL_PROGRAM_POINT_SIZE 0x8642
#define GL_DEBUG_OUTPUT 0x92E0
#define GL_DEBUG_OUTPUT_SYNCHRONOUS 0x8242
#define GL_UNPACK_ROW_LENGTH 0x0CF2
#define GL_MAP_WRITE_BIT 0x0002
#define GL_MAP_INVALIDATE_BUFFER_BIT 0x0008
#define GL_MAP_UNSYNCHRONIZED_BIT 0x0020
#define GL_DEPTH_CLAMP 0x864F
#define GL_FRAMEBUFFER_SRGB 0x8DB9
#define GL_NUM_EXTENSIONS 0x821D
#define GL_COMPLETION_STATUS_KHR 0x91B1
#define GL_PROGRAM_BINARY_RETRIEVABLE_HINT 0x8257
#define GL_PROGRAM_BINARY_LENGTH 0x8741
#define GL_PIXEL_PACK_BUFFER 0x88EB
#define GL_STREAM_READ 0x88E1
#define GL_MAP_READ_BIT 0x0001
#define GL_SYNC_GPU_COMMANDS_COMPLETE 0x9117
#define GL_SYNC_FLUSH_COMMANDS_BIT 0x00000001
#define GL_TIMEOUT_EXPIRED 0x911B
#define GL_WAIT_FAILED 0x911D
typedef struct __GLsync* GLsync;
#define GL_SAMPLES_PASSED 0x8914
#define GL_QUERY_RESULT 0x8866
#define GL_QUERY_RESULT_AVAILABLE 0x8867
#define GL_RENDERBUFFER 0x8D41
#define GL_MAX_SAMPLES 0x8D57

#define GL_FUNCS(X)                                                                                         \
    X(void, glGenBuffers, (GLsizei n, GLuint* b))                                                           \
    X(void, glDeleteBuffers, (GLsizei n, const GLuint* b))                                                  \
    X(void, glBindBuffer, (GLenum t, GLuint b))                                                             \
    X(void, glBufferData, (GLenum t, GLsizeiptr s, const void* d, GLenum u))                                \
    X(void, glBufferSubData, (GLenum t, GLintptr o, GLsizeiptr s, const void* d))                           \
    X(void, glBindBufferBase, (GLenum t, GLuint i, GLuint b))                                               \
    X(void, glBindBufferRange, (GLenum t, GLuint i, GLuint b, GLintptr o, GLsizeiptr s))                    \
    X(void, glGenVertexArrays, (GLsizei n, GLuint* a))                                                      \
    X(void, glBindVertexArray, (GLuint a))                                                                  \
    X(void, glVertexAttribPointer, (GLuint i, GLint s, GLenum t, GLboolean n, GLsizei st, const void* p))  \
    X(void, glVertexAttribIPointer, (GLuint i, GLint s, GLenum t, GLsizei st, const void* p))              \
    X(void, glBindVertexBuffer, (GLuint b, GLuint buf, GLintptr o, GLsizei st))                            \
    X(void, glClipControl, (GLenum o, GLenum d))                                                           \
    X(void, glTextureBarrier, (void))                                                                      \
    X(void, glVertexAttribFormat, (GLuint i, GLint s, GLenum t, GLboolean n, GLuint o))                    \
    X(void, glVertexAttribBinding, (GLuint i, GLuint b))                                                   \
    X(void, glEnableVertexAttribArray, (GLuint i))                                                          \
    X(void, glDisableVertexAttribArray, (GLuint i))                                                         \
    X(void, glVertexAttrib4f, (GLuint i, GLfloat x, GLfloat y, GLfloat z, GLfloat w))                       \
    X(void, glVertexAttribDivisor, (GLuint i, GLuint d))                                                    \
    X(GLuint, glCreateShader, (GLenum t))                                                                   \
    X(void, glDeleteShader, (GLuint s))                                                                     \
    X(void, glShaderSource, (GLuint s, GLsizei n, const GLchar* const* str, const GLint* len))              \
    X(void, glCompileShader, (GLuint s))                                                                    \
    X(void, glGetShaderiv, (GLuint s, GLenum p, GLint* v))                                                  \
    X(void, glGetShaderInfoLog, (GLuint s, GLsizei m, GLsizei* l, GLchar* log))                             \
    X(GLuint, glCreateProgram, (void))                                                                      \
    X(void, glDeleteProgram, (GLuint p))                                                                    \
    X(void, glAttachShader, (GLuint p, GLuint s))                                                           \
    X(void, glLinkProgram, (GLuint p))                                                                      \
    X(void, glGetProgramiv, (GLuint p, GLenum n, GLint* v))                                                 \
    X(void, glGetProgramInfoLog, (GLuint p, GLsizei m, GLsizei* l, GLchar* log))                            \
    X(void, glUseProgram, (GLuint p))                                                                       \
    X(GLint, glGetUniformLocation, (GLuint p, const GLchar* n))                                             \
    X(void, glUniform1i, (GLint l, GLint v))                                                                \
    X(void, glUniform4fv, (GLint l, GLsizei c, const GLfloat* v))                                           \
    X(void, glUniform1ui, (GLint l, GLuint v))                                                              \
    X(GLuint, glGetUniformBlockIndex, (GLuint p, const GLchar* n))                                          \
    X(void, glUniformBlockBinding, (GLuint p, GLuint i, GLuint b))                                          \
    X(void, glGenFramebuffers, (GLsizei n, GLuint* f))                                                      \
    X(void, glDeleteFramebuffers, (GLsizei n, const GLuint* f))                                             \
    X(void, glBindFramebuffer, (GLenum t, GLuint f))                                                        \
    X(void, glFramebufferTexture2D, (GLenum t, GLenum a, GLenum tt, GLuint tex, GLint l))                   \
    X(GLenum, glCheckFramebufferStatus, (GLenum t))                                                         \
    X(void, glBlitFramebuffer, (GLint a, GLint b, GLint c, GLint d, GLint e, GLint f, GLint g, GLint h, GLbitfield m, GLenum fl)) \
    X(void, glDrawBuffers, (GLsizei n, const GLenum* b))                                                    \
    X(void, glActiveTexture, (GLenum t))                                                                    \
    X(void, glTexStorage2D, (GLenum t, GLsizei l, GLenum f, GLsizei w, GLsizei h))                          \
    X(void, glTexStorage3D, (GLenum t, GLsizei l, GLenum f, GLsizei w, GLsizei h, GLsizei d))               \
    X(void, glTexSubImage3D, (GLenum t, GLint l, GLint x, GLint y, GLint z, GLsizei w, GLsizei h, GLsizei d, GLenum f, GLenum ty, const void* p)) \
    X(void, glCompressedTexSubImage2D, (GLenum t, GLint l, GLint x, GLint y, GLsizei w, GLsizei h, GLenum f, GLsizei s, const void* d)) \
    X(void, glCompressedTexSubImage3D, (GLenum t, GLint l, GLint x, GLint y, GLint z, GLsizei w, GLsizei h, GLsizei d, GLenum f, GLsizei s, const void* p)) \
    X(void, glGenerateMipmap, (GLenum t))                                                                   \
    X(void, glBlendFuncSeparate, (GLenum a, GLenum b, GLenum c, GLenum d))                                  \
    X(void, glBlendEquationSeparate, (GLenum a, GLenum b))                                                  \
    X(void, glBlendColor, (GLfloat r, GLfloat g, GLfloat b, GLfloat a))                                     \
    X(void, glColorMaski, (GLuint i, GLboolean r, GLboolean g, GLboolean b, GLboolean a))                   \
    X(void, glEnablei, (GLenum c, GLuint i))                                                                \
    X(void, glDisablei, (GLenum c, GLuint i))                                                               \
    X(void, glStencilFuncSeparate, (GLenum f, GLenum fn, GLint r, GLuint m))                                \
    X(void, glStencilOpSeparate, (GLenum f, GLenum a, GLenum b, GLenum c))                                  \
    X(void, glStencilMaskSeparate, (GLenum f, GLuint m))                                                    \
    X(void, glClearDepthf, (GLfloat d))                                                                     \
    X(void, glDepthRangef, (GLfloat n, GLfloat f))                                                          \
    X(void, glPrimitiveRestartIndex, (GLuint i))                                                            \
    X(void, glDebugMessageCallback, (GLDEBUGPROC cb, const void* u))                                        \
    X(void, glGenSamplers, (GLsizei n, GLuint* s))                                                          \
    X(void, glBindSampler, (GLuint u, GLuint s))                                                            \
    X(void, glSamplerParameteri, (GLuint s, GLenum p, GLint v))                                             \
    X(void, glSamplerParameterf, (GLuint s, GLenum p, GLfloat v))                                           \
    X(void, glSamplerParameterfv, (GLuint s, GLenum p, const GLfloat* v))                                   \
    X(void, glGetSamplerParameteriv, (GLuint s, GLenum p, GLint* v))                                        \
    X(void, glDrawElementsBaseVertex, (GLenum m, GLsizei c, GLenum t, const void* i, GLint b))              \
    X(void, glClearBufferfv, (GLenum b, GLint d, const GLfloat* v))                                         \
    X(void, glClearBufferfi, (GLenum b, GLint d, GLfloat dp, GLint s))                                      \
    X(void, glCopyImageSubData, (GLuint a, GLenum b, GLint c, GLint d, GLint e, GLint f, GLuint g, GLenum h, GLint i, GLint j, GLint k, GLint l, GLsizei w, GLsizei hh, GLsizei dd)) \
    X(void, glGetTextureImage, (GLuint t, GLint l, GLenum f, GLenum ty, GLsizei s, void* p))              \
    X(const GLubyte*, glGetStringi, (GLenum n, GLuint i))                                                   \
    X(void, glGetProgramBinary, (GLuint p, GLsizei b, GLsizei* l, GLenum* f, void* bin))                    \
    X(void, glProgramBinary, (GLuint p, GLenum f, const void* bin, GLsizei l))                              \
    X(void, glProgramParameteri, (GLuint p, GLenum n, GLint v))                                             \
    X(void*, glMapBufferRange, (GLenum t, GLintptr o, GLsizeiptr l, GLbitfield a))                           \
    X(GLboolean, glUnmapBuffer, (GLenum t))                                                                 \
    X(GLsync, glFenceSync, (GLenum c, GLbitfield f))                                                        \
    X(GLenum, glClientWaitSync, (GLsync s, GLbitfield f, GLuint64 t))                                       \
    X(void, glDeleteSync, (GLsync s))                                                                       \
    X(void, glGenQueries, (GLsizei n, GLuint* q))                                                           \
    X(void, glBeginQuery, (GLenum t, GLuint q))                                                             \
    X(void, glEndQuery, (GLenum t))                                                                         \
    X(void, glGetQueryObjectuiv, (GLuint q, GLenum p, GLuint* v))                                          \
    X(void, glGenRenderbuffers, (GLsizei n, GLuint* r))                                                     \
    X(void, glDeleteRenderbuffers, (GLsizei n, const GLuint* r))                                            \
    X(void, glBindRenderbuffer, (GLenum t, GLuint r))                                                       \
    X(void, glRenderbufferStorageMultisample, (GLenum t, GLsizei s, GLenum f, GLsizei w, GLsizei h))         \
    X(void, glFramebufferRenderbuffer, (GLenum t, GLenum a, GLenum rt, GLuint r))

#define GL_DECLARE(ret, name, args) typedef ret(APIENTRY* PFN_##name) args; extern PFN_##name name;
GL_FUNCS(GL_DECLARE)
#undef GL_DECLARE

bool gl_load_functions();
