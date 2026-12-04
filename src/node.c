/* nano-ublk-node: a storage node for nano-ublk's repl backend.
 *
 *   nano-ublk-node --port P --file PATH --size MiB [--backup host:port] [--no-fence]
 *
 * A node with --backup is the primary: it forwards every WRITE to the backup
 * (as REPL) and only then writes locally and acks, so an acked write is on
 * both nodes.  Every request carries the sender's epoch.  A node remembers
 * the highest epoch it has seen and, unless --no-fence, rejects anything
 * older with -ESTALE.  The client promotes the backup by sending it
 * PROMOTE(epoch+1); from then on writes the old primary forwards (a "zombie"
 * that was only paused, not dead) are rejected.  --no-fence turns that check
 * off so the test can show what goes wrong without it.
 * Thread per connection, blocking I/O.  Prints counters on SIGTERM.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "proto.h"

#define MAX_IO (1 << 20)

static int g_fd, g_port;
static uint64_t g_size;
static bool g_fence = true;
static _Atomic uint64_t g_epoch;
static _Atomic uint64_t n_applied, n_fenced, n_stale_applied, n_forwarded;
static struct sockaddr_in g_backup_addr;
static bool g_has_backup;
static int g_backup_fd = -1;
static pthread_mutex_t g_backup_mu = PTHREAD_MUTEX_INITIALIZER;

static int xfer(int fd, void *buf, size_t len, int is_send)
{
	char *c = buf;
	while (len) {
		ssize_t n = is_send ? send(fd, c, len, MSG_NOSIGNAL) : recv(fd, c, len, 0);
		if (n == 0) return -ECONNRESET;
		if (n < 0) { if (errno == EINTR) continue; return -errno; }
		c += n;
		len -= n;
	}
	return 0;
}

/* Raise our epoch to e if e is newer. Returns false if e is stale. */
static bool epoch_check(uint64_t e)
{
	uint64_t cur = atomic_load(&g_epoch);
	while (e > cur && !atomic_compare_exchange_weak(&g_epoch, &cur, e)) {}
	return e >= atomic_load(&g_epoch);
}

/* Primary -> backup. Returns backup's status, or 0 if we have no backup
 * (or lost it: then we carry on alone, degraded). */
static int forward(const struct nub_hdr *h, const void *data)
{
	pthread_mutex_lock(&g_backup_mu);
	int st = 0;
	if (g_has_backup) {
		if (g_backup_fd < 0) {
			int one = 1;
			g_backup_fd = socket(AF_INET, SOCK_STREAM, 0);
			setsockopt(g_backup_fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
			if (connect(g_backup_fd, (struct sockaddr *)&g_backup_addr, sizeof g_backup_addr) < 0) {
				close(g_backup_fd);
				g_backup_fd = -1;
			}
		}
		struct nub_hdr f = *h, rep;
		f.op = NUB_REPL;
		int r = g_backup_fd < 0 ? -ENOTCONN : xfer(g_backup_fd, &f, sizeof f, 1);
		if (!r) r = xfer(g_backup_fd, (void *)data, f.len, 1);
		if (!r) r = xfer(g_backup_fd, &rep, sizeof rep, 0);
		if (r) {
			fprintf(stderr, "node %d: backup lost (%s), running degraded\n", g_port, strerror(-r));
			if (g_backup_fd >= 0) close(g_backup_fd);
			g_backup_fd = -1;
			g_has_backup = false;
		} else {
			st = rep.status;
			atomic_fetch_add(&n_forwarded, 1);
		}
	}
	pthread_mutex_unlock(&g_backup_mu);
	return st;
}

static void *conn_thread(void *arg)
{
	int fd = (int)(intptr_t)arg;
	char *buf = aligned_alloc(4096, MAX_IO);
	struct nub_hdr h;
	while (xfer(fd, &h, sizeof h, 0) == 0) {
		struct nub_hdr rep = {.magic = NUB_MAGIC, .op = h.op};
		if (h.magic != NUB_MAGIC || h.len > MAX_IO || h.off + h.len > g_size)
			break;
		bool has_body = h.op == NUB_WRITE || h.op == NUB_REPL;
		if (has_body && xfer(fd, buf, h.len, 0))
			break;
		bool fresh = epoch_check(h.epoch);
		if (!fresh && g_fence && h.op != NUB_STATS) {
			atomic_fetch_add(&n_fenced, 1);
			rep.status = -ESTALE;
		} else {
			switch (h.op) {
			case NUB_READ:
				if (pread(g_fd, buf, h.len, h.off) != (ssize_t)h.len) rep.status = -EIO;
				break;
			case NUB_WRITE:
			case NUB_REPL:
				if (h.op == NUB_WRITE) rep.status = forward(&h, buf);
				if (rep.status == 0) {
					if (pwrite(g_fd, buf, h.len, h.off) != (ssize_t)h.len) rep.status = -EIO;
					atomic_fetch_add(&n_applied, 1);
					if (!fresh) atomic_fetch_add(&n_stale_applied, 1);
				}
				break;
			case NUB_FLUSH:
				if (fdatasync(g_fd) < 0) rep.status = -errno;
				break;
			case NUB_PROMOTE:
				/* We are the primary now; nobody to replicate to. */
				pthread_mutex_lock(&g_backup_mu);
				g_has_backup = false;
				pthread_mutex_unlock(&g_backup_mu);
				fprintf(stderr, "node %d: promoted to epoch %llu\n", g_port, (unsigned long long)h.epoch);
				break;
			case NUB_STATS:
				rep.off = atomic_load(&n_applied);
				rep.epoch = atomic_load(&n_fenced);
				break;
			default:
				rep.status = -EINVAL;
			}
		}
		if (xfer(fd, &rep, sizeof rep, 1)) break;
		if (h.op == NUB_READ && rep.status == 0 && xfer(fd, buf, h.len, 1)) break;
	}
	close(fd);
	free(buf);
	return NULL;
}

static void *signal_thread(void *arg)
{
	sigset_t *s = arg;
	int sig;
	sigwait(s, &sig);
	printf("NODE {\"port\":%d,\"epoch\":%llu,\"applied\":%llu,\"forwarded\":%llu,\"fenced\":%llu,"
	       "\"stale_applied\":%llu,\"fence\":%s}\n",
	       g_port, (unsigned long long)g_epoch, (unsigned long long)n_applied,
	       (unsigned long long)n_forwarded, (unsigned long long)n_fenced,
	       (unsigned long long)n_stale_applied, g_fence ? "true" : "false");
	fflush(stdout);
	_exit(0);
}

int main(int argc, char **argv)
{
	const char *file = NULL;
	uint64_t size_mb = 64;
	static const struct option opts[] = {{"port", 1, 0, 'p'}, {"file", 1, 0, 'f'}, {"size", 1, 0, 's'},
					     {"backup", 1, 0, 'b'}, {"no-fence", 0, 0, 'n'}, {0, 0, 0, 0}};
	int o;
	while ((o = getopt_long(argc, argv, "", opts, NULL)) != -1) {
		switch (o) {
		case 'p': g_port = atoi(optarg); break;
		case 'f': file = optarg; break;
		case 's': size_mb = strtoull(optarg, 0, 10); break;
		case 'n': g_fence = false; break;
		case 'b': {
			char host[64];
			const char *c = strchr(optarg, ':');
			if (!c || c - optarg >= 64) return 2;
			memcpy(host, optarg, c - optarg);
			host[c - optarg] = 0;
			g_backup_addr.sin_family = AF_INET;
			g_backup_addr.sin_port = htons(atoi(c + 1));
			if (inet_pton(AF_INET, host, &g_backup_addr.sin_addr) != 1) return 2;
			g_has_backup = true;
			break;
		}
		default:
			fprintf(stderr, "usage: nano-ublk-node --port P --file F --size MiB [--backup h:p] [--no-fence]\n");
			return 2;
		}
	}
	if (!g_port || !file) return 2;
	g_size = size_mb << 20;
	g_fd = open(file, O_RDWR | O_CREAT, 0600);
	if (g_fd < 0 || ftruncate(g_fd, g_size) < 0) { perror(file); return 1; }

	static sigset_t s;
	sigemptyset(&s);
	sigaddset(&s, SIGTERM);
	sigaddset(&s, SIGINT);
	pthread_sigmask(SIG_BLOCK, &s, NULL);
	pthread_t st;
	pthread_create(&st, NULL, signal_thread, &s);

	int ls = socket(AF_INET, SOCK_STREAM, 0), one = 1;
	setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
	struct sockaddr_in a = {.sin_family = AF_INET, .sin_port = htons(g_port),
				.sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
	if (bind(ls, (struct sockaddr *)&a, sizeof a) < 0 || listen(ls, 64) < 0) { perror("bind"); return 1; }
	printf("NODE ready port=%d fence=%d backup=%d\n", g_port, g_fence, g_has_backup);
	fflush(stdout);
	for (;;) {
		int fd = accept(ls, NULL, NULL);
		if (fd < 0) continue;
		setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
		pthread_t t;
		pthread_create(&t, NULL, conn_thread, (void *)(intptr_t)fd);
		pthread_detach(t);
	}
}
