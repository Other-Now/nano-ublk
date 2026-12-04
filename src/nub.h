/* nano-ublk: a userspace block device on the kernel ublk driver. */
#ifndef NUB_H
#define NUB_H
#include <liburing.h>
#include <linux/ublk_cmd.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

#define NUB_MAX_QUEUES 16
#define NUB_MAX_DEPTH 256
#define NUB_IO_BYTES (128 * 1024) /* per-tag buffer = max request size */

/* io_uring user_data: low 16 bits tag, next 8 bits kind. */
#define UD_UBLK 0u    /* FETCH / COMMIT_AND_FETCH completion */
#define UD_BACKEND 1u /* backend read/write/fsync completion */
static inline uint64_t ud_make(unsigned kind, unsigned tag) { return (uint64_t)kind << 16 | tag; }
static inline unsigned ud_tag(uint64_t ud) { return ud & 0xffff; }
static inline unsigned ud_kind(uint64_t ud) { return (ud >> 16) & 0xff; }

/* A backend's submit() returns bytes done / -errno, or NUB_ASYNC when it
 * queued an SQE (tagged UD_BACKEND) and will be completed from the CQE. */
#define NUB_ASYNC 0x7fffffff

struct nub_queue;
struct nub_backend {
	const char *name;
	int (*open)(struct nub_backend *b);
	int (*queue_init)(struct nub_backend *b, struct nub_queue *q);
	int (*submit)(struct nub_backend *b, struct nub_queue *q, unsigned tag,
		      const struct ublksrv_io_desc *iod, void *buf);
	void (*close)(struct nub_backend *b);
	uint64_t size;          /* bytes */
	bool volatile_cache;    /* advertise a write cache so the kernel sends FLUSH */
	void *priv;
};

struct nub_config {
	const char *backend; /* null | ram | file | repl */
	const char *file;
	const char *nodes;   /* repl: "host:port,host:port" (primary first) */
	uint64_t size_mb;
	int nr_queues, depth, dev_id;
	int timeout_ms;      /* repl: per-request deadline before failover */
	int poll_us;         /* spin this long for new work before sleeping (0 = never) */
	uint64_t flags;      /* UBLK_F_* recovery flags */
	bool recover, batch, trace;
};

struct nub_dev;
struct nub_queue {
	struct nub_dev *dev;
	int qid, depth;
	struct io_uring ring;
	const struct ublksrv_io_desc *iod; /* mmap'd from /dev/ublkcN, read-only */
	void *bufs[NUB_MAX_DEPTH];
	int aborted;   /* tags that got UBLK_IO_RES_ABORT: device is stopping */
	int inflight;  /* backend SQEs not yet completed */
	pthread_t thread;
	void *bpriv;   /* backend per-queue state */
	/* counters, read by main thread at exit */
	uint64_t ios, submits, poll_misses;
};

struct nub_dev {
	struct nub_config cfg;
	struct nub_backend *be;
	struct ublksrv_ctrl_dev_info info;
	int ctrl_fd, cdev_fd, trace_fd;
	struct io_uring ctrl_ring;
	struct nub_queue q[NUB_MAX_QUEUES];
	_Atomic int ready;
};

struct nub_backend *nub_backend_get(const char *name, const struct nub_config *cfg);
void nub_trace(struct nub_queue *q, const char *phase, unsigned tag, uint64_t sector);
uint64_t nub_now_ns(void);
void nub_probe_fetch(uint64_t sector);
void nub_probe_commit(uint64_t sector);

#endif
