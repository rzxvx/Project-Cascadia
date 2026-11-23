/* glinst -- instancing and gl_VertexID / gl_InstanceID on the GPU's vertex
 * side (as GTK 4's renderer draws quads: 6 vertices, a constant array
 * indexed by gl_VertexID, per-instance attributes).  Each case draws into a
 * 64 x 64 target and reads the pixels at the middle of each quarter back.
 *
 *   sgx-gl glinst            (SGX_CPU_VS=1: the draw module's vertex shader)
 */
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define W 64
#define H 64

static uint8_t px[W * H * 4];
static int cases, failed;

static GLuint
program(const char *vs, const char *fs)
{
	GLuint p = glCreateProgram(), s[2];
	const char *src[2] = { vs, fs };

	for (int i = 0; i < 2; i++) {
		char log[512] = "";
		GLint ok;

		s[i] = glCreateShader(i ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);
		glShaderSource(s[i], 1, &src[i], NULL);
		glCompileShader(s[i]);
		glGetShaderiv(s[i], GL_COMPILE_STATUS, &ok);
		if (!ok) {
			glGetShaderInfoLog(s[i], sizeof(log), NULL, log);
			fprintf(stderr, "glinst: shader: %s\n", log);
			exit(2);
		}
		glAttachShader(p, s[i]);
	}
	glBindAttribLocation(p, 0, "a_off");
	glLinkProgram(p);
	glUseProgram(p);
	return p;
}

static const char *vs_head =
	"#version 300 es\n"
	"const vec2 offs[6] = vec2[6](vec2(-1.0,-1.0), vec2(1.0,-1.0), vec2(-1.0,1.0),\n"
	"                             vec2(-1.0,1.0), vec2(1.0,-1.0), vec2(1.0,1.0));\n";
static const char *fs_flat =
	"#version 300 es\nprecision mediump float; in vec4 v; out vec4 c;\n"
	"void main() { c = v; }\n";

/* quarter q's middle pixel */
static void
quarter(int q, uint8_t out[4])
{
	int x = (q & 1) ? 48 : 16, y = (q & 2) ? 48 : 16;

	memcpy(out, px + 4 * (y * W + x), 4);
}

static void
report(const char *name, int ok, const uint8_t got[4][4])
{
	cases++;
	failed += !ok;
	printf("%-34s %s", name, ok ? "ok" : "WRONG");
	if (!ok)
		for (int q = 0; q < 4; q++)
			printf("  [%d %d %d %d]", got[q][0], got[q][1], got[q][2], got[q][3]);
	printf("\n");
}

static int
near(const uint8_t *g, int r, int gr, int b, int a)
{
	return abs(g[0] - r) <= 3 && abs(g[1] - gr) <= 3 && abs(g[2] - b) <= 3 && abs(g[3] - a) <= 3;
}

int
main(void)
{
	EGLint ctx_attrs[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
	PFNEGLGETPLATFORMDISPLAYEXTPROC get_display;
	static const float offsets[4][2] = { { -0.5f, -0.5f }, { 0.5f, -0.5f }, { -0.5f, 0.5f }, { 0.5f, 0.5f } };
	EGLDisplay dpy;
	EGLContext ctx;
	GLuint rt, fbo, p, vao;
	uint8_t got[4][4];
	char vs[2048];

	get_display = (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
	dpy = get_display ? get_display(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL) : NULL;
	if (!dpy || !eglInitialize(dpy, NULL, NULL) || !eglBindAPI(EGL_OPENGL_ES_API))
		return fprintf(stderr, "glinst: no EGL\n"), 2;
	ctx = eglCreateContext(dpy, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, ctx_attrs);
	if (ctx == EGL_NO_CONTEXT || !eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx))
		return fprintf(stderr, "glinst: no GLES 3 context\n"), 2;
	glGenTextures(1, &rt);
	glBindTexture(GL_TEXTURE_2D, rt);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, W, H, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
	glGenFramebuffers(1, &fbo);
	glBindFramebuffer(GL_FRAMEBUFFER, fbo);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, rt, 0);
	glViewport(0, 0, W, H);
	glGenVertexArrays(1, &vao);
	glBindVertexArray(vao);

	/* 1: gl_VertexID into a constant array, one instance: all red */
	snprintf(vs, sizeof(vs), "%sout vec4 v; void main() { gl_Position = vec4(offs[gl_VertexID], 0.0, 1.0);"
	         " v = vec4(1.0, 0.0, 0.0, 1.0); }\n", vs_head);
	p = program(vs, fs_flat);
	glClearColor(0, 0, 0, 0);
	glClear(GL_COLOR_BUFFER_BIT);
	glDrawArrays(GL_TRIANGLES, 0, 6);
	glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, px);
	for (int q = 0; q < 4; q++)
		quarter(q, got[q]);
	report("gl_VertexID, constant array", near(got[0], 255, 0, 0, 255) && near(got[1], 255, 0, 0, 255) &&
	       near(got[2], 255, 0, 0, 255) && near(got[3], 255, 0, 0, 255), got);
	glDeleteProgram(p);

	/* 2: four instances, a per-instance offset (divisor 1): a green
	 * quarter-size quad in the middle of each quarter */
	snprintf(vs, sizeof(vs), "%sin vec2 a_off; out vec4 v; void main() {"
	         " gl_Position = vec4(offs[gl_VertexID] * 0.4 + a_off, 0.0, 1.0);"
	         " v = vec4(0.0, 1.0, 0.0, 1.0); }\n", vs_head);
	p = program(vs, fs_flat);
	{
		GLuint vbo;

		glGenBuffers(1, &vbo);
		glBindBuffer(GL_ARRAY_BUFFER, vbo);
		glBufferData(GL_ARRAY_BUFFER, sizeof(offsets), offsets, GL_STATIC_DRAW);
		glEnableVertexAttribArray(0);
		glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, 0);
		glVertexAttribDivisor(0, 1);
	}
	glClear(GL_COLOR_BUFFER_BIT);
	glDrawArraysInstanced(GL_TRIANGLES, 0, 6, 4);
	glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, px);
	for (int q = 0; q < 4; q++)
		quarter(q, got[q]);
	report("instanced, per-instance offset", near(got[0], 0, 255, 0, 255) && near(got[1], 0, 255, 0, 255) &&
	       near(got[2], 0, 255, 0, 255) && near(got[3], 0, 255, 0, 255), got);

	/* 3: gl_InstanceID as the colour: red 0, 64, 128, 192 by instance
	 * (quarter q is instance q: offsets are in bottom-left-first order) */
	snprintf(vs, sizeof(vs), "%sin vec2 a_off; out vec4 v; void main() {"
	         " gl_Position = vec4(offs[gl_VertexID] * 0.4 + a_off, 0.0, 1.0);"
	         " v = vec4(float(gl_InstanceID) * 0.25, 0.0, 1.0, 1.0); }\n", vs_head);
	glDeleteProgram(p);
	p = program(vs, fs_flat);
	glClear(GL_COLOR_BUFFER_BIT);
	glDrawArraysInstanced(GL_TRIANGLES, 0, 6, 4);
	glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, px);
	for (int q = 0; q < 4; q++)
		quarter(q, got[q]);
	report("gl_InstanceID as colour", near(got[0], 0, 0, 255, 255) && near(got[1], 64, 0, 255, 255) &&
	       near(got[2], 128, 0, 255, 255) && near(got[3], 191, 0, 255, 255), got);

	/* 4: indexed, base vertex: the vertex id of an indexed draw is the index */
	{
		static const uint16_t ix[6] = { 0, 1, 2, 3, 4, 5 };

		glClear(GL_COLOR_BUFFER_BIT);
		glDrawElementsInstanced(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, ix, 4);
		glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, px);
		for (int q = 0; q < 4; q++)
			quarter(q, got[q]);
		report("indexed instanced, gl_InstanceID", near(got[0], 0, 0, 255, 255) && near(got[1], 64, 0, 255, 255) &&
		       near(got[2], 128, 0, 255, 255) && near(got[3], 191, 0, 255, 255), got);
	}
	/* 5: x - fract(x) in the vertex shader (GTK snaps rectangles to
	 * pixels this way): a_off * 2 + 0.25 is -0.75 or 1.25, floor -1 or 1 */
	snprintf(vs, sizeof(vs), "%sin vec2 a_off; out vec4 v; void main() {"
	         " vec2 o = a_off * 2.0 + 0.25; vec2 f = o - fract(o);"
	         " gl_Position = vec4(offs[gl_VertexID] * 0.4 + f * 0.5, 0.0, 1.0);"
	         " v = vec4(0.0, 1.0, 0.0, 1.0); }\n", vs_head);
	glDeleteProgram(p);
	p = program(vs, fs_flat);
	glClear(GL_COLOR_BUFFER_BIT);
	glDrawArraysInstanced(GL_TRIANGLES, 0, 6, 4);
	glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, px);
	for (int q = 0; q < 4; q++)
		quarter(q, got[q]);
	report("vertex fract", near(got[0], 0, 255, 0, 255) && near(got[1], 0, 255, 0, 255) &&
	       near(got[2], 0, 255, 0, 255) && near(got[3], 0, 255, 0, 255), got);

	/* 6: frcp in the vertex shader: 1 / (0 * y + 2) = 0.5 */
	snprintf(vs, sizeof(vs), "%sin vec2 a_off; out vec4 v; void main() {"
	         " float k = 1.0 / (a_off.y * 0.0 + 2.0);"
	         " gl_Position = vec4(offs[gl_VertexID] * 0.8 * k + a_off, 0.0, 1.0);"
	         " v = vec4(0.0, 1.0, 0.0, 1.0); }\n", vs_head);
	glDeleteProgram(p);
	p = program(vs, fs_flat);
	glClear(GL_COLOR_BUFFER_BIT);
	glDrawArraysInstanced(GL_TRIANGLES, 0, 6, 4);
	glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, px);
	for (int q = 0; q < 4; q++)
		quarter(q, got[q]);
	report("vertex frcp", near(got[0], 0, 255, 0, 255) && near(got[1], 0, 255, 0, 255) &&
	       near(got[2], 0, 255, 0, 255) && near(got[3], 0, 255, 0, 255), got);

	printf("%d of %d cases right\n", cases - failed, cases);
	eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	eglTerminate(dpy);
	return failed != 0;
}
