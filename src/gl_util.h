#pragma once
#include <string>
#include <unordered_map>
#include <vector>

#include <gl.h>
#include <glm/glm.hpp>

class Shader {
public:
    Shader() = default;
    Shader(const std::string& vert, const std::string& frag);  // names in assets/shaders, without .glsl
    void use() const { glUseProgram(id_); }
    void set(const char* name, int v) { glUniform1i(at(name), v); }
    void set(const char* name, float v) { glUniform1f(at(name), v); }
    void set(const char* name, glm::vec2 v) { glUniform2fv(at(name), 1, &v.x); }
    void set(const char* name, glm::vec3 v) { glUniform3fv(at(name), 1, &v.x); }
    void set(const char* name, glm::vec4 v) { glUniform4fv(at(name), 1, &v.x); }
    void set(const char* name, const glm::mat4& v) { glUniformMatrix4fv(at(name), 1, GL_FALSE, &v[0][0]); }
    void set(const char* name, const std::vector<glm::mat4>& v) { glUniformMatrix4fv(at(name), static_cast<GLsizei>(v.size()), GL_FALSE, &v[0][0][0]); }
    void bind(const char* name, int unit, GLuint tex, GLenum target = GL_TEXTURE_2D);

private:
    GLint at(const char* name);
    GLuint id_ = 0;
    std::unordered_map<std::string, GLint> where_;
};

struct Target {  // a framebuffer with up to three color textures, and perhaps a depth texture
    GLuint fbo = 0, color[3] = {0, 0, 0}, depth = 0;
    int w = 0, h = 0;
    // plain: what to stand on if the machine refuses the first kinds - bytes where floats
    // were asked, signed where the picture must lean both ways
    void make(int w, int h, std::vector<GLenum> formats, bool withDepth, const std::vector<GLenum>& plain = {});
    void use() const;
    void free();
private:
    bool paint(int w, int h, const std::vector<GLenum>& formats, bool withDepth);
};

GLuint texture2D(int w, int h, GLenum internal, GLenum format, GLenum type, const void* data, GLint filter, GLint wrap);
GLenum colorRenderable(GLenum internal);                   // what this machine will truly draw onto
GLenum textureFormatOf(GLenum internal);                   // the format and the size that pair with a kind
GLenum textureTypeOf(GLenum internal);
bool hasExtension(const char* name);                       // one name, asked the way GLES 3 wants it
GLuint picture(const std::string& path);  // a color picture in assets
void drawFullscreen();
void drawTo(int attachments);  // GLES: choose which of the three attachments receive the drawing
