/*
 * GL stubs for GBRT_PV_SPOKE builds.
 *
 * A spoke never creates a window or a GL context: frames go to the host
 * through shared memory (pv_spoke.cpp), and every GL code path in
 * platform_sdl.cpp / shader_pipeline.cpp sits behind a window or context that
 * spoke builds never make. These no-ops satisfy the linker so spokes do not
 * load ANGLE (libGLESv2.dll, libEGL.dll, z.dll) at all. Built with
 * KHRONOS_STATIC so the declarations are not dllimport.
 */
#include <SDL_opengles2.h>

GL_APICALL void GL_APIENTRY glActiveTexture(GLenum texture) { (void)texture; }
GL_APICALL void GL_APIENTRY glAttachShader(GLuint program, GLuint shader) { (void)program; (void)shader; }
GL_APICALL void GL_APIENTRY glBindBuffer(GLenum target, GLuint buffer) { (void)target; (void)buffer; }
GL_APICALL void GL_APIENTRY glBindFramebuffer(GLenum target, GLuint framebuffer) { (void)target; (void)framebuffer; }
GL_APICALL void GL_APIENTRY glBindTexture(GLenum target, GLuint texture) { (void)target; (void)texture; }
GL_APICALL void GL_APIENTRY glBlendFunc(GLenum sfactor, GLenum dfactor) { (void)sfactor; (void)dfactor; }
GL_APICALL void GL_APIENTRY glBufferData(GLenum target, GLsizeiptr size, const void *data, GLenum usage) { (void)target; (void)size; (void)data; (void)usage; }
GL_APICALL void GL_APIENTRY glClear(GLbitfield mask) { (void)mask; }
GL_APICALL void GL_APIENTRY glClearColor(GLfloat red, GLfloat green, GLfloat blue, GLfloat alpha) { (void)red; (void)green; (void)blue; (void)alpha; }
GL_APICALL void GL_APIENTRY glColorMask(GLboolean red, GLboolean green, GLboolean blue, GLboolean alpha) { (void)red; (void)green; (void)blue; (void)alpha; }
GL_APICALL void GL_APIENTRY glCompileShader(GLuint shader) { (void)shader; }
GL_APICALL GLuint GL_APIENTRY glCreateProgram(void) { return 0; }
GL_APICALL GLuint GL_APIENTRY glCreateShader(GLenum type) { (void)type; return 0; }
GL_APICALL void GL_APIENTRY glDeleteBuffers(GLsizei n, const GLuint *buffers) { (void)n; (void)buffers; }
GL_APICALL void GL_APIENTRY glDeleteProgram(GLuint program) { (void)program; }
GL_APICALL void GL_APIENTRY glDeleteShader(GLuint shader) { (void)shader; }
GL_APICALL void GL_APIENTRY glDeleteTextures(GLsizei n, const GLuint *textures) { (void)n; (void)textures; }
GL_APICALL void GL_APIENTRY glDisable(GLenum cap) { (void)cap; }
GL_APICALL void GL_APIENTRY glDisableVertexAttribArray(GLuint index) { (void)index; }
GL_APICALL void GL_APIENTRY glDrawArrays(GLenum mode, GLint first, GLsizei count) { (void)mode; (void)first; (void)count; }
GL_APICALL void GL_APIENTRY glEnable(GLenum cap) { (void)cap; }
GL_APICALL void GL_APIENTRY glEnableVertexAttribArray(GLuint index) { (void)index; }
GL_APICALL void GL_APIENTRY glGenBuffers(GLsizei n, GLuint *buffers) { (void)n; (void)buffers; }
GL_APICALL void GL_APIENTRY glGenTextures(GLsizei n, GLuint *textures) { (void)n; (void)textures; }
GL_APICALL GLint GL_APIENTRY glGetAttribLocation(GLuint program, const GLchar *name) { (void)program; (void)name; return 0; }
GL_APICALL void GL_APIENTRY glGetProgramInfoLog(GLuint program, GLsizei bufSize, GLsizei *length, GLchar *infoLog) { (void)program; (void)bufSize; (void)length; (void)infoLog; }
GL_APICALL void GL_APIENTRY glGetProgramiv(GLuint program, GLenum pname, GLint *params) { (void)program; (void)pname; (void)params; }
GL_APICALL void GL_APIENTRY glGetShaderInfoLog(GLuint shader, GLsizei bufSize, GLsizei *length, GLchar *infoLog) { (void)shader; (void)bufSize; (void)length; (void)infoLog; }
GL_APICALL void GL_APIENTRY glGetShaderiv(GLuint shader, GLenum pname, GLint *params) { (void)shader; (void)pname; (void)params; }
GL_APICALL GLint GL_APIENTRY glGetUniformLocation(GLuint program, const GLchar *name) { (void)program; (void)name; return 0; }
GL_APICALL void GL_APIENTRY glLinkProgram(GLuint program) { (void)program; }
GL_APICALL void GL_APIENTRY glShaderSource(GLuint shader, GLsizei count, const GLchar *const*string, const GLint *length) { (void)shader; (void)count; (void)string; (void)length; }
GL_APICALL void GL_APIENTRY glTexImage2D(GLenum target, GLint level, GLint internalformat, GLsizei width, GLsizei height, GLint border, GLenum format, GLenum type, const void *pixels) { (void)target; (void)level; (void)internalformat; (void)width; (void)height; (void)border; (void)format; (void)type; (void)pixels; }
GL_APICALL void GL_APIENTRY glTexParameteri(GLenum target, GLenum pname, GLint param) { (void)target; (void)pname; (void)param; }
GL_APICALL void GL_APIENTRY glTexSubImage2D(GLenum target, GLint level, GLint xoffset, GLint yoffset, GLsizei width, GLsizei height, GLenum format, GLenum type, const void *pixels) { (void)target; (void)level; (void)xoffset; (void)yoffset; (void)width; (void)height; (void)format; (void)type; (void)pixels; }
GL_APICALL void GL_APIENTRY glUniform1f(GLint location, GLfloat v0) { (void)location; (void)v0; }
GL_APICALL void GL_APIENTRY glUniform1i(GLint location, GLint v0) { (void)location; (void)v0; }
GL_APICALL void GL_APIENTRY glUniform2f(GLint location, GLfloat v0, GLfloat v1) { (void)location; (void)v0; (void)v1; }
GL_APICALL void GL_APIENTRY glUseProgram(GLuint program) { (void)program; }
GL_APICALL void GL_APIENTRY glVertexAttribPointer(GLuint index, GLint size, GLenum type, GLboolean normalized, GLsizei stride, const void *pointer) { (void)index; (void)size; (void)type; (void)normalized; (void)stride; (void)pointer; }
GL_APICALL void GL_APIENTRY glViewport(GLint x, GLint y, GLsizei width, GLsizei height) { (void)x; (void)y; (void)width; (void)height; }
