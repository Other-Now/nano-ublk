/* zwriter: generation-stamped block writer and checker for the failover and
 * zombie-fencing tests.
 *
 *   zwriter write DEV --secs S --state FILE [--threads T] [--blocks B] [--rounds N]
 *       T threads, each owning B consecutive 4 KiB blocks, rewrite their
 *       blocks round-robin with O_DIRECT; every block carries
 *       {magic, block, generation}.  The last *acknowledged* generation of
 *       each block goes to FILE.  Prints max write latency and every stall
 *       over 5 ms (the failover window as the application sees it).
 *   zwriter check DEV --state FILE
 *       Reads every block back.  lost = block holds an older generation than
 *       the last one acknowledged (an acked write was undone).
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define BS 4096
#define MAGIC 0x5a575254u

struct blk { uint32_t magic; uint32_t pad; uint64_t block; uint64_t gen; };

static const char *g_dev;
static int g_threads = 4, g_blocks = 64;
static double g_secs = 3;
static uint64_t g_rounds; /* 0 = until --secs; else stop after this many passes */
static uint64_t *g_acked;
static uint64_t g_ops, g_errs, g_max_ns;
static uint64_t g_t0;
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;

static uint64_t now_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + ts.tv_nsec;
}

static void *writer(void *arg)
{
	int id = (int)(intptr_t)arg;
	int fd = open(g_dev, O_RDWR | O_DIRECT);
	if (fd < 0) { perror(g_dev); exit(1); }
	struct blk *b = aligned_alloc(BS, BS);
	memset(b, 0xab, BS);
	uint64_t end = g_t0 + (uint64_t)(g_secs * 1e9), ops = 0, errs = 0, maxns = 0;
	for (uint64_t gen = 1; now_ns() < end && (!g_rounds || gen <= g_rounds); gen++) {
		for (int i = 0; i < g_blocks && now_ns() < end; i++) {
			uint64_t blk = (uint64_t)id * g_blocks + i;
			b->magic = MAGIC;
			b->block = blk;
			b->gen = gen;
			uint64_t t = now_ns();
			ssize_t n = pwrite(fd, b, BS, blk * BS);
			uint64_t lat = now_ns() - t;
			if (n == BS) {
				g_acked[blk] = gen; /* only this thread writes this block */
				ops++;
			} else {
				errs++;
			}
			if (lat > maxns) maxns = lat;
			if (lat > 5000000)
				printf("ZW stall thread=%d at_ms=%.1f lat_ms=%.3f ok=%d\n", id, (t - g_t0) / 1e6,
				       lat / 1e6, n == BS);
		}
	}
	pthread_mutex_lock(&g_mu);
	g_ops += ops;
	g_errs += errs;
	if (maxns > g_max_ns) g_max_ns = maxns;
	pthread_mutex_unlock(&g_mu);
	close(fd);
	return NULL;
}

int main(int argc, char **argv)
{
	if (argc < 3) goto usage;
	const char *mode = argv[1], *state = NULL;
	g_dev = argv[2];
	for (int i = 3; i + 1 < argc; i += 2) {
		if (!strcmp(argv[i], "--secs")) g_secs = atof(argv[i + 1]);
		else if (!strcmp(argv[i], "--rounds")) g_rounds = strtoull(argv[i + 1], 0, 10);
		else if (!strcmp(argv[i], "--state")) state = argv[i + 1];
		else if (!strcmp(argv[i], "--threads")) g_threads = atoi(argv[i + 1]);
		else if (!strcmp(argv[i], "--blocks")) g_blocks = atoi(argv[i + 1]);
		else goto usage;
	}
	if (!state) goto usage;
	size_t nblk = (size_t)g_threads * g_blocks;
	g_acked = calloc(nblk, sizeof *g_acked);

	if (!strcmp(mode, "write")) {
		pthread_t t[64];
		g_t0 = now_ns();
		for (int i = 0; i < g_threads; i++) pthread_create(&t[i], NULL, writer, (void *)(intptr_t)i);
		for (int i = 0; i < g_threads; i++) pthread_join(t[i], NULL);
		FILE *f = fopen(state, "wb");
		fwrite(&nblk, sizeof nblk, 1, f);
		fwrite(g_acked, sizeof *g_acked, nblk, f);
		fclose(f);
		printf("ZW {\"ops\":%llu,\"errors\":%llu,\"max_lat_ms\":%.3f,\"secs\":%.2f}\n",
		       (unsigned long long)g_ops, (unsigned long long)g_errs, g_max_ns / 1e6, g_secs);
		return 0;
	}
	if (!strcmp(mode, "check")) {
		FILE *f = fopen(state, "rb");
		if (!f || fread(&nblk, sizeof nblk, 1, f) != 1) { perror(state); return 1; }
		g_acked = realloc(g_acked, nblk * sizeof *g_acked);
		if (fread(g_acked, sizeof *g_acked, nblk, f) != nblk) return 1;
		fclose(f);
		int fd = open(g_dev, O_RDONLY | O_DIRECT);
		if (fd < 0) { perror(g_dev); return 1; }
		struct blk *b = aligned_alloc(BS, BS);
		uint64_t ok = 0, lost = 0, ahead = 0, corrupt = 0;
		for (size_t i = 0; i < nblk; i++) {
			if (pread(fd, b, BS, i * BS) != BS) { corrupt++; continue; }
			if (g_acked[i] == 0) { ok++; continue; } /* never written */
			if (b->magic != MAGIC || b->block != i) corrupt++;
			else if (b->gen < g_acked[i]) {
				lost++;
				printf("ZC lost block=%zu has_gen=%llu acked_gen=%llu\n", i,
				       (unsigned long long)b->gen, (unsigned long long)g_acked[i]);
			} else if (b->gen > g_acked[i]) ahead++; /* a write that failed client-side but landed */
			else ok++;
		}
		printf("ZC {\"blocks\":%zu,\"ok\":%llu,\"lost\":%llu,\"ahead\":%llu,\"corrupt\":%llu}\n", nblk,
		       (unsigned long long)ok, (unsigned long long)lost, (unsigned long long)ahead,
		       (unsigned long long)corrupt);
		return lost || corrupt ? 3 : 0;
	}
usage:
	fprintf(stderr, "usage: zwriter write|check DEV --state FILE [--secs S --threads T --blocks B]\n");
	return 2;
}
