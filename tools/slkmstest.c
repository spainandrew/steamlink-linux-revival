/*
 * slkmstest: minimal KMS client for checking the Steam Link DRM device
 * (steamlink-drm). Uses raw DRM ioctls, no libdrm needed.
 *
 *   slkmstest [SECONDS] [/dev/dri/cardN]
 *
 * Takes DRM master, creates an XRGB8888 dumb buffer, draws colour columns
 * (red, green, blue, white, grey) with the X byte deliberately 0 (the IG plane
 * honours alpha, so this checks that steamlink-drm's alpha fix-up makes
 * it opaque), sets the mode, then moves a white square while marking the
 * buffer dirty (DRM_IOCTL_MODE_DIRTYFB), and restores the previous CRTC.
 *
 * Build: arm-linux-gnueabihf-gcc -static -O2 -I<kernel>/include/uapi -o slkmstest slkmstest.c
 * SPDX-License-Identifier: GPL-2.0
 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <drm/drm.h>
#include <drm/drm_mode.h>

static int fd;

static void die(const char *what)
{
	perror(what);
	exit(1);
}

static int xioctl(unsigned long req, void *arg)
{
	int r;

	do
		r = ioctl(fd, req, arg);
	while (r == -1 && (errno == EINTR || errno == EAGAIN));
	return r;
}

int main(int argc, char **argv)
{
	struct drm_mode_card_res res = { 0 };
	struct drm_mode_get_connector conn = { 0 };
	struct drm_mode_get_encoder enc = { 0 };
	struct drm_mode_crtc saved = { 0 }, crtc = { 0 };
	struct drm_mode_create_dumb cd = { 0 };
	struct drm_mode_map_dumb md = { 0 };
	struct drm_mode_fb_cmd2 fbc = { 0 };
	struct drm_mode_fb_dirty_cmd dirty = { 0 };
	struct drm_clip_rect clip;
	struct drm_mode_modeinfo *modes;
	uint32_t conn_ids[8], crtc_ids[8], enc_ids[8], *pix, w, h, x, y;
	int secs = argc > 1 ? atoi(argv[1]) : 8, frames = 0, pos = 0;
	const char *dev = argc > 2 ? argv[2] : "/dev/dri/card0";
	static const uint32_t col[] = { 0xff0000, 0x00ff00, 0x0000ff, 0xffffff, 0x808080 };
	struct timespec t0, t;

	fd = open(dev, O_RDWR | O_CLOEXEC);
	if (fd < 0)
		die(dev);
	if (xioctl(DRM_IOCTL_SET_MASTER, NULL))
		perror("SET_MASTER (continuing)");

	res.connector_id_ptr = (uintptr_t)conn_ids;
	res.count_connectors = 8;
	res.crtc_id_ptr = (uintptr_t)crtc_ids;
	res.count_crtcs = 8;
	res.encoder_id_ptr = (uintptr_t)enc_ids;
	res.count_encoders = 8;
	if (xioctl(DRM_IOCTL_MODE_GETRESOURCES, &res))
		die("GETRESOURCES");
	printf("%u connectors, %u crtcs, %u encoders, fb size %ux%u..%ux%u\n",
	       res.count_connectors, res.count_crtcs, res.count_encoders,
	       res.min_width, res.min_height, res.max_width, res.max_height);

	conn.connector_id = conn_ids[0];
	if (xioctl(DRM_IOCTL_MODE_GETCONNECTOR, &conn))	/* counts */
		die("GETCONNECTOR");
	modes = calloc(conn.count_modes, sizeof(*modes));
	conn.modes_ptr = (uintptr_t)modes;
	conn.count_props = 0;
	conn.count_encoders = 0;
	if (xioctl(DRM_IOCTL_MODE_GETCONNECTOR, &conn) || !conn.count_modes)
		die("GETCONNECTOR modes");
	printf("connector %u: %s, %u mode(s), first %s %ux%u@%u\n", conn.connector_id,
	       conn.connection == 1 ? "connected" : "not connected", conn.count_modes,
	       modes[0].name, modes[0].hdisplay, modes[0].vdisplay, modes[0].vrefresh);
	w = modes[0].hdisplay;
	h = modes[0].vdisplay;

	enc.encoder_id = conn.encoder_id ? conn.encoder_id : enc_ids[0];
	if (xioctl(DRM_IOCTL_MODE_GETENCODER, &enc))
		die("GETENCODER");
	saved.crtc_id = enc.crtc_id ? enc.crtc_id : crtc_ids[0];
	xioctl(DRM_IOCTL_MODE_GETCRTC, &saved);

	cd.width = w;
	cd.height = h;
	cd.bpp = 32;
	if (xioctl(DRM_IOCTL_MODE_CREATE_DUMB, &cd))
		die("CREATE_DUMB");
	fbc.width = w;
	fbc.height = h;
	fbc.pixel_format = 0x34325258;	/* DRM_FORMAT_XRGB8888 'XR24' */
	fbc.handles[0] = cd.handle;
	fbc.pitches[0] = cd.pitch;
	if (xioctl(DRM_IOCTL_MODE_ADDFB2, &fbc))
		die("ADDFB2");
	md.handle = cd.handle;
	if (xioctl(DRM_IOCTL_MODE_MAP_DUMB, &md))
		die("MAP_DUMB");
	pix = mmap(NULL, cd.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, md.offset);
	if (pix == MAP_FAILED)
		die("mmap");

	for (y = 0; y < h; y++)
		for (x = 0; x < w; x++)
			pix[y * (cd.pitch / 4) + x] = col[x * 5 / w];	/* X byte = 0 */

	crtc.crtc_id = saved.crtc_id;
	crtc.fb_id = fbc.fb_id;
	crtc.set_connectors_ptr = (uintptr_t)&conn.connector_id;
	crtc.count_connectors = 1;
	crtc.mode = modes[0];
	crtc.mode_valid = 1;
	if (xioctl(DRM_IOCTL_MODE_SETCRTC, &crtc))
		die("SETCRTC");
	printf("mode set on crtc %u, fb %u (XRGB8888, X byte 0); animating %d s\n",
	       crtc.crtc_id, fbc.fb_id, secs);
	fflush(stdout);

	dirty.fb_id = fbc.fb_id;
	dirty.clips_ptr = (uintptr_t)&clip;
	dirty.num_clips = 1;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	do {
		int old = pos;

		pos = (pos + 8) % (w - 120);
		for (y = h / 2 - 60; y < h / 2 + 60; y++)
			for (x = 0; x < 120; x++) {
				pix[y * (cd.pitch / 4) + old + x] = col[(old + x) * 5 / w];
				pix[y * (cd.pitch / 4) + pos + x] = 0xffffff;
			}
		clip.x1 = old < pos ? old : pos;
		clip.x2 = (old > pos ? old : pos) + 120;
		clip.y1 = h / 2 - 60;
		clip.y2 = h / 2 + 60;
		xioctl(DRM_IOCTL_MODE_DIRTYFB, &dirty);
		frames++;
		usleep(16000);
		clock_gettime(CLOCK_MONOTONIC, &t);
	} while (t.tv_sec - t0.tv_sec < secs);
	printf("%d updates in %d s\n", frames, secs);

	if (saved.mode_valid) {
		saved.set_connectors_ptr = (uintptr_t)&conn.connector_id;
		saved.count_connectors = 1;
		xioctl(DRM_IOCTL_MODE_SETCRTC, &saved);
	}
	xioctl(DRM_IOCTL_MODE_RMFB, &fbc.fb_id);
	return 0;
}
