/*
 * slfeed: proof of concept for driving the Steam Link graphics (IG) plane the
 * way Valve's stock firmware does, from userspace through /dev/mem.
 *
 * Stock firmware keeps one "chain" command list queued in BCM scheduler Q0
 * (triggered by the CPCB0 vsync). When it fires, the chain list pushes a VPP
 * list (IG plane loader) and a DMA list (AG dHub2D channel 9 = GFX read DMA,
 * plus the main video plane's VPP dHub2D channel 0) into Q13, which runs
 * immediately. See docs/register-dumps/stock-bcm-lists.txt.
 *
 * Run on the stock firmware with PE_Single_CPU stopped (kill -STOP), so that
 * this program is the only one feeding Q0:
 *
 *   slfeed CHAIN DMALIST FB0 FB1 SECONDS [MODE]
 *
 * CHAIN    physical address of a 32-byte chain list (e.g. 0x12427160)
 * DMALIST  physical address of the 80-byte DMA list it queues (0x12426b20);
 *          the GFX MEM value at +0x30 is rewritten to flip buffers
 * FB0/FB1  physical addresses of two 1280x720 ARGB8888 buffers (stride 5120)
 *
 * MODE 0 (default): static test card in FB0 (colour columns x alpha rows).
 * MODE 1: test cards in FB0 and FB1, flipped every 60 frames, with a square
 *         moving across both, to check page flips and animation.
 * Prints frames fed per second.
 *
 * Build: arm-linux-gnueabihf-gcc -static -O2 -o slfeed slfeed.c
 * SPDX-License-Identifier: GPL-2.0
 */
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define BCM_BASE	0xF7B50000u
#define BCM_Q0		0x000	/* QID * 8: cmd word 0 (addr), word 1 (size|flags) */
#define BCM_FULL_STS	0x144
#define BCM_EMP_STS	0x148

#define W		1280
#define H		720
#define STRIDE		(W * 4)

static int mfd;

static void *map_phys(uint32_t phys, size_t len, volatile void **at)
{
	uint32_t base = phys & ~0xfffu;
	uint8_t *p = mmap(NULL, len + (phys - base), PROT_READ | PROT_WRITE,
			  MAP_SHARED, mfd, base);

	if (p == MAP_FAILED) {
		perror("mmap");
		exit(1);
	}
	*at = p + (phys - base);
	return p;
}

static double now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

/*
 * Mode 0 test card: columns red, green, blue, white, black (top to bottom
 * rows use alpha ff, 80, 00), so a webcam can tell channel order and how the
 * IG plane treats alpha. Mode 1 uses a second card (rows swapped) in FB1.
 */
static void fill(volatile uint32_t *fb, int which)
{
	static const uint32_t col[] = { 0xff0000, 0x00ff00, 0x0000ff, 0xffffff, 0x000000 };
	static const uint32_t alpha[] = { 0xff, 0x80, 0x00 };
	int x, y;

	for (y = 0; y < H; y++) {
		int r = y * 3 / H;

		if (which)
			r = 2 - r;
		for (x = 0; x < W; x++)
			fb[y * W + x] = alpha[r] << 24 | col[x * 5 / W];
	}
}

/* A black-outlined white square that moves one step per frame (mode 1). */
static void square(volatile uint32_t *fb, int x0, uint32_t v)
{
	int x, y;

	for (y = H / 2 - 40; y < H / 2 + 40; y++)
		for (x = x0; x < x0 + 80 && x < W; x++)
			fb[y * W + x] = v;
}

int main(int argc, char **argv)
{
	volatile uint32_t *bcm, *dma, *fb[2];
	volatile void *p;
	uint32_t chain, dmal, fbp[2];
	double t0, tlast;
	int secs, mode, frames = 0, last = 0, cur = 0, pos = 0;

	if (argc < 6) {
		fprintf(stderr, "usage: slfeed CHAIN DMALIST FB0 FB1 SECONDS\n");
		return 1;
	}
	chain = strtoul(argv[1], NULL, 0);
	dmal = strtoul(argv[2], NULL, 0);
	fbp[0] = strtoul(argv[3], NULL, 0);
	fbp[1] = strtoul(argv[4], NULL, 0);
	secs = atoi(argv[5]);
	mode = argc > 6 ? atoi(argv[6]) : 0;

	mfd = open("/dev/mem", O_RDWR | O_SYNC);
	if (mfd < 0) {
		perror("/dev/mem");
		return 1;
	}
	map_phys(BCM_BASE, 0x1000, &p);
	bcm = p;
	map_phys(dmal, 0x50, &p);
	dma = p;
	map_phys(fbp[0], H * STRIDE, &p);
	fb[0] = p;
	map_phys(fbp[1], H * STRIDE, &p);
	fb[1] = p;

	if (dma[13] != 0xf7d10e20) {
		fprintf(stderr, "DMA list +0x34 is %08x, expected f7d10e20 (GFX MEM)\n", dma[13]);
		return 1;
	}
	printf("filling buffers\n");
	fflush(stdout);
	fill(fb[0], 0);
	if (mode == 1)
		fill(fb[1], 1);
	dma[12] = fbp[0];

	t0 = tlast = now();
	while (now() - t0 < secs) {
		if (!(bcm[BCM_EMP_STS / 4] & 1))
			continue;	/* Q0 still holds the next frame's chain */
		if (bcm[BCM_FULL_STS / 4] & 1)
			continue;
		/* Prepare the next frame, then queue it for the next vsync. */
		if (mode == 1) {
			if (frames && frames % 60 == 0) {
				square(fb[0], pos, 0);
				square(fb[1], pos, 0);
				cur ^= 1;
				dma[12] = fbp[cur];
			}
			square(fb[cur], pos, 0xff000000);
			pos = (pos + 6) % (W - 80);
			square(fb[cur], pos, 0xffffffff);
		}
		bcm[BCM_Q0 / 4] = chain;
		bcm[BCM_Q0 / 4 + 1] = 0x10000020;
		frames++;
		if (now() - tlast >= 1.0) {
			printf("%d frames/s\n", frames - last);
			fflush(stdout);
			last = frames;
			tlast = now();
		}
	}
	printf("fed %d frames in %d s\n", frames, secs);
	return 0;
}
