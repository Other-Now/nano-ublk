/* nano-ublk: userspace block device server on the kernel ublk driver.
 *
 *   nano-ublk add     --backend null|ram|file|repl [options]   run a new device
 *   nano-ublk recover --dev-id N --backend ...                 take over a device
 *                                                              whose server died
 *   nano-ublk del     --dev-id N                               remove a device
 *
 * Control path: UBLK_U_CMD_* uring_cmds on /dev/ublk-control (128-byte SQEs).
 * Data path: one pthread per hardware queue, each with its own io_uring.  For
 * every tag the thread keeps one FETCH_REQ (later COMMIT_AND_FETCH_REQ)
 * uring_cmd outstanding on /dev/ublkcN; its completion means "the kernel
 * queued a request on this tag", described by the shared ublksrv_io_desc.
 * The thread runs the backend and commits the result with the next
 * COMMIT_AND_FETCH_REQ, which also re-arms the tag.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "nub.h"

static struct nub_dev g_dev;

uint64_t nub_now_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + ts.tv_nsec;
}

static void die(const char *what, int err)
{
	fprintf(stderr, "nano-ublk: %s: %s\n", what, strerror(err < 0 ? -err : err));
	exit(1);
}

/* ---------------------------------------------------------------- control */

static int ctrl_cmd(struct nub_dev *d, unsigned op, int dev_id, void *buf, unsigned len, uint64_t data0)
{
	struct io_uring_sqe *sqe = io_uring_get_sqe(&d->ctrl_ring);
	struct io_uring_cqe *cqe;
	if (!sqe)
		return -EBUSY;
	memset(sqe, 0, 128); /* SQE128 ring: the command lives in the 80-byte tail */
	sqe->opcode = IORING_OP_URING_CMD;
	sqe->fd = d->ctrl_fd;
	sqe->cmd_op = op;
	struct ublksrv_ctrl_cmd *c = (struct ublksrv_ctrl_cmd *)sqe->cmd;
	c->dev_id = dev_id;
	c->queue_id = (uint16_t)-1;
	c->addr = (uint64_t)(uintptr_t)buf;
	c->len = len;
	c->data[0] = data0;
	int r = io_uring_submit(&d->ctrl_ring);
	if (r < 0)
		return r;
	r = io_uring_wait_cqe(&d->ctrl_ring, &cqe);
	if (r < 0)
		return r;
	r = cqe->res;
	io_uring_cqe_seen(&d->ctrl_ring, cqe);
	return r;
}

static void ctrl_open(struct nub_dev *d)
{
	d->ctrl_fd = open("/dev/ublk-control", O_RDWR);
	if (d->ctrl_fd < 0)
		die("open /dev/ublk-control", errno);
	int r = io_uring_queue_init(4, &d->ctrl_ring, IORING_SETUP_SQE128);
	if (r < 0)
		die("ctrl ring", r);
}

/* --------------------------------------------------------------- tracing */

/* --trace: one ftrace marker per phase, so a request's kernel events
 * (block_rq_issue/complete) and server phases share one clock and buffer. */
void nub_trace(struct nub_queue *q, const char *phase, unsigned tag, uint64_t sector)
{
	char line[96];
	int n = snprintf(line, sizeof line, "nub %s q=%d t=%u s=%llu\n", phase, q->qid, tag,
			 (unsigned long long)sector);
	if (write(q->dev->trace_fd, line, n) < 0) { /* best effort */ }
}

/* ------------------------------------------------------------- data path */

static void queue_cmd(struct nub_queue *q, unsigned tag, unsigned op, int result)
{
	struct io_uring_sqe *sqe = io_uring_get_sqe(&q->ring);
	if (!sqe) { /* ring full: flush what we have and retry */
		io_uring_submit(&q->ring);
		q->submits++;
		sqe = io_uring_get_sqe(&q->ring);
		if (!sqe)
			die("no sqe", EBUSY);
	}
	memset(sqe, 0, sizeof *sqe);
	sqe->opcode = IORING_OP_URING_CMD;
	sqe->fd = q->dev->cdev_fd;
	sqe->cmd_op = op;
	struct ublksrv_io_cmd *c = (struct ublksrv_io_cmd *)sqe->cmd;
	c->q_id = q->qid;
	c->tag = tag;
	c->result = result;
	c->addr = (uint64_t)(uintptr_t)q->bufs[tag];
	io_uring_sqe_set_data64(sqe, ud_make(UD_UBLK, tag));
	if (!q->dev->cfg.batch) { /* unbatched baseline: one io_uring_enter per SQE */
		io_uring_submit(&q->ring);
		q->submits++;
	}
}

/* Empty, never inlined: attach points for bpftrace uprobes. They cost one
 * call when nobody is attached. */
__attribute__((noinline)) void nub_probe_fetch(uint64_t sector) { __asm__ volatile("" ::"r"(sector)); }
__attribute__((noinline)) void nub_probe_commit(uint64_t sector) { __asm__ volatile("" ::"r"(sector)); }

static void commit(struct nub_queue *q, unsigned tag, int res)
{
	nub_probe_commit(q->iod[tag].start_sector);
	if (q->dev->cfg.trace)
		nub_trace(q, "commit", tag, q->iod[tag].start_sector);
	q->ios++;
	queue_cmd(q, tag, UBLK_U_IO_COMMIT_AND_FETCH_REQ, res);
}

static void handle_request(struct nub_queue *q, unsigned tag)
{
	const struct ublksrv_io_desc *iod = &q->iod[tag];
	nub_probe_fetch(iod->start_sector);
	if (q->dev->cfg.trace)
		nub_trace(q, "fetch", tag, iod->start_sector);
	int r = q->dev->be->submit(q->dev->be, q, tag, iod, q->bufs[tag]);
	if (r == NUB_ASYNC)
		q->inflight++;
	else
		commit(q, tag, r);
}

/* --poll-us: hand the pending commits to the kernel without sleeping, then
 * spin (no syscalls) until the kernel flags new work -- a request for us
 * arrives as deferred task_work, which sets IORING_SQ_TASKRUN -- or a CQE
 * shows up, or the budget runs out.  Only then block.  Trades CPU for not
 * paying a sleep + wakeup per batch. */
static int poll_then_wait(struct nub_queue *q, int poll_us)
{
	int r = io_uring_submit_and_get_events(&q->ring);
	if (r < 0 || io_uring_cq_ready(&q->ring))
		return r;
	uint64_t end = nub_now_ns() + (uint64_t)poll_us * 1000;
	while (!io_uring_cq_ready(&q->ring) &&
	       !(IO_URING_READ_ONCE(*q->ring.sq.kflags) & IORING_SQ_TASKRUN)) {
		if (nub_now_ns() > end) {
			q->poll_misses++;
			break;
		}
		__builtin_ia32_pause();
	}
	q->submits++; /* the submit_and_get_events above */
	return io_uring_submit_and_wait(&q->ring, 1); /* runs the task_work; sleeps only on a miss */
}

static void *queue_thread(void *arg)
{
	struct nub_queue *q = arg;
	struct nub_dev *d = q->dev;
	struct io_uring_params p = {0};
	/* Only this thread touches the ring; run completion task_work only when
	 * we enter the kernel to wait, not as an interrupting signal.  With
	 * TASKRUN_FLAG the kernel also sets IORING_SQ_TASKRUN while such work
	 * (a new ublk request, a backend completion) is pending. */
	p.flags = IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN | IORING_SETUP_TASKRUN_FLAG;
	int r = io_uring_queue_init_params(2 * q->depth + 8, &q->ring, &p);
	if (r < 0)
		die("queue ring", r);
	if (d->be->queue_init && (r = d->be->queue_init(d->be, q)) < 0)
		die("backend queue init", r);
	for (int t = 0; t < q->depth; t++)
		queue_cmd(q, t, UBLK_U_IO_FETCH_REQ, 0);
	io_uring_submit(&q->ring);
	q->submits++;
	atomic_fetch_add(&d->ready, 1);

	while (q->aborted < q->depth || q->inflight > 0) {
		/* Batched: every SQE prepared while draining the last batch of CQEs
		 * goes to the kernel in this one io_uring_enter, which also waits. */
		if (d->cfg.poll_us)
			r = poll_then_wait(q, d->cfg.poll_us);
		else
			r = io_uring_submit_and_wait(&q->ring, 1);
		q->submits++;
		if (r < 0 && r != -EINTR && r != -EBUSY)
			die("submit_and_wait", r);
		struct io_uring_cqe *cqe;
		unsigned head, n = 0;
		io_uring_for_each_cqe(&q->ring, head, cqe) {
			unsigned tag = ud_tag(cqe->user_data);
			n++;
			if (ud_kind(cqe->user_data) == UD_BACKEND) {
				q->inflight--;
				commit(q, tag, cqe->res);
			} else if (cqe->res == UBLK_IO_RES_OK) {
				handle_request(q, tag);
			} else if (cqe->res == UBLK_IO_RES_ABORT) {
				q->aborted++; /* device stopping: do not re-arm */
			} else {
				fprintf(stderr, "nano-ublk: q%d tag %u: io cmd res %d\n", q->qid, tag, cqe->res);
				q->aborted++;
			}
		}
		io_uring_cq_advance(&q->ring, n);
	}
	io_uring_queue_exit(&q->ring);
	return NULL;
}

static int queue_setup(struct nub_dev *d, int qid)
{
	struct nub_queue *q = &d->q[qid];
	q->dev = d;
	q->qid = qid;
	q->depth = d->info.queue_depth;
	long pg = sysconf(_SC_PAGESIZE);
	size_t max_sz = (UBLK_MAX_QUEUE_DEPTH * sizeof(struct ublksrv_io_desc) + pg - 1) & ~(pg - 1);
	size_t sz = (q->depth * sizeof(struct ublksrv_io_desc) + pg - 1) & ~(pg - 1);
	q->iod = mmap(NULL, sz, PROT_READ, MAP_SHARED | MAP_POPULATE, d->cdev_fd,
		      UBLKSRV_CMD_BUF_OFFSET + qid * max_sz);
	if (q->iod == MAP_FAILED)
		return -errno;
	for (int t = 0; t < q->depth; t++)
		if (posix_memalign(&q->bufs[t], 4096, NUB_IO_BYTES))
			return -ENOMEM;
	return 0;
}

/* ------------------------------------------------------------------ main */

static void usage(void)
{
	fprintf(stderr,
		"usage: nano-ublk add|recover|del [--dev-id N] [--backend null|ram|file|repl]\n"
		"         [--file PATH] [--size MiB] [--nodes h:p,h:p] [--timeout-ms N]\n"
		"         [-q queues] [-d depth] [--recovery none|reissue|fail] [--no-batch] [--poll-us N] [--trace]\n");
	exit(2);
}

static uint64_t parse_recovery(const char *s)
{
	if (!strcmp(s, "none")) return 0;
	if (!strcmp(s, "reissue")) return UBLK_F_USER_RECOVERY | UBLK_F_USER_RECOVERY_REISSUE;
	if (!strcmp(s, "fail")) return UBLK_F_USER_RECOVERY; /* in-flight I/O fails with EIO */
	usage();
	return 0;
}

int main(int argc, char **argv)
{
	struct nub_dev *d = &g_dev;
	struct nub_config *c = &d->cfg;
	*c = (struct nub_config){.backend = "ram", .size_mb = 256, .nr_queues = 1, .depth = 128,
				 .dev_id = -1, .timeout_ms = 200, .batch = true};
	if (argc < 2)
		usage();
	const char *cmd = argv[1];
	static const struct option opts[] = {
		{"dev-id", 1, 0, 'i'}, {"backend", 1, 0, 'b'}, {"file", 1, 0, 'f'},
		{"size", 1, 0, 's'}, {"nodes", 1, 0, 'n'}, {"timeout-ms", 1, 0, 't'},
		{"queues", 1, 0, 'q'}, {"depth", 1, 0, 'd'}, {"recovery", 1, 0, 'r'},
		{"no-batch", 0, 0, 'B'}, {"trace", 0, 0, 'T'}, {"poll-us", 1, 0, 'P'},
		{0, 0, 0, 0}};
	int o;
	optind = 2;
	while ((o = getopt_long(argc, argv, "q:d:", opts, NULL)) != -1) {
		switch (o) {
		case 'i': c->dev_id = atoi(optarg); break;
		case 'b': c->backend = optarg; break;
		case 'f': c->file = optarg; break;
		case 's': c->size_mb = strtoull(optarg, 0, 10); break;
		case 'n': c->nodes = optarg; break;
		case 't': c->timeout_ms = atoi(optarg); break;
		case 'q': c->nr_queues = atoi(optarg); break;
		case 'd': c->depth = atoi(optarg); break;
		case 'r': c->flags = parse_recovery(optarg); break;
		case 'B': c->batch = false; break;
		case 'T': c->trace = true; break;
		case 'P': c->poll_us = atoi(optarg); break;
		default: usage();
		}
	}
	if (c->nr_queues < 1 || c->nr_queues > NUB_MAX_QUEUES || c->depth < 1 || c->depth > NUB_MAX_DEPTH)
		usage();
	ctrl_open(d);

	if (!strcmp(cmd, "del")) {
		if (c->dev_id < 0) usage();
		int r1 = ctrl_cmd(d, UBLK_U_CMD_STOP_DEV, c->dev_id, NULL, 0, 0);
		int r2 = ctrl_cmd(d, UBLK_U_CMD_DEL_DEV, c->dev_id, NULL, 0, 0);
		printf("NUB del dev=%d stop=%d del=%d\n", c->dev_id, r1, r2);
		return r2 < 0;
	}
	c->recover = !strcmp(cmd, "recover");
	if (!c->recover && strcmp(cmd, "add"))
		usage();

	d->be = nub_backend_get(c->backend, c);
	if (!d->be) usage();
	int r = d->be->open(d->be);
	if (r < 0) die("backend open", r);
	if (c->trace && (d->trace_fd = open("/sys/kernel/tracing/trace_marker", O_WRONLY)) < 0)
		die("trace_marker", errno);

	/* Block termination signals in every thread; main waits for them. */
	sigset_t sigs;
	sigemptyset(&sigs);
	sigaddset(&sigs, SIGTERM);
	sigaddset(&sigs, SIGINT);
	pthread_sigmask(SIG_BLOCK, &sigs, NULL);

	if (c->recover) {
		/* The old server must be gone (its /dev/ublkcN closed) before the
		 * kernel lets us start recovery; until then it says -EBUSY. */
		if (c->dev_id < 0) usage();
		r = ctrl_cmd(d, UBLK_U_CMD_GET_DEV_INFO, c->dev_id, &d->info, sizeof d->info, 0);
		if (r < 0) die("GET_DEV_INFO", r);
		uint64_t t0 = nub_now_ns();
		for (int i = 0; i < 500; i++) {
			r = ctrl_cmd(d, UBLK_U_CMD_START_USER_RECOVERY, c->dev_id, NULL, 0, 0);
			if (r != -EBUSY) break;
			usleep(2000);
		}
		if (r < 0) die("START_USER_RECOVERY", r);
		fprintf(stderr, "nano-ublk: recovery started after %.1f ms of EBUSY\n",
			(nub_now_ns() - t0) / 1e6);
	} else {
		d->info = (struct ublksrv_ctrl_dev_info){
			.nr_hw_queues = c->nr_queues, .queue_depth = c->depth,
			.max_io_buf_bytes = NUB_IO_BYTES, .dev_id = (uint32_t)c->dev_id,
			.flags = UBLK_F_CMD_IOCTL_ENCODE | c->flags};
		r = ctrl_cmd(d, UBLK_U_CMD_ADD_DEV, c->dev_id, &d->info, sizeof d->info, 0);
		if (r < 0) die("ADD_DEV", r);
		struct ublk_params p = {
			.len = sizeof p, .types = UBLK_PARAM_TYPE_BASIC,
			.basic = {.attrs = d->be->volatile_cache ? UBLK_ATTR_VOLATILE_CACHE : 0,
				  .logical_bs_shift = 9, .physical_bs_shift = 12,
				  .io_opt_shift = 12, .io_min_shift = 9,
				  .max_sectors = NUB_IO_BYTES >> 9, .dev_sectors = d->be->size >> 9}};
		r = ctrl_cmd(d, UBLK_U_CMD_SET_PARAMS, d->info.dev_id, &p, sizeof p, 0);
		if (r < 0) die("SET_PARAMS", r);
	}

	char path[64];
	snprintf(path, sizeof path, "/dev/ublkc%u", d->info.dev_id);
	for (int i = 0; i < 100 && (d->cdev_fd = open(path, O_RDWR)) < 0; i++)
		usleep(10000); /* devtmpfs node can lag ADD_DEV */
	if (d->cdev_fd < 0) die(path, errno);
	for (int i = 0; i < d->info.nr_hw_queues; i++)
		if ((r = queue_setup(d, i)) < 0) die("queue setup", r);
	for (int i = 0; i < d->info.nr_hw_queues; i++)
		pthread_create(&d->q[i].thread, NULL, queue_thread, &d->q[i]);
	while (atomic_load(&d->ready) < d->info.nr_hw_queues)
		usleep(1000);

	/* START_DEV / END_USER_RECOVERY wait until every tag has a FETCH queued. */
	if (c->recover)
		r = ctrl_cmd(d, UBLK_U_CMD_END_USER_RECOVERY, d->info.dev_id, NULL, 0, getpid());
	else
		r = ctrl_cmd(d, UBLK_U_CMD_START_DEV, d->info.dev_id, NULL, 0, getpid());
	if (r < 0) die(c->recover ? "END_USER_RECOVERY" : "START_DEV", r);
	printf("NUB ready dev=/dev/ublkb%u pid=%d backend=%s queues=%d depth=%d batch=%d poll_us=%d flags=0x%llx\n",
	       d->info.dev_id, getpid(), c->backend, d->info.nr_hw_queues, d->info.queue_depth,
	       c->batch, c->poll_us, (unsigned long long)d->info.flags);
	fflush(stdout);

	int sig;
	sigwait(&sigs, &sig);
	ctrl_cmd(d, UBLK_U_CMD_STOP_DEV, d->info.dev_id, NULL, 0, 0);
	uint64_t ios = 0, submits = 0, misses = 0;
	for (int i = 0; i < d->info.nr_hw_queues; i++) {
		pthread_join(d->q[i].thread, NULL);
		ios += d->q[i].ios;
		submits += d->q[i].submits;
		misses += d->q[i].poll_misses;
	}
	/* DEL_DEV waits until the last reference to the device is gone, and
	 * our open /dev/ublkcN (plus the descriptor mmaps) is one of them. */
	long pg = sysconf(_SC_PAGESIZE);
	for (int i = 0; i < d->info.nr_hw_queues; i++)
		munmap((void *)d->q[i].iod, (d->q[i].depth * sizeof(struct ublksrv_io_desc) + pg - 1) & ~(pg - 1));
	close(d->cdev_fd);
	r = ctrl_cmd(d, UBLK_U_CMD_DEL_DEV, d->info.dev_id, NULL, 0, 0);
	printf("NUB exit dev=%u ios=%llu io_uring_enter=%llu per_io=%.3f poll_misses=%llu del=%d\n",
	       d->info.dev_id, (unsigned long long)ios, (unsigned long long)submits,
	       ios ? (double)submits / ios : 0, (unsigned long long)misses, r);
	if (d->be->close) d->be->close(d->be);
	return 0;
}
