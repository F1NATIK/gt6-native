#include "rsx/gl/gl.h"

#include "core/common.h"

#define GL_DEFINE(ret, name, args) PFN_##name name;
GL_FUNCS(GL_DEFINE)
#undef GL_DEFINE

bool gl_load_functions() {
    bool ok = true;
#define GL_LOAD(ret, name, args)                                    \
    name = (PFN_##name)(void*)wglGetProcAddress(#name);             \
    if (!name) {                                                    \
        LOGE("OpenGL: missing %s", #name);                          \
        ok = false;                                                 \
    }
    GL_FUNCS(GL_LOAD)
#undef GL_LOAD
    return ok;
}
