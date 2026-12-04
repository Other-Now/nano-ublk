/* nano-ublk backends.
 *   null  complete every request at once without touching data: the cost of
 *         ublk + io_uring alone (compare with null_blk)
 *   ram   malloc'd memory: dies with the process (the kill -9 control)
 *   file  a backing file, read/written with io_uring SQEs on the queue's own
 *         ring: the request completes from the CQE, never blocking the thread
 *   repl  two nano-ublk-node processes over TCP, primary -> backup chain
 *         replication, epoch fencing, failover to the backup on error/timeout
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "nub.h"
#include "proto.h"

static int req_bytes(const struct ublksrv_io_desc *iod) { return iod->nr_sectors << 9; }
static uint64_t req_off(const struct ublksrv_io_desc *iod) { return iod->start_sector << 9; }

/* ------------------------------------------------------------------ null */

static int null_open(struct nub_backend *b) { (void)b; return 0; }
static int null_submit(struct nub_backend *b, struct nub_queue *q, unsigned tag,
		       const struct ublksrv_io_desc *iod, void *buf)
{
	(void)b; (void)q; (void)tag; (void)buf;
	return ublksrv_get_op(iod) <= UBLK_IO_OP_WRITE ? req_bytes(iod) : 0;
}

/* ------------------------------------------------------------------- ram */

static int ram_open(struct nub_backend *b)
{
	b->priv = calloc(1, b->size); /* lazily backed: untouched pages read as 0 */
	return b->priv ? 0 : -ENOMEM;
}

static int ram_submit(struct nub_backend *b, struct nub_queue *q, unsigned tag,
		      const struct ublksrv_io_desc *iod, void *buf)
{
	(void)q; (void)tag;
	char *mem = b->priv;
	uint64_t off = req_off(iod);
	int len = req_bytes(iod);
	if (off + len > b->size)
		return -EIO;
	switch (ublksrv_get_op(iod)) {
	case UBLK_IO_OP_READ: memcpy(buf, mem + off, len); return len;
	case UBLK_IO_OP_WRITE: memcpy(mem + off, buf, len); return len;
	case UBLK_IO_OP_FLUSH: return 0;
	default: return -EOPNOTSUPP;
	}
}

/* ------------------------------------------------------------------ file */

struct file_priv { int fd; };

static int file_open(struct nub_backend *b, const struct nub_config *c)
{
	struct file_priv *p = calloc(1, sizeof *p);
	p->fd = open(c->file, O_RDWR | O_CREAT, 0600);
	if (p->fd < 0)
		return -errno;
	if (ftruncate(p->fd, b->size) < 0) /* reads past EOF would come back short */
		return -errno;
	b->priv = p;
	return 0;
}

static const struct nub_config *g_cfg;
static int file_open_cb(struct nub_backend *b) { return file_open(b, g_cfg); }

static int file_submit(struct nub_backend *b, struct nub_queue *q, unsigned tag,
		       const struct ublksrv_io_desc *iod, void *buf)
{
	struct file_priv *p = b->priv;
	int op = ublksrv_get_op(iod);
	if (op != UBLK_IO_OP_READ && op != UBLK_IO_OP_WRITE && op != UBLK_IO_OP_FLUSH)
		return -EOPNOTSUPP;
	struct io_uring_sqe *sqe = io_uring_get_sqe(&q->ring);
	if (!sqe) {
		io_uring_submit(&q->ring);
		q->submits++;
		sqe = io_uring_get_sqe(&q->ring);
		if (!sqe)
			return -EBUSY;
	}
	if (op == UBLK_IO_OP_READ)
		io_uring_prep_read(sqe, p->fd, buf, req_bytes(iod), req_off(iod));
	else if (op == UBLK_IO_OP_WRITE)
		io_uring_prep_write(sqe, p->fd, buf, req_bytes(iod), req_off(iod));
	else
		io_uring_prep_fsync(sqe, p->fd, IORING_FSYNC_DATASYNC);
	io_uring_sqe_set_data64(sqe, ud_make(UD_BACKEND, tag));
	if (!q->dev->cfg.batch) {
		io_uring_submit(&q->ring);
		q->submits++;
	}
	return NUB_ASYNC;
}

/* ------------------------------------------------------------------ repl */

struct repl_node { struct sockaddr_in addr; };
struct repl_priv {
	struct repl_node node[2];
	pthread_mutex_t mu;
	int active;        /* index of the node we write to */
	uint64_t epoch;    /* fencing token sent with every request */
	int timeout_ms;
};
struct repl_queue { int fd; uint64_t epoch; };

static int parse_hostport(const char *s, struct sockaddr_in *a)
{
	char host[64];
	const char *colon = strchr(s, ':');
	if (!colon || colon - s >= (int)sizeof host)
		return -EINVAL;
	memcpy(host, s, colon - s);
	host[colon - s] = 0;
	a->sin_family = AF_INET;
	a->sin_port = htons(atoi(colon + 1));
	return inet_pton(AF_INET, host, &a->sin_addr) == 1 ? 0 : -EINVAL;
}

static int repl_open(struct nub_backend *b)
{
	struct repl_priv *p = calloc(1, sizeof *p);
	char buf[160];
	if (!g_cfg->nodes || strlen(g_cfg->nodes) >= sizeof buf)
		return -EINVAL;
	strcpy(buf, g_cfg->nodes);
	char *comma = strchr(buf, ',');
	if (!comma)
		return -EINVAL;
	*comma = 0;
	if (parse_hostport(buf, &p->node[0].addr) || parse_hostport(comma + 1, &p->node[1].addr))
		return -EINVAL;
	pthread_mutex_init(&p->mu, NULL);
	p->epoch = 1;
	p->timeout_ms = g_cfg->timeout_ms;
	b->priv = p;
	return 0;
}

static int xfer(int fd, void *buf, size_t len, int is_send)
{
	char *c = buf;
	while (len) {
		ssize_t n = is_send ? send(fd, c, len, MSG_NOSIGNAL) : recv(fd, c, len, 0);
		if (n == 0)
			return -ECONNRESET; /* peer closed: a killed node looks like this */
		if (n < 0) {
			if (errno == EINTR) continue;
			return errno == EAGAIN ? -ETIMEDOUT : -errno;
		}
		c += n;
		len -= n;
	}
	return 0;
}

static int connect_node(struct repl_priv *p, int idx)
{
	int fd = socket(AF_INET, SOCK_STREAM, 0), one = 1;
	struct timeval tv = {.tv_sec = p->timeout_ms / 1000, .tv_usec = (p->timeout_ms % 1000) * 1000};
	setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
	setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
	setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
	if (connect(fd, (struct sockaddr *)&p->node[idx].addr, sizeof p->node[idx].addr) < 0) {
		int e = -errno;
		close(fd);
		return e;
	}
	return fd;
}

/* One request/reply round trip. Returns status (>=0 ok) or a transport error. */
static int rpc(int fd, struct nub_hdr *h, void *out, const void *in, void *rbuf, int rlen)
{
	int r = xfer(fd, h, sizeof *h, 1);
	if (!r && in && h->len) r = xfer(fd, (void *)in, h->len, 1);
	struct nub_hdr rep;
	if (!r) r = xfer(fd, &rep, sizeof rep, 0);
	if (!r && rep.magic != NUB_MAGIC) r = -EPROTO;
	if (!r && rep.status == 0 && rlen) r = xfer(fd, rbuf, rlen, 0);
	if (r) return r;
	if (out) memcpy(out, &rep, sizeof rep);
	return 1;
}

/* Called by a queue thread whose request to the active node failed. Only the
 * first thread to notice does the promotion; the rest just reconnect. */
static int repl_failover(struct repl_priv *p, uint64_t seen_epoch, int err, uint64_t t_sent)
{
	pthread_mutex_lock(&p->mu);
	int r = 0;
	if (p->epoch == seen_epoch) {
		if (p->active == 1) {
			r = -EIO; /* both nodes lost: nothing to fail over to */
		} else {
			uint64_t t_detect = nub_now_ns();
			int fd = connect_node(p, 1);
			struct nub_hdr h = {.magic = NUB_MAGIC, .op = NUB_PROMOTE, .epoch = seen_epoch + 1}, rep;
			r = fd < 0 ? fd : rpc(fd, &h, &rep, NULL, NULL, 0);
			if (fd >= 0) close(fd);
			if (r == 1 && rep.status == 0) {
				p->active = 1;
				p->epoch = seen_epoch + 1;
				uint64_t t_done = nub_now_ns();
				printf("NUB failover reason=%s epoch=%llu detect_ms=%.3f promote_ms=%.3f stall_ms=%.3f\n",
				       err == -ETIMEDOUT ? "timeout" : "conn-error", (unsigned long long)p->epoch,
				       (t_detect - t_sent) / 1e6, (t_done - t_detect) / 1e6, (t_done - t_sent) / 1e6);
				fflush(stdout);
				r = 0;
			} else {
				r = r < 0 ? r : -EIO;
			}
		}
	}
	pthread_mutex_unlock(&p->mu);
	return r;
}

static int repl_queue_init(struct nub_backend *b, struct nub_queue *q)
{
	(void)b;
	struct repl_queue *rq = calloc(1, sizeof *rq);
	rq->fd = -1;
	q->bpriv = rq;
	return 0;
}

/* Synchronous: the queue thread blocks for the round trip. Simple, and the
 * failover path is what this backend is for, not throughput. */
static int repl_submit(struct nub_backend *b, struct nub_queue *q, unsigned tag,
		       const struct ublksrv_io_desc *iod, void *buf)
{
	(void)tag;
	struct repl_priv *p = b->priv;
	struct repl_queue *rq = q->bpriv;
	int op = ublksrv_get_op(iod), len = req_bytes(iod);
	uint16_t wop;
	switch (op) {
	case UBLK_IO_OP_READ: wop = NUB_READ; break;
	case UBLK_IO_OP_WRITE: wop = NUB_WRITE; break;
	case UBLK_IO_OP_FLUSH: wop = NUB_FLUSH; len = 0; break;
	default: return -EOPNOTSUPP;
	}
	for (int attempt = 0; attempt < 4; attempt++) {
		pthread_mutex_lock(&p->mu);
		uint64_t epoch = p->epoch;
		int active = p->active;
		pthread_mutex_unlock(&p->mu);
		if (rq->fd < 0 || rq->epoch != epoch) {
			if (rq->fd >= 0) close(rq->fd);
			rq->fd = connect_node(p, active);
			rq->epoch = epoch;
			if (rq->fd < 0) {
				if (repl_failover(p, epoch, rq->fd, nub_now_ns()) < 0) return -EIO;
				continue;
			}
		}
		struct nub_hdr h = {.magic = NUB_MAGIC, .op = wop, .epoch = epoch,
				    .off = req_off(iod), .len = wop == NUB_WRITE ? len : 0}, rep;
		if (wop == NUB_READ) h.len = len;
		uint64_t t_sent = nub_now_ns();
		int r = rpc(rq->fd, &h, &rep, wop == NUB_WRITE ? buf : NULL, wop == NUB_READ ? buf : NULL,
			    wop == NUB_READ ? len : 0);
		if (r == 1) {
			if (rep.status == -ESTALE) { /* our epoch is old: re-read it and retry */
				close(rq->fd);
				rq->fd = -1;
				continue;
			}
			return rep.status < 0 ? rep.status : len;
		}
		close(rq->fd);
		rq->fd = -1;
		if (repl_failover(p, epoch, r, t_sent) < 0)
			return -EIO;
	}
	return -EIO;
}

/* --------------------------------------------------------------- registry */

struct nub_backend *nub_backend_get(const char *name, const struct nub_config *cfg)
{
	static struct nub_backend b;
	g_cfg = cfg;
	b = (struct nub_backend){.name = name, .size = cfg->size_mb << 20};
	if (!strcmp(name, "null")) {
		b.open = null_open; b.submit = null_submit;
	} else if (!strcmp(name, "ram")) {
		b.open = ram_open; b.submit = ram_submit;
	} else if (!strcmp(name, "file")) {
		if (!cfg->file) return NULL;
		b.open = file_open_cb; b.submit = file_submit; b.volatile_cache = true;
	} else if (!strcmp(name, "repl")) {
		b.open = repl_open; b.queue_init = repl_queue_init; b.submit = repl_submit;
		b.volatile_cache = true;
	} else {
		return NULL;
	}
	return &b;
}
