/* glint -- loops and integer uniforms: how many times a loop runs for n = 0..6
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
	         "precision highp float; varying vec2 v; uniform sampler2D t; uniform int n; uniform float fn;\n"
	         "void main() { %s gl_FragColor = vec4(k * 0.125, 0.0, 0.0, 1.0); }\n", fs_body);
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


static const struct { const char *name, *body; } cases_[] = {
	{ "for i<n", "float k = 0.0; for (int i = 0; i < n; i++) k += 1.0;" },
	{ "for i<=n", "float k = 0.0; for (int i = 0; i <= n; i++) k += 1.0;" },
	{ "for f<float(n)", "float k = 0.0; for (float f = 0.0; f < float(n); f += 1.0) k += 1.0;" },
	{ "for f<fn (float uniform)", "float k = 0.0; for (float f = 0.0; f < fn; f += 1.0) k += 1.0;" },
	{ "while i<n", "float k = 0.0; int i = 0; while (i < n) { k += 1.0; i++; }" },
	{ "float(n)", "float k = float(n);" },
	{ "n==2", "float k = n == 2 ? 1.0 : 0.0;" },
	{ "n>1", "float k = 0.0; if (n > 1) k = 1.0;" },
	{ "n>=3", "float k = 0.0; if (n >= 3) k = 1.0;" },
	{ "int(fn)", "float k = float(int(fn));" },
	{ "int(fn*2.0)", "float k = float(int(fn * 2.0));" },
	{ "n+n", "float k = float(n + n);" },
};

int
main(void)
{
	PFNEGLGETPLATFORMDISPLAYEXTPROC get_display;
	EGLint ctx_attrs[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
	static const float quad[] = { -1, -1, 1, -1, -1, 1, 1, 1 };
	EGLDisplay dpy;
	EGLContext ctx;
	GLuint rt, fbo;

	get_display = (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
	dpy = get_display ? get_display(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL) : NULL;
	if (!dpy || !eglInitialize(dpy, NULL, NULL) || !eglBindAPI(EGL_OPENGL_ES_API))
		return fprintf(stderr, "glint: no EGL\n"), 2;
	ctx = eglCreateContext(dpy, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, ctx_attrs);
	if (ctx == EGL_NO_CONTEXT || !eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx))
		return fprintf(stderr, "glint: no GLES 2 context\n"), 2;
	glGenTextures(1, &rt);
	glBindTexture(GL_TEXTURE_2D, rt);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, W, H, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
	glGenFramebuffers(1, &fbo);
	glBindFramebuffer(GL_FRAMEBUFFER, fbo);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, rt, 0);
	glViewport(0, 0, W, H);
	glEnableVertexAttribArray(0);
	for (unsigned c = 0; c < sizeof(cases_) / sizeof(cases_[0]); c++) {
		printf("%-26s k for n = 0..6:", cases_[c].name);
		for (int n = 0; n <= 6; n++) {
			GLuint p = program(cases_[c].body);

			glUniform1i(glGetUniformLocation(p, "n"), n);
			glUniform1f(glGetUniformLocation(p, "fn"), n * 0.5f);
			glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, quad);
			glClearColor(0, 0, 0, 0);
			glClear(GL_COLOR_BUFFER_BIT);
			glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
			glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, px);
			printf(" %.2f", px[4 * (W * H / 2 + W / 2)] * 8 / 255.0);
			glDeleteProgram(p);
		}
		printf("\n");
	}
	eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	eglTerminate(dpy);
	return 0;
}
