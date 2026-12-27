#include "gl_util.h"

#include <cstring>
#include <sstream>
#include <stdexcept>

#include "assets.h"
#include "stb_image.h"

// One lookup, at the first picture: what this machine will draw a float picture onto.
// A phone is free to refuse float framebuffers, and then the game runs on plain bytes,
// a little plainer, instead of dying before its first room.
struct Floatness { bool full = false, half = false; };

static Floatness floatness() {
    static const Floatness have = [] {
        Floatness f;
#ifdef WATER_GLES
        GLint major = 0, minor = 0;
        glGetIntegerv(GL_MAJOR_VERSION, &major);
        glGetIntegerv(GL_MINOR_VERSION, &minor);
        if (major > 3 || (major == 3 && minor >= 2)) f.full = f.half = true;  // GLES 3.2 keeps the floats to itself
        else {
            const char* list = reinterpret_cast<const char*>(glGetString(GL_EXTENSIONS));
            if (list) {
                f.full = std::strstr(list, "EXT_color_buffer_float") != nullptr;
                f.half = f.full || std::strstr(list, "EXT_color_buffer_half_float") != nullptr;
            }
        }
#else
        f.full = f.half = true;
#endif
        return f;
    }();
    return have;
}

// GLES is strict about what may be paired with what. Desktop GL forgives; a phone does not.
static GLenum sizedType(GLenum internal) {
    switch (internal) {
        case GL_RGBA8: case GL_RGB8: case GL_R8: case GL_SRGB8_ALPHA8:
            return GL_UNSIGNED_BYTE;
        default:
            return GL_FLOAT;  // the float kinds, and the depth
    }
}

static GLenum sizedFormat(GLenum internal) {
    switch (internal) {
        case GL_R8: case GL_R16F: return GL_RED;
        case GL_RG16F: return GL_RG;
        case GL_R11F_G11F_B10F: return GL_RGB;
        default: return GL_RGBA;
    }
}

// What a framebuffer here will take, choosing plainer colors when floats are refused.
static GLenum renderable(GLenum internal) {
    const Floatness f = floatness();
    switch (internal) {
        case GL_RGBA16F: case GL_RGB16F:
            return f.full || f.half ? internal : GL_RGBA8;
        case GL_R11F_G11F_B10F:
            return f.full ? internal : (f.half ? GL_RGBA16F : GL_RGBA8);
        default:
            return internal;
    }
}

static std::string source(const std::string& name) {
    std::istringstream in(asset("assets/shaders/" + name + ".glsl"));
    std::string out, line;
    while (std::getline(in, line)) {
        if (line.rfind("#include \"", 0) == 0) {
            const std::string file = line.substr(10, line.find('"', 10) - 10);
            out += source(file.substr(0, file.rfind(".glsl")));
        } else {
            out += line + "\n";
        }
    }
    return out;
}

static GLuint compile(GLenum type, const std::string& name) {
#ifdef WATER_GLES
    // A phone wants its own version, and a size for everything: some of the light comes
    // through textures, and the low default would flatten it.
    const std::string text = "#version 300 es\n"
                             "precision highp float;\nprecision highp int;\n"
                             "precision highp sampler2D;\nprecision highp sampler3D;\n"
                             "precision highp sampler2DArray;\n" + source(name);
#else
    const std::string text = "#version 330 core\n" + source(name);
#endif
    const char* c = text.c_str();
    const GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &c, nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[4096];
        glGetShaderInfoLog(s, sizeof log, nullptr, log);
        throw std::runtime_error("shader " + name + ":\n" + log);
    }
    return s;
}

Shader::Shader(const std::string& vert, const std::string& frag) {
    const GLuint v = compile(GL_VERTEX_SHADER, vert), f = compile(GL_FRAGMENT_SHADER, frag);
    id_ = glCreateProgram();
    glAttachShader(id_, v);
    glAttachShader(id_, f);
    glLinkProgram(id_);
    GLint ok = 0;
    glGetProgramiv(id_, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[4096];
        glGetProgramInfoLog(id_, sizeof log, nullptr, log);
        throw std::runtime_error("linking " + vert + " + " + frag + ":\n" + log);
    }
    glDeleteShader(v);
    glDeleteShader(f);
}

GLint Shader::at(const char* name) {
    auto [it, fresh] = where_.try_emplace(name, -1);
    if (fresh) it->second = glGetUniformLocation(id_, name);
    return it->second;
}

void Shader::bind(const char* name, int unit, GLuint tex, GLenum target) {
    glActiveTexture(GL_TEXTURE0 + unit);
    glBindTexture(target, tex);
    set(name, unit);
}

GLuint texture2D(int w, int h, GLenum internal, GLenum format, GLenum type, const void* data, GLint filter, GLint wrap) {
    GLuint t;
    glGenTextures(1, &t);
    glBindTexture(GL_TEXTURE_2D, t);
    glTexImage2D(GL_TEXTURE_2D, 0, static_cast<GLint>(internal), w, h, 0, format, type, data);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter == GL_NEAREST ? GL_NEAREST : GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, wrap);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, wrap);
    return t;
}

void Target::make(int width, int height, std::vector<GLenum> formats, bool withDepth) {
    free();
    w = width;
    h = height;
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    std::vector<GLenum> bufs;
    for (size_t k = 0; k < formats.size(); ++k) {
        const GLenum internal = renderable(formats[k]);
        color[k] = texture2D(w, h, internal, sizedFormat(internal), sizedType(internal), nullptr, GL_LINEAR, GL_CLAMP_TO_EDGE);
        const GLenum slot = GL_COLOR_ATTACHMENT0 + static_cast<GLenum>(k);
        glFramebufferTexture2D(GL_FRAMEBUFFER, slot, GL_TEXTURE_2D, color[k], 0);
        bufs.push_back(slot);
    }
    if (withDepth) {
        depth = texture2D(w, h, GL_DEPTH_COMPONENT32F, GL_DEPTH_COMPONENT, GL_FLOAT, nullptr, GL_NEAREST, GL_CLAMP_TO_EDGE);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, depth, 0);
    }
    if (bufs.empty()) {
        const GLenum none = GL_NONE;
        glDrawBuffers(1, &none);
        glReadBuffer(GL_NONE);
    } else {
        glDrawBuffers(static_cast<GLsizei>(bufs.size()), bufs.data());
    }
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        std::ostringstream why;
        why << std::hex << "framebuffer not supported:";
        for (GLenum f : formats) why << " " << f;
        throw std::runtime_error(why.str());
    }
}

void Target::use() const {
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glViewport(0, 0, w, h);
}

void Target::free() {
    if (!fbo) return;
    glDeleteFramebuffers(1, &fbo);
    glDeleteTextures(3, color);
    if (depth) glDeleteTextures(1, &depth);
    *this = {};
}

void drawFullscreen() {
    static GLuint vao = 0;
    if (!vao) glGenVertexArrays(1, &vao);
    glBindVertexArray(vao);
    glDrawArrays(GL_TRIANGLES, 0, 3);
}

void drawTo(int attachments) {
#ifdef WATER_GLES
    // A phone cannot mask one attachment at a time, but listing the buffers does the same work.
    static const GLenum all[3] = {GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1, GL_COLOR_ATTACHMENT2};
    glDrawBuffers(attachments, all);
#else
    (void)attachments;
#endif
}

GLuint picture(const std::string& path) {
    const std::string file = asset(path);
    int w = 0, h = 0, n = 0;
    unsigned char* data = stbi_load_from_memory(reinterpret_cast<const unsigned char*>(file.data()), static_cast<int>(file.size()), &w, &h, &n, 3);
    if (!data) throw std::runtime_error("cannot read " + path);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    const GLuint t = texture2D(w, h, GL_RGB8, GL_RGB, GL_UNSIGNED_BYTE, data, GL_LINEAR_MIPMAP_LINEAR, GL_CLAMP_TO_EDGE);
    glGenerateMipmap(GL_TEXTURE_2D);
    stbi_image_free(data);
    return t;
}
