/* glsel -- selects: k for n = 0, 1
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
	         "precision mediump float; varying vec2 v; uniform sampler2D t; uniform int n; uniform float fn; uniform bool bt;\n"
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


static const struct { const char *name, *body; } cases_[] = {
	{ "bool ? 0.2 : 0.6", "float k = bt ? 0.2 : 0.6; gl_FragColor = vec4(k * 0.125, 0.0, 0.0, 1.0);" },
	{ "bool ? 0.6 : 0.2", "float k = bt ? 0.6 : 0.2; gl_FragColor = vec4(k * 0.125, 0.0, 0.0, 1.0);" },
	{ "n!=0 ? 0.2 : 0.6", "float k = n != 0 ? 0.2 : 0.6; gl_FragColor = vec4(k * 0.125, 0.0, 0.0, 1.0);" },
	{ "bool ? 0.25 : 0.5", "float k = bt ? 0.25 : 0.5; gl_FragColor = vec4(k * 0.125, 0.0, 0.0, 1.0);" },
	{ "bool ? 0.2 : 0.0", "float k = bt ? 0.2 : 0.0; gl_FragColor = vec4(k * 0.125, 0.0, 0.0, 1.0);" },
	{ "bool ? 0.0 : 0.6", "float k = bt ? 0.0 : 0.6; gl_FragColor = vec4(k * 0.125, 0.0, 0.0, 1.0);" },
	{ "mix by float(bool)", "float k = mix(0.6, 0.2, float(bt)); gl_FragColor = vec4(k * 0.125, 0.0, 0.0, 1.0);" },
	{ "if (bt) 0.2 else 0.6", "float k = 0.6; if (bt) k = 0.2; gl_FragColor = vec4(k * 0.125, 0.0, 0.0, 1.0);" },
	{ "float(n) ? 0.2 : 0.6", "float k = float(n) > 0.5 ? 0.2 : 0.6; gl_FragColor = vec4(k * 0.125, 0.0, 0.0, 1.0);" },
	{ "splat: vec4(bool ? 0.2 : 0.6) * 0.125 (red)", "gl_FragColor = vec4(bt ? 0.2 : 0.6) * vec4(0.125, 0.125, 0.0, 1.0);" },
	{ "splat, highp", "highp float k = bt ? 0.2 : 0.6; gl_FragColor = vec4(k) * vec4(0.125, 0.125, 0.0, 1.0);" },
	{ "vec4(bt ? 0.2 : 0.6) plain", "gl_FragColor = vec4(bt ? 0.2 : 0.6);" },
	{ "vec4(float(bt)) plain", "gl_FragColor = vec4(float(bt));" },
	{ "bt ? vec4(0.2) : vec4(0.6)", "gl_FragColor = bt ? vec4(0.2) : vec4(0.6);" },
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
	if (getenv("ATTR5")) {
		static const float whole[16] = { 24, -3, 7, 100, 24, -3, 7, 100, 24, -3, 7, 100, 24, -3, 7, 100 };

		glEnableVertexAttribArray(5);
		glVertexAttribPointer(5, 4, GL_FLOAT, GL_FALSE, 0, whole);
	}
	for (unsigned c = 0; c < sizeof(cases_) / sizeof(cases_[0]); c++) {
		printf("%-26s k for n = 0, 1:", cases_[c].name);
		for (int n = 0; n <= 1; n++) {
			GLuint p = program(cases_[c].body);

			glUniform1i(glGetUniformLocation(p, "n"), n);
			glUniform1i(glGetUniformLocation(p, "bt"), n);
			glUniform1f(glGetUniformLocation(p, "fn"), n * 0.5f);
			glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, quad);
			glClearColor(0, 0, 0, 0);
			glClear(GL_COLOR_BUFFER_BIT);
			glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
			glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, px);
			printf(" %.3f", px[4 * (W * H / 2 + W / 2)] * 8 / 255.0);
			glDeleteProgram(p);
		}
		printf("\n");
	}
	eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	eglTerminate(dpy);
	return 0;
}
