/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
#ifndef QIV_GUEST_GLES3_GL3_H
#define QIV_GUEST_GLES3_GL3_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef QIV_GL_TYPES_DEFINED
#define QIV_GL_TYPES_DEFINED
typedef uint32_t GLbitfield;
typedef uint8_t GLboolean;
typedef uint32_t GLenum;
typedef float GLfloat;
typedef int32_t GLint;
typedef int64_t GLint64;
typedef int64_t GLintptr;
typedef int32_t GLsizei;
typedef int64_t GLsizeiptr;
typedef uint8_t GLubyte;
typedef uint32_t GLuint;
typedef void GLvoid;
typedef char GLchar;
#endif

#define GL_FALSE 0u
#define GL_TRUE 1u
#define GL_NO_ERROR 0u
#define GL_DEPTH_BUFFER_BIT 0x00000100u
#define GL_COLOR_BUFFER_BIT 0x00004000u
#define GL_TRIANGLES 0x0004u
#define GL_CULL_FACE 0x0B44u
#define GL_DEPTH_TEST 0x0B71u
#define GL_BLEND 0x0BE2u
#define GL_UNSIGNED_SHORT 0x1403u
#define GL_UNSIGNED_INT 0x1405u
#define GL_FLOAT 0x1406u
#define GL_RGBA 0x1908u
#define GL_ARRAY_BUFFER 0x8892u
#define GL_ELEMENT_ARRAY_BUFFER 0x8893u
#define GL_STATIC_DRAW 0x88E4u
#define GL_DYNAMIC_DRAW 0x88E8u
#define GL_FRAGMENT_SHADER 0x8B30u
#define GL_VERTEX_SHADER 0x8B31u
#define GL_COMPILE_STATUS 0x8B81u
#define GL_LINK_STATUS 0x8B82u
#define GL_INFO_LOG_LENGTH 0x8B84u

GLenum glGetError(void);
void glViewport(GLint x, GLint y, GLsizei width, GLsizei height);
void glClearColor(GLfloat red, GLfloat green, GLfloat blue, GLfloat alpha);
void glClear(GLbitfield mask);
void glEnable(GLenum cap);
void glDisable(GLenum cap);
void glFlush(void);
void glFinish(void);
GLuint glCreateShader(GLenum type);
void glShaderSource(GLuint shader, GLsizei count, const GLchar* const* string, const GLint* length);
void glCompileShader(GLuint shader);
void glGetShaderiv(GLuint shader, GLenum pname, GLint* params);
void glGetShaderInfoLog(GLuint shader, GLsizei bufSize, GLsizei* length, GLchar* infoLog);
void glDeleteShader(GLuint shader);
GLuint glCreateProgram(void);
void glAttachShader(GLuint program, GLuint shader);
void glLinkProgram(GLuint program);
void glGetProgramiv(GLuint program, GLenum pname, GLint* params);
void glGetProgramInfoLog(GLuint program, GLsizei bufSize, GLsizei* length, GLchar* infoLog);
void glUseProgram(GLuint program);
void glDeleteProgram(GLuint program);
GLint glGetUniformLocation(GLuint program, const GLchar* name);
GLint glGetAttribLocation(GLuint program, const GLchar* name);
void glUniform1f(GLint location, GLfloat v0);
void glUniform1i(GLint location, GLint v0);
void glUniform2f(GLint location, GLfloat v0, GLfloat v1);
void glUniform3f(GLint location, GLfloat v0, GLfloat v1, GLfloat v2);
void glUniform4f(GLint location, GLfloat v0, GLfloat v1, GLfloat v2, GLfloat v3);
void glUniformMatrix4fv(GLint location, GLsizei count, GLboolean transpose, const GLfloat* value);
void glGenBuffers(GLsizei n, GLuint* buffers);
void glDeleteBuffers(GLsizei n, const GLuint* buffers);
void glBindBuffer(GLenum target, GLuint buffer);
void glBufferData(GLenum target, GLsizeiptr size, const GLvoid* data, GLenum usage);
void glBufferSubData(GLenum target, GLintptr offset, GLsizeiptr size, const GLvoid* data);
void glGenVertexArrays(GLsizei n, GLuint* arrays);
void glDeleteVertexArrays(GLsizei n, const GLuint* arrays);
void glBindVertexArray(GLuint array);
void glEnableVertexAttribArray(GLuint index);
void glDisableVertexAttribArray(GLuint index);
void glVertexAttribPointer(
    GLuint index,
    GLint size,
    GLenum type,
    GLboolean normalized,
    GLsizei stride,
    const void* pointer);
void glDrawArrays(GLenum mode, GLint first, GLsizei count);
void glDrawElements(GLenum mode, GLsizei count, GLenum type, const void* indices);

#ifdef __cplusplus
}
#endif

#endif /* QIV_GUEST_GLES3_GL3_H */
