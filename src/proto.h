/* Wire protocol between the ublk server's "repl" backend and nano-ublk-node,
 * and between a primary node and its backup.  Fixed 32-byte header, then
 * `len` bytes of payload for WRITE/REPL requests and READ replies.
 * Host byte order: both ends run on the same machine in every test. */
#ifndef NUB_PROTO_H
#define NUB_PROTO_H
#include <stdint.h>

#define NUB_MAGIC 0x4e55424bu /* "NUBK" */

enum nub_op {
	NUB_READ = 1,
	NUB_WRITE = 2,   /* client -> primary */
	NUB_REPL = 3,    /* primary -> backup (same body as WRITE) */
	NUB_FLUSH = 4,
	NUB_PROMOTE = 5, /* client -> backup: take over at epoch `epoch` */
	NUB_STATS = 6,   /* reply carries fenced/applied counters in off/len */
};

struct nub_hdr {
	uint32_t magic;
	uint16_t op;
	uint16_t pad;
	uint64_t epoch; /* fencing token: the writer's view of the current epoch */
	uint64_t off;   /* byte offset */
	uint32_t len;   /* payload bytes */
	int32_t status; /* reply: 0 or -errno; -ESTALE means "you are fenced" */
};

_Static_assert(sizeof(struct nub_hdr) == 32, "header is 32 bytes");

#endif
