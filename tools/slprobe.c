/*
 * slprobe: report the Steam Link's HDMI timing-generator state.
 *
 * Runs under the stock Valve firmware (from run.sh, before kexec) and under
 * the new kernel. Reads the Berlin VPP CPCB0 total-line/total-pixel registers
 * through /dev/mem. Build: arm-linux-gnueabihf-gcc -static -O2 -o slprobe slprobe.c
 *
 * SPDX-License-Identifier: GPL-2.0
 */
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <setjmp.h>
#include <signal.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define VPP_BASE	0xF7F60000u
#define VPP_SIZE	0x20000u
#define CPCB0_VT_L	0x1404
#define CPCB0_VT_H	0x1405
#define CPCB0_HT_L	0x1406
#define CPCB0_HT_H	0x1407

static volatile uint32_t *vpp;

/* Some addresses in the dumped ranges are holes that raise SIGBUS. */
static sigjmp_buf bus_jmp;

static void on_sigbus(int sig)
{
	(void)sig;
	siglongjmp(bus_jmp, 1);
}

/* Read one 32-bit word; returns 0 and sets *ok=0 if it faults. */
static uint32_t safe_read(unsigned int off, int *ok)
{
	volatile uint32_t v = 0;

	if (sigsetjmp(bus_jmp, 1)) {
		*ok = 0;
		return 0;
	}
	v = vpp[off >> 2];
	/* External aborts can be imprecise; make sure this one lands here. */
	__asm__ volatile("dsb" ::: "memory");
	*ok = 1;
	return v;
}

/* 32-bit registers, offsets from VPP_BASE (0xF7F60000). */
static void dump32(const char *what, unsigned int off, unsigned int words)
{
	unsigned int i;

	printf("%-34s", what);
	for (i = 0; i < words; i++)
		printf(" %08x", (unsigned int)vpp[(off >> 2) + i]);
	printf("\n");
}

/* Byte registers at a 4-byte stride, combined into 16-bit values (L,H). */
static unsigned int r16(unsigned int idx)
{
	return ((vpp[idx + 1] & 0xff) << 8) | (vpp[idx] & 0xff);
}

static void dump_regs(void)
{
	static const struct { const char *name; unsigned int idx; } win[] = {
		{ "plane1 window", 0x1420 },
		{ "plane1 crop1 ", 0x1428 },
		{ "plane1 crop2 ", 0x1430 },
	};
	unsigned int i;

	printf("--- CPCB0 plane windows\n");
	for (i = 0; i < 3; i++)
		printf("%s  sx=%u ex=%u sy=%u ey=%u\n", win[i].name,
		       r16(win[i].idx), r16(win[i].idx + 2),
		       r16(win[i].idx + 4), r16(win[i].idx + 6));
	printf("--- front end\n");
	dump32("LDR main size, crop", 0x10414, 2);
	dump32("VP TG size, hb, vb0", 0x10134, 6);
	dump32("vpIn/vpOut pix", 0x100ec, 2);
	dump32("VP DMX ctrl,hres,vres,ht,ivt,vt", 0x12c04, 6);
}

static uint32_t reg8(unsigned int idx)
{
	return vpp[idx] & 0xff;	/* byte registers at a 4-byte stride */
}

/*
 * Kernel virtual -> physical, by walking the kernel's ARM short-descriptor
 * page tables through /dev/mem (needs !CONFIG_STRICT_DEVMEM, as on the stock
 * 3.8 kernel). Module memory (vmalloc space) is not linearly mapped, so this
 * is the only way to read a module's variables without /dev/kmem.
 * pgd: physical address of swapper_pg_dir. Stock: PHYS_OFFSET 0x01000000
 * + 0x4000.
 */
static int mem_rd32(int fd, uint64_t phys, uint32_t *v)
{
	return pread(fd, v, 4, (off_t)phys) == 4 ? 0 : -1;
}

static int kv2p(int fd, uint32_t pgd, uint32_t va, uint32_t *pa)
{
	uint32_t l1, l2;

	if (mem_rd32(fd, pgd + (va >> 20) * 4, &l1))
		return -1;
	switch (l1 & 3) {
	case 2:			/* section (supersections not handled) */
		*pa = (l1 & 0xfff00000) | (va & 0xfffff);
		return 0;
	case 1:			/* coarse page table */
		if (mem_rd32(fd, (l1 & 0xfffffc00) + ((va >> 12) & 0xff) * 4, &l2))
			return -1;
		if (l2 & 2) {	/* small page */
			*pa = (l2 & 0xfffff000) | (va & 0xfff);
			return 0;
		}
		if ((l2 & 3) == 1) {	/* large page */
			*pa = (l2 & 0xffff0000) | (va & 0xffff);
			return 0;
		}
		return -1;
	}
	return -1;
}

int main(int argc, char **argv)
{
	/* --kr VADDR LEN [PGD]: dump kernel virtual memory (e.g. a module's .bss)
	 * as 32-bit words, 8 per line. Unmapped words print as --------. */
	if (argc > 3 && !strcmp(argv[1], "--kr")) {
		uint32_t va = strtoul(argv[2], NULL, 0) & ~3u;
		uint32_t len = strtoul(argv[3], NULL, 0);
		uint32_t pgd = argc > 4 ? strtoul(argv[4], NULL, 0) : 0x01004000;
		int dfd = open("/dev/mem", O_RDONLY);
		uint32_t off;

		if (dfd < 0) {
			perror("slprobe: /dev/mem");
			return 1;
		}
		setvbuf(stdout, NULL, _IOFBF, 1 << 16);
		for (off = 0; off < len; off += 4) {
			uint32_t pa, v;

			if (!(off & 31))
				printf("%s%08x:", off ? "\n" : "", va + off);
			if (!kv2p(dfd, pgd, va + off, &pa) && !mem_rd32(dfd, pa, &v))
				printf(" %08x", v);
			else
				printf(" --------");
		}
		printf("\n");
		return 0;
	}

	/* --kv2p VADDR [PGD]: translate one kernel virtual address */
	if (argc > 2 && !strcmp(argv[1], "--kv2p")) {
		uint32_t va = strtoul(argv[2], NULL, 0);
		uint32_t pgd = argc > 3 ? strtoul(argv[3], NULL, 0) : 0x01004000;
		int dfd = open("/dev/mem", O_RDONLY);
		uint32_t pa;

		if (dfd < 0 || kv2p(dfd, pgd, va, &pa)) {
			printf("%08x: not mapped\n", va);
			return 1;
		}
		printf("%08x -> %08x\n", va, pa);
		return 0;
	}

	/* --dump PHYS LEN: dump any physical register range as 32-bit words,
	 * 8 per line, unreadable words as --------. Does not touch the VPP map. */
	if (argc > 3 && !strcmp(argv[1], "--dump")) {
		unsigned long phys = strtoul(argv[2], NULL, 0) & ~0xfffUL;
		unsigned long len = (strtoul(argv[3], NULL, 0) + 0xfff) & ~0xfffUL;
		struct sigaction sa;
		unsigned long off;
		unsigned int i;
		int dfd = open("/dev/mem", O_RDONLY | O_SYNC);

		if (dfd < 0) {
			perror("slprobe: /dev/mem");
			return 1;
		}
		vpp = mmap(NULL, len, PROT_READ, MAP_SHARED, dfd, phys);
		if (vpp == MAP_FAILED) {
			perror("slprobe: mmap");
			return 1;
		}
		memset(&sa, 0, sizeof(sa));
		sa.sa_handler = on_sigbus;
		sigaction(SIGBUS, &sa, NULL);
		setvbuf(stdout, NULL, _IOFBF, 1 << 16);
		for (off = 0; off < len; off += 32) {
			printf("%08lx:", phys + off);
			for (i = 0; i < 8; i++) {
				int ok;
				uint32_t v = safe_read(off + i * 4, &ok);

				if (ok)
					printf(" %08x", (unsigned int)v);
				else
					printf(" --------");
			}
			printf("\n");
		}
		return 0;
	}

	/* --r32 PHYS / --w32 PHYS VAL: any 32-bit register, by physical address */
	if (argc > 2 && (!strcmp(argv[1], "--r32") || (argc > 3 && !strcmp(argv[1], "--w32")))) {
		unsigned long phys = strtoul(argv[2], NULL, 0);
		unsigned long page = phys & ~0xfffUL;
		int w = !strcmp(argv[1], "--w32");
		int mfd = open("/dev/mem", (w ? O_RDWR : O_RDONLY) | O_SYNC);
		volatile uint32_t *m;
		uint32_t before;

		if (mfd < 0) {
			perror("slprobe: /dev/mem");
			return 1;
		}
		m = mmap(NULL, 0x1000, w ? PROT_READ | PROT_WRITE : PROT_READ, MAP_SHARED, mfd, page);
		if (m == MAP_FAILED) {
			perror("slprobe: mmap");
			return 1;
		}
		before = m[(phys - page) >> 2];
		if (w) {
			m[(phys - page) >> 2] = strtoul(argv[3], NULL, 0);
			printf("%08lx: %08x -> wrote %08lx, reads back %08x\n", phys, before,
			       strtoul(argv[3], NULL, 0), (unsigned int)m[(phys - page) >> 2]);
		} else {
			printf("%08lx: %08x\n", phys, before);
		}
		return 0;
	}

	int rw = argc > 1 && !strcmp(argv[1], "--wb");
	int fd = open("/dev/mem", (rw ? O_RDWR : O_RDONLY) | O_SYNC);
	unsigned int vt, ht, i;
	const char *mode = "unknown";

	if (fd < 0) {
		perror("slprobe: /dev/mem");
		return 1;
	}
	vpp = mmap(NULL, VPP_SIZE, rw ? PROT_READ | PROT_WRITE : PROT_READ, MAP_SHARED, fd, VPP_BASE);
	if (vpp == MAP_FAILED) {
		perror("slprobe: mmap");
		return 1;
	}

	vt = (reg8(CPCB0_VT_H) << 8) | reg8(CPCB0_VT_L);
	ht = (reg8(CPCB0_HT_H) << 8) | reg8(CPCB0_HT_L);
	if (vt == 524 && ht == 857)
		mode = "480p59.94";
	else if (vt == 1124 && ht == 2199)
		mode = "1080p60";
	else if (vt == 749 && ht == 1649)
		mode = "720p60";
	else if (vt == 0)
		mode = "timing generator off";

	printf("cpcb0_vtotal=%u\ncpcb0_htotal=%u\nmode=%s\n", vt, ht, mode);

	/* --rb IDX [N]: read N byte registers starting at byte-register index IDX
	 * (address = 0xF7F60000 + IDX*4, as in Marvell's maddr.h) */
	if (argc > 2 && !strcmp(argv[1], "--rb")) {
		unsigned int idx = strtoul(argv[2], NULL, 0);
		unsigned int n = argc > 3 ? strtoul(argv[3], NULL, 0) : 1;

		for (i = 0; i < n; i++)
			printf("%04x: %02x%s", idx + i, (unsigned int)(vpp[idx + i] & 0xff),
			       (i % 8 == 7 || i == n - 1) ? "\n" : "  ");
		return 0;
	}
	/* --wb IDX VAL: write one byte register, print old -> new */
	if (argc > 3 && rw) {
		unsigned int idx = strtoul(argv[2], NULL, 0);
		unsigned int val = strtoul(argv[3], NULL, 0) & 0xff;
		unsigned int old = vpp[idx] & 0xff;

		vpp[idx] = val;
		printf("%04x: %02x -> %02x (reads back %02x)\n", idx, old, val,
		       (unsigned int)(vpp[idx] & 0xff));
		return 0;
	}
	if (argc > 1 && !strcmp(argv[1], "--fld")) {
		/* Sample CPCB0 field status + DEINT field status every 4 ms for ~200 ms. */
		for (i = 0; i < 50; i++) {
			printf("%u%u ", (unsigned int)(vpp[0x12c50 >> 2] & 1),
			       (unsigned int)(vpp[0x12d60 >> 2] & 1));
			usleep(4000);
		}
		printf("\n(pairs are CPCB0_FLD_STS, DEINT_FLD_STS; alternating = field mode)\n");
		return 0;
	}
	if (argc > 1 && !strcmp(argv[1], "--vp")) {
		struct sigaction sa;

		memset(&sa, 0, sizeof(sa));
		sa.sa_handler = on_sigbus;
		sigaction(SIGBUS, &sa, NULL);
		setvbuf(stdout, NULL, _IOLBF, 0);
		/* Video processor misc + front end/deinterlacer blocks, 32-bit words. */
		static const unsigned int ranges[][2] = {
			{ 0x10000, 0x10180 }, { 0x10400, 0x10440 }, { 0x12c00, 0x12e00 },
		};
		unsigned int r, off;

		for (r = 0; r < 3; r++)
			for (off = ranges[r][0]; off < ranges[r][1]; off += 32) {
				printf("%05x:", off);
				for (i = 0; i < 8; i++) {
					int ok;
					uint32_t v = safe_read(off + i * 4, &ok);

					if (ok)
						printf(" %08x", (unsigned int)v);
					else
						printf(" --------");
				}
				printf("\n");
			}
		return 0;
	}
	if (argc > 1 && argv[1][0] == '-' && argv[1][1] == '-') {
		dump_regs();
		return 0;
	}
	if (argc > 1 && argv[1][0] == '-' && argv[1][1] == 'v') {
		printf("--- CPCB0 registers 0x1400..0x14ff (byte regs) ---\n");
		for (i = 0x1400; i < 0x1500; i++)
			printf("%04x: %02x%s", i, reg8(i), (i & 7) == 7 ? "\n" : "  ");
	}
	return 0;
}
