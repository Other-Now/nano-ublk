# nano-ublk: study sheet

A one-sitting read before an interview. Numbers are in the README; this explains them.

## 1. ublk in five sentences

1. `ublk_drv` is a blk-mq driver whose `queue_rq` does no I/O itself: it hands the request to a userspace
   process ("ublk server") and waits.
2. The handoff goes through **io_uring passthrough commands** (`IORING_OP_URING_CMD`) on the char device
   `/dev/ublkcN`. The server keeps one `UBLK_U_IO_FETCH_REQ` per tag outstanding, and the kernel
   *completes* that command when a request arrives on the tag.
3. The request is described in a read-only array of `struct ublksrv_io_desc` (op, start sector, sector
   count), which the server mmaps from `/dev/ublkcN`.
4. The server does the work, then sends `UBLK_U_IO_COMMIT_AND_FETCH_REQ` with the result. That completes
   the block request and re-arms the tag in one SQE.
5. Data moves by copy: on a write the kernel copies the bio pages into the server's per-tag buffer before
   the fetch completes, and on a read it copies back at commit. Zero-copy modes exist; I didn't use them.

Control commands (`ADD_DEV`, `SET_PARAMS`, `START_DEV` ...) are also uring_cmds, on `/dev/ublk-control`,
and need 128-byte SQEs (`IORING_SETUP_SQE128`) because `ublksrv_ctrl_cmd` is 32 bytes.

**Ordering that matters:** `START_DEV` (and `END_USER_RECOVERY`) block until every tag has a FETCH
queued. Start the queue threads first, then send START_DEV from the main thread.

## 2. Why one ring per queue thread, with DEFER_TASKRUN

* ublk requires the task that issued a tag's FETCH to be the one that commits it. One thread per queue
  owning that queue's ring is the natural fit; `SINGLE_ISSUER` tells io_uring so.
* A new request reaches the server as **task_work** (the FETCH completion has to run in the server's
  context). `DEFER_TASKRUN` means the task_work runs only when the server enters io_uring to wait for
  events: no interrupting the thread mid-loop, and completions arrive in batches.
* `TASKRUN_FLAG` makes the kernel set `IORING_SQ_TASKRUN` in the shared SQ flags while such work is
  pending. That is what `--poll-us` spins on: it is a memory read, not a syscall.

## 3. The bugs and surprises (the interview stories)

1. **DEL_DEV hung forever.** The queue threads had exited cleanly, but `DEL_DEV` sat in
   `ublk_ctrl_del_dev`, which waits for the last device reference. The server's own open `/dev/ublkc0`
   and its descriptor mmaps were that reference. Fix: munmap and close before DEL_DEV. Found by
   reading `/proc/<pid>/task/*/stack` in the guest.
2. **A test that passed for the wrong reason.** After that hang, the "repl" smoke test reported fio verify
   OK. ADD_DEV had failed with EEXIST, so fio was verifying against the *old null device*, whose per-tag
   buffers happened to echo back what was written. Fix: the helper fails hard when the server isn't
   ready. A second shell bug: `x=$(ublk_down)` runs `wait` in a subshell, which can't wait for the
   parent's child.
3. **The RAM control showed 0 lost writes.** The writer was rewriting every block about 6 times after
   recovery, so lost data was overwritten before the check. Redesigned as a single pass with the kill
   mid-pass: the ram backend then loses 4k–30k acked blocks and the file backend 0.
4. **Batching cut syscalls about 2.5× and didn't help IOPS.** perf stat on the server showed it sleeping
   (0.16 context switches per I/O); a wakeup in a nested VM is tens of µs. Polling 50 µs on
   `IORING_SQ_TASKRUN` before sleeping: 0.001 switches per I/O and +43% IOPS at QD32. Syscalls weren't the
   bottleneck; sleeping was.
5. **EIO doesn't mean "not written".** Without REISSUE, in-flight writes fail with EIO at the kill, yet in
   2 of 5 trials the block held the data of a write that had returned EIO. The server had written the
   file before it died and never committed.
6. **Fail-mode recovery is about 100× slower to start** (667 ms of `-EBUSY` vs 7 ms). `function_graph`
   puts the time in `blk_mq_end_request()` inside the release work, while it fails the in-flight requests.
   Not explained. My best guess, which I haven't verified: the writers get EIO, resubmit at once, and the
   resulting churn starves the kworker. Say it's a guess.
7. **Fencing.** A frozen (SIGSTOP) primary still holds the client's last write in its socket buffer. On
   wake-up it forwards that write to the backup with the old epoch. Without fencing, that undoes newer
   acked writes: 11 blocks in 7 of 10 trials. With fencing: 0 lost in 20 trials, 25 stale writes
   rejected. Same lesson as graphvec's zombie test.
8. **bpftrace lied about the server phase.** Each uprobe is a trap; with two per I/O, QD1 latency went
   from 24 to 67 µs. So bpftrace's "server work" of 18 µs is mostly its own cost; ftrace with trace_marker
   says 2.7 µs. The handoff phase starts in the kernel before any uprobe fires, which is why both tools
   agree on it (about 14 µs).

## 4. Recovery semantics (from ublk_cmd.h and ublk_drv.c)

| flag | in-flight I/O when the server dies | new I/O while there is no server |
|---|---|---|
| none | – | device is stopped and removed |
| `USER_RECOVERY` | fails with EIO | queued |
| `USER_RECOVERY_REISSUE` | requeued to the next server | queued |
| `USER_RECOVERY_FAIL_IO` | fails with EIO | fails with EIO |

`START_USER_RECOVERY` returns `-EBUSY` until the dead server's `/dev/ublkcN` has been released and the
device is QUIESCED (or FAIL_IO). So the new server retries in a loop.

**Data survives only if the backend outlives the process.** ublk keeps the *device* alive, not your
data. The file backend survives because the page cache holds the data; the ram backend doesn't.

## 5. Failover numbers, explained

* **kill -9 → 0.6 ms.** When a process dies, the kernel closes its sockets, so the client's blocked
  `recv` returns at once (EOF or reset). Detection is free.
* **SIGSTOP → exactly the timeout.** A paused process keeps its sockets open; only `SO_RCVTIMEO` notices.
  There is a direct trade-off: a short timeout fails over fast but misfires on a slow primary.
* Chain replication means an acked write is already on both nodes. That's why a failover can't lose an
  acked write, only stall.

## 6. Likely questions

* *Why is ublk QD1 13× slower than null_blk here?* Every request crosses into userspace and back. The
  handoff is about 14 µs of the 20 µs, and it's a thread wakeup; on bare metal it is a few µs.
  Throughput at depth is fine because the cost overlaps.
* *How would you make it faster?* Poll instead of sleeping (measured), pin the queue thread, use
  zero-copy (`AUTO_BUF_REG`) for large I/O, and use more queues.
* *Why not O_DIRECT on the backing file?* It lives on tmpfs (no O_DIRECT); on a real disk I'd use
  O_DIRECT plus fixed buffers.
* *What does fencing protect that timeouts don't?* A timeout decides when *you* move on; it can't stop
  the old primary from acting later. The epoch makes the backup refuse it.
* *What isn't covered?* Re-syncing a returning node, failback, power-loss consistency, zero-copy, bare
  metal.
