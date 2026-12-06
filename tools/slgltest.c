// SPDX-License-Identifier: GPL-2.0
/*
 * slgltest: GPU smoke test for the Steam Link. Renders a spinning triangle
 * with OpenGL ES 2 through GBM/EGL on a KMS device and shows it with page
 * flips, printing the GL renderer and the frame rate.
 *
 *   slgltest [-d /dev/dri/card0] [-s seconds]
 *
 * Mesa pairs steamlink-drm with the etnaviv render node on its own (kmsro).
 *
 * Build: gcc -O2 -o slgltest slgltest.c $(pkg-config --cflags --libs libdrm gbm egl glesv2) -lm
 */
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <errno.h>
#include <fcntl.h>
#include <gbm.h>
#include <math.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

static double now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void die(const char *msg)
{
	fprintf(stderr, "slgltest: %s (errno %d: %s, egl 0x%x)\n", msg, errno,
		strerror(errno), eglGetError());
	exit(1);
}

static GLuint shader(GLenum type, const char *src)
{
	GLuint s = glCreateShader(type);
	GLint ok;
	char log[512];

	glShaderSource(s, 1, &src, NULL);
	glCompileShader(s);
	glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
	if (!ok) {
		glGetShaderInfoLog(s, sizeof(log), NULL, log);
		fprintf(stderr, "shader: %s\n", log);
		exit(1);
	}
	return s;
}

static int flip_pending;

static void flip_handler(int fd, unsigned int seq, unsigned int sec,
			 unsigned int usec, void *data)
{
	flip_pending = 0;
}

static uint32_t bo_fb(int fd, struct gbm_bo *bo)
{
	uint32_t *id = gbm_bo_get_user_data(bo);
	uint32_t handles[4] = { gbm_bo_get_handle(bo).u32 };
	uint32_t pitches[4] = { gbm_bo_get_stride(bo) };
	uint32_t offsets[4] = { 0 };

	if (id)
		return *id;
	id = malloc(sizeof(*id));
	if (drmModeAddFB2(fd, gbm_bo_get_width(bo), gbm_bo_get_height(bo),
			  gbm_bo_get_format(bo), handles, pitches, offsets, id, 0))
		die("drmModeAddFB2");
	gbm_bo_set_user_data(bo, id, NULL);
	return *id;
}

int main(int argc, char **argv)
{
	const char *dev = "/dev/dri/card0";
	double secs = 10;
	int opt;

	while ((opt = getopt(argc, argv, "d:s:")) != -1) {
		if (opt == 'd')
			dev = optarg;
		else if (opt == 's')
			secs = atof(optarg);
		else {
			fprintf(stderr, "usage: %s [-d card] [-s seconds]\n", argv[0]);
			return 2;
		}
	}

	int fd = open(dev, O_RDWR | O_CLOEXEC);
	if (fd < 0)
		die(dev);
	drmModeRes *res = drmModeGetResources(fd);
	if (!res)
		die("drmModeGetResources");
	drmModeConnector *conn = NULL;
	for (int i = 0; i < res->count_connectors; i++) {
		conn = drmModeGetConnector(fd, res->connectors[i]);
		if (conn && conn->connection == DRM_MODE_CONNECTED && conn->count_modes)
			break;
		drmModeFreeConnector(conn);
		conn = NULL;
	}
	if (!conn)
		die("no connected connector");
	drmModeModeInfo mode = conn->modes[0];
	uint32_t crtc_id = 0;
	drmModeEncoder *enc = drmModeGetEncoder(fd, conn->encoder_id);
	if (enc && enc->crtc_id)
		crtc_id = enc->crtc_id;
	else
		crtc_id = res->crtcs[0];
	drmModeCrtc *saved = drmModeGetCrtc(fd, crtc_id);
	printf("display: %s %ux%u@%u, crtc %u\n", dev, mode.hdisplay,
	       mode.vdisplay, mode.vrefresh, crtc_id);

	struct gbm_device *gbm = gbm_create_device(fd);
	if (!gbm)
		die("gbm_create_device");
	printf("gbm backend: %s\n", gbm_device_get_backend_name(gbm));
	struct gbm_surface *gs = gbm_surface_create(gbm, mode.hdisplay, mode.vdisplay,
		GBM_FORMAT_XRGB8888, GBM_BO_USE_SCANOUT | GBM_BO_USE_RENDERING);
	if (!gs)
		die("gbm_surface_create");

	PFNEGLGETPLATFORMDISPLAYEXTPROC get_dpy = (void *)
		eglGetProcAddress("eglGetPlatformDisplayEXT");
	EGLDisplay dpy = get_dpy(EGL_PLATFORM_GBM_KHR, gbm, NULL);
	EGLint major, minor;
	if (!eglInitialize(dpy, &major, &minor))
		die("eglInitialize");
	eglBindAPI(EGL_OPENGL_ES_API);
	static const EGLint cattr[] = {
		EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8,
		EGL_BLUE_SIZE, 8, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_NONE,
	};
	EGLConfig cfgs[64], cfg = NULL;
	EGLint n;
	eglChooseConfig(dpy, cattr, cfgs, 64, &n);
	for (int i = 0; i < n; i++) {
		EGLint id;

		eglGetConfigAttrib(dpy, cfgs[i], EGL_NATIVE_VISUAL_ID, &id);
		if (id == GBM_FORMAT_XRGB8888) {
			cfg = cfgs[i];
			break;
		}
	}
	if (!cfg)
		die("no XRGB8888 EGL config");
	static const EGLint ctxattr[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
	EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctxattr);
	EGLSurface surf = eglCreateWindowSurface(dpy, cfg, (EGLNativeWindowType)gs, NULL);
	if (ctx == EGL_NO_CONTEXT || surf == EGL_NO_SURFACE)
		die("eglCreateContext/WindowSurface");
	eglMakeCurrent(dpy, surf, surf, ctx);
	printf("GL_VENDOR:   %s\nGL_RENDERER: %s\nGL_VERSION:  %s\n",
	       glGetString(GL_VENDOR), glGetString(GL_RENDERER), glGetString(GL_VERSION));
	fflush(stdout);

	GLuint prog = glCreateProgram();
	glAttachShader(prog, shader(GL_VERTEX_SHADER,
		"attribute vec2 pos; attribute vec3 col; varying vec3 v;\n"
		"uniform float a; uniform float aspect;\n"
		"void main() { v = col; float c = cos(a), s = sin(a);\n"
		"  gl_Position = vec4((c*pos.x - s*pos.y) / aspect, s*pos.x + c*pos.y, 0., 1.); }\n"));
	glAttachShader(prog, shader(GL_FRAGMENT_SHADER,
		"precision mediump float; varying vec3 v;\n"
		"void main() { gl_FragColor = vec4(v, 1.); }\n"));
	glBindAttribLocation(prog, 0, "pos");
	glBindAttribLocation(prog, 1, "col");
	glLinkProgram(prog);
	glUseProgram(prog);
	GLint ua = glGetUniformLocation(prog, "a");
	glUniform1f(glGetUniformLocation(prog, "aspect"),
		    (float)mode.hdisplay / mode.vdisplay);
	static const GLfloat pos[] = { 0, .8f, -.7f, -.4f, .7f, -.4f };
	static const GLfloat col[] = { 1, 0, 0, 0, 1, 0, 0, 0, 1 };
	glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, pos);
	glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 0, col);
	glEnableVertexAttribArray(0);
	glEnableVertexAttribArray(1);
	glViewport(0, 0, mode.hdisplay, mode.vdisplay);

	drmEventContext evctx = {
		.version = 2, .page_flip_handler = flip_handler,
	};
	struct gbm_bo *prev = NULL;
	int frames = 0, use_flip = 1;
	double t0 = now(), tl = t0;
	for (;;) {
		double t = now() - t0;

		if (t >= secs)
			break;
		glClearColor(.1f, .1f, .25f + .2f * (float)sin(t), 1);
		glClear(GL_COLOR_BUFFER_BIT);
		glUniform1f(ua, (float)t);
		glDrawArrays(GL_TRIANGLES, 0, 3);
		eglSwapBuffers(dpy, surf);

		struct gbm_bo *bo = gbm_surface_lock_front_buffer(gs);
		uint32_t fb = bo_fb(fd, bo);
		if (!prev || !use_flip) {
			if (drmModeSetCrtc(fd, crtc_id, fb, 0, 0, &conn->connector_id, 1, &mode))
				die("drmModeSetCrtc");
		} else if (drmModePageFlip(fd, crtc_id, fb, DRM_MODE_PAGE_FLIP_EVENT, NULL)) {
			fprintf(stderr, "page flip failed (%s), using SetCrtc\n", strerror(errno));
			use_flip = 0;
			drmModeSetCrtc(fd, crtc_id, fb, 0, 0, &conn->connector_id, 1, &mode);
		} else {
			struct pollfd p = { .fd = fd, .events = POLLIN };

			flip_pending = 1;
			while (flip_pending && poll(&p, 1, 1000) > 0)
				drmHandleEvent(fd, &evctx);
		}
		if (prev)
			gbm_surface_release_buffer(gs, prev);
		prev = bo;
		frames++;
		if (now() - tl >= 2) {
			printf("%d frames in %.1f s = %.1f fps\n", frames, now() - t0,
			       frames / (now() - t0));
			fflush(stdout);
			tl = now();
		}
	}
	printf("total %d frames, %.1f fps\n", frames, frames / (now() - t0));
	if (saved)
		drmModeSetCrtc(fd, saved->crtc_id, saved->buffer_id, saved->x, saved->y,
			       &conn->connector_id, 1, &saved->mode);
	return 0;
}
