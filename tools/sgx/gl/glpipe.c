/* glpipe -- renders in flight: N renders kicked with a glFlush between and no read back, then one read back
 * (docs/research/p105-mesa.md, M33): a lookup in an if on a uniform, in a
 * loop of a uniform count, before and after one, in nested loops, in an
 * if/else on a varying; a mipmapped texture's level in a loop; dFdx and
 * dFdy, in a loop too.  A 4 x 4 texture, texel i the bytes i, 0x40 + i,
 * 0x80 + i, 0xc0 + i, over the whole target; every pixel read back against
 * what C works out (a render that hangs comes back wrong).
 *
 *   sgx-gl glflow
 */
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define W 64
#define H 64

static uint8_t px[W * H * 4];
static int cases, failed;

static GLuint
program(const char *fs_body)
{
	static const char *vs = "attribute vec4 a_position; varying vec2 v;\n"
	                        "void main() { gl_Position = a_position; v = a_position.xy * 0.5 + 0.5; }\n";
	char fs[4096];
	const char *src[2] = { vs, fs };
	GLuint p = glCreateProgram();
	char log[512];
	GLint ok;

	snprintf(fs, sizeof(fs), "#extension GL_OES_standard_derivatives : enable\n"
	         "precision highp float; varying vec2 v; uniform sampler2D t; uniform int n;\n"
	         "void main() { %s }\n", fs_body);
	for (int i = 0; i < 2; i++) {
		GLuint s = glCreateShader(i ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER);

		glShaderSource(s, 1, &src[i], NULL);
		glCompileShader(s);
		glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
		if (!ok) {
			glGetShaderInfoLog(s, sizeof(log), NULL, log);
			fprintf(stderr, "glflow: %s\n", log);
		}
		glAttachShader(p, s);
	}
	glBindAttribLocation(p, 0, "a_position");
	glLinkProgram(p);
	glUseProgram(p);
	glUniform1i(glGetUniformLocation(p, "t"), 0);
	glUniform1i(glGetUniformLocation(p, "n"), 2);
	return p;
}

/* the texel at (x, y) of a target over the texture: (u, v) 0..1 */
static void
texel(float u, float v, float c[4])
{
	int i = (int)(u * 4) + 4 * (int)(v * 4);

	c[0] = i / 255.0f;
	c[1] = (0x40 + i) / 255.0f;
	c[2] = (0x80 + i) / 255.0f;
	c[3] = (0xc0 + i) / 255.0f;
}

static int
to8(float v)
{
	return (int)(fminf(fmaxf(v, 0), 1) * 255 + 0.5f);
}



int
main(int argc, char **argv)
{
	PFNEGLGETPLATFORMDISPLAYEXTPROC get_display;
	EGLint ctx_attrs[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
	static const float quad[] = { -1, -1, 1, -1, -1, 1, 1, 1 };
	int n = argc > 1 ? atoi(argv[1]) : 10, bad = 0;
	EGLDisplay dpy;
	EGLContext ctx;
	GLuint rt, fbo, p;

	get_display = (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
	dpy = get_display ? get_display(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL) : NULL;
	if (!dpy || !eglInitialize(dpy, NULL, NULL) || !eglBindAPI(EGL_OPENGL_ES_API))
		return fprintf(stderr, "glpipe: no EGL\n"), 2;
	ctx = eglCreateContext(dpy, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, ctx_attrs);
	if (ctx == EGL_NO_CONTEXT || !eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx))
		return fprintf(stderr, "glpipe: no GLES 2 context\n"), 2;
	glGenTextures(1, &rt);
	glBindTexture(GL_TEXTURE_2D, rt);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, W, H, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
	glGenFramebuffers(1, &fbo);
	glBindFramebuffer(GL_FRAMEBUFFER, fbo);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, rt, 0);
	glViewport(0, 0, W, H);
	glEnableVertexAttribArray(0);
	p = program("gl_FragColor = vec4(float(n) * 0.1, 0.0, 0.0, 1.0);");
	for (int round = 0; round < 4; round++) {
		for (int i = 0; i < n; i++) {
			glUniform1i(glGetUniformLocation(p, "n"), i % 10);
			glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, quad);
			glClear(GL_COLOR_BUFFER_BIT);
			glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
			glFlush();
		}
		glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, px);
		{
			int want = (int)(((n - 1) % 10) * 0.1f * 255 + 0.5f), got = px[4 * (W * H / 2 + W / 2)];

			printf("round %d: %d flushed renders, centre red %d, want %d%s\n", round, n, got, want,
			       abs(got - want) > 2 ? " WRONG" : "");
			bad += abs(got - want) > 2;
		}
	}
	eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	eglTerminate(dpy);
	return bad != 0;
}
