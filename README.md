# nano-ublk

A userspace block device in C on the Linux kernel's **ublk** driver. All I/O goes over **io_uring**:
control commands, the per-request fetch/commit loop, and the file backend's reads and writes.
It has four backends:

| backend | what it is | what it is for |
|---|---|---|
| `null` | completes every request without touching data | the cost of ublk + io_uring alone, against `null_blk` |
| `ram` | `calloc`'d memory in the server | against `brd` / `nano_blk`; also the "dies with the process" control |
| `file` | a backing file, read/written with io_uring SQEs on the queue's own ring | against `loop`; the backend that survives `kill -9` |
| `repl` | two `nano-ublk-node` processes over TCP, primary → backup chain replication, epoch fencing | failover time, and what fencing prevents |

Every number below was measured in a KVM guest (Linux 6.18.62, 4 vCPU, 2 GiB) running on WSL2 on a laptop,
so the VM is nested. **Wakeups are expensive here and the absolute numbers are noisy** (±20–30% run to run).
Treat comparisons inside one table as the result, not the absolute IOPS.

## How it works

```
fio ──► /dev/ublkb0 ──► blk-mq ──► ublk_drv ──(io_uring task_work)──► nano-ublk queue thread
                                       ▲                                   │ backend (null/ram/file/repl)
                                       └──── COMMIT_AND_FETCH_REQ ◄────────┘
```

* **Control** (`src/nano_ublk.c`): `ADD_DEV`, `SET_PARAMS`, `START_DEV`, `STOP_DEV`, `DEL_DEV`, `GET_DEV_INFO`,
  `START/END_USER_RECOVERY`, sent as `IORING_OP_URING_CMD` on `/dev/ublk-control` with 128-byte SQEs.
* **Data**: one pthread and one io_uring per hardware queue (`SINGLE_ISSUER | DEFER_TASKRUN | TASKRUN_FLAG`).
  Every tag keeps one `FETCH_REQ` outstanding. Its completion means a request is waiting, and
  `ublksrv_io_desc` (mmap'd from `/dev/ublkcN`) describes it. The thread runs the backend and answers with
  `COMMIT_AND_FETCH_REQ`, which commits the result and re-arms the tag in one SQE.
* **Batching**: all SQEs prepared while the thread drains a batch of CQEs go to the kernel in one
  `io_uring_submit_and_wait`. `--no-batch` submits each SQE on its own. `--poll-us N` spins on
  `IORING_SQ_TASKRUN` for up to N µs before it sleeps.
* **Recovery**: `--recovery reissue|fail` sets `UBLK_F_USER_RECOVERY[_REISSUE]`. After a `kill -9`,
  `nano-ublk recover --dev-id 0` takes the device over: it retries `START_USER_RECOVERY` while that returns
  `-EBUSY`, sets up the queues, then sends `END_USER_RECOVERY`.
* **Replication** (`src/backends.c`, `src/node.c`): the primary node forwards each write to the backup and
  acks only after both have it. Every message carries an epoch. On a connection error or a
  `--timeout-ms` timeout, the server sends `PROMOTE(epoch+1)` to the backup and carries on there. A node
  rejects anything older than the highest epoch it has seen (`-ESTALE`), unless it runs with `--no-fence`.

## Results

### 1. fio against in-kernel devices (`results/perf.md`)

fio randread, 4 KiB, O_DIRECT, io_uring engine, 1 job, median of 3. Latency is total latency
(`--lat_percentiles=1`). ublk runs with 1 queue and depth 128.

| device | QD1 IOPS | QD1 p50 / p99 µs | QD32 IOPS | QD32 p99 µs | QD128 IOPS | QD128 p99 µs |
|---|---:|---:|---:|---:|---:|---:|
| null_blk | 374.5k | 1.9 / 4.8 | 335.1k | 395 | 335.1k | 1335 |
| **ublk-null** | 27.2k | 26.0 / 142 | 162.3k | 684 | 142.7k | 3326 |
| brd | 259.8k | 2.3 / 26.5 | 187.3k | 922 | 235.4k | 1974 |
| nano_blk ([nano-blk](https://github.com/Other-Now/nano-blk)) | 208.5k | 3.1 / 30.1 | 168.7k | 832 | 132.8k | 4489 |
| **ublk-ram** | 25.9k | 27.8 / 167 | 193.2k | 586 | 190.4k | 2073 |
| loop (file on tmpfs) | 23.1k | 28.8 / 204 | 155.0k | 1466 | 208.1k | 2441 |
| **ublk-file** (file on tmpfs) | 8.9k | 67.1 / 741 | 114.9k | 1172 | 134.7k | 4145 |

* At **QD1**, ublk costs about 24 µs per request over the in-kernel driver (26.0 vs 1.9 µs p50). Section 4
  shows where that goes: mostly waking the server thread.
* At **QD32/128**, ublk-ram lands in the same band as brd and nano_blk (all inside this machine's noise).
  The server copies data on a second vCPU while fio submits on the first. That is more CPU in total, not
  a faster driver.
* The perf table was run before the `--poll-us` commit (which added `TASKRUN_FLAG` to the ring). The batch
  suite below was re-run afterwards for all its modes.

### 2. Batched submission, measured with perf (`results/batch.md`)

`perf stat -e task-clock,context-switches,syscalls:sys_enter_io_uring_enter -p <server>` over the middle
of each run. Median of 3.

| backend | QD | mode | IOPS | io_uring_enter / I/O | ctx switches / I/O |
|---|---:|---|---:|---:|---:|
| null | 32 | batched | 155.7k | 0.711 | 0.161 |
| null | 32 | one enter per SQE | 178.4k | 1.686 | 0.036 |
| null | 32 | batched + 50 µs poll | **222.9k** | 1.659 | 0.001 |
| null | 1 | batched | 23.2k | 0.981 | 0.973 |
| null | 1 | one enter per SQE | 24.5k | 1.961 | 0.972 |
| null | 1 | batched + 50 µs poll | **35.7k** | 2.002 | 0.014 |
| ram | 128 | batched | 141.1k | 0.499 | 0.087 |
| ram | 128 | batched + 50 µs poll | 174.5k | 1.058 | 0.001 |

* **Batching cut io_uring_enter calls per I/O by 2–2.6×, and IOPS did not go up.** The two runs of the
  unbatched mode at QD32 gave 232k and 178k, so the plain batched vs unbatched IOPS difference is inside
  the noise.
* perf showed why. The batched server empties the CQ and goes to sleep: 0.16 context switches per I/O
  against 0.04. In a nested VM each sleep and wakeup costs tens of µs.
* Spinning up to 50 µs on `IORING_SQ_TASKRUN` before sleeping brings context switches to 0.001 per I/O
  and lifts null QD32 from 156k to 223k (+43%). The syscall count goes back up (the spin path enters
  twice), and the server burns CPU while it spins.
* **The lesson:** syscall count was not the bottleneck; sleeping was.

### 3. kill -9 of the server mid-write (`results/recovery.md`)

16 threads write 32,768 blocks once each with O_DIRECT. Each block is stamped with a generation, and the
writer records every write that was acknowledged. The server is `kill -9`'d about 150 ms into the pass,
and `nano-ublk recover` is started straight away. 5 trials per variant.

| variant | recovered | kill → server ready, ms (median, max) | writes that got EIO | acked blocks lost |
|---|---:|---:|---:|---:|
| file, `RECOVERY_REISSUE` | 5/5 | 56, 87 | 0 | **0** |
| file, `RECOVERY` (in-flight fails) | 5/5 | 691, 946 | 10–13 per trial | **0** |
| ram, `RECOVERY_REISSUE` (control) | 5/5 | 62, 899 | 0 | 3,945–29,669 |
| file, no recovery flag | 0/1 | – | 22,628 | device gone |

* With REISSUE, the I/Os in flight at the kill are re-queued to the new server. The application sees only
  a stall, no errors and no lost writes. The data survives because it lives in the backing file, not in
  the process. The ram control shows that ublk does not preserve data the server held.
* Without REISSUE, the in-flight writes fail with EIO and nothing acknowledged is lost. In an earlier run
  (not in the table), **a write that returned EIO had in fact reached the file** in 2 of 5 trials. EIO
  means "unknown", not "not written".
* **Unexplained:** in fail mode, `START_USER_RECOVERY` keeps returning `-EBUSY` for 570–920 ms (median
  667), against about 7 ms with REISSUE. `function_graph` on `ublk_ch_release_work_fn`
  (`results/raw/recdbg.log`) shows the time inside the `blk_mq_end_request()` calls that fail the
  in-flight requests with EIO: 50–650 ms each, against about 100 µs for the whole function with REISSUE.
  I did not get further than that.

### 4. Replicated target: failover and fencing (`results/repl.md`)

8 writer threads continuously rewrite 512 generation-stamped blocks. After 0.7 s the primary node is
killed or frozen. 10 trials per row.

| fault | fencing | timeout | failover stall, ms (median) | acked blocks lost | trials with loss | stale writes rejected / applied |
|---|---|---:|---:|---:|---:|---:|
| `kill -9` primary | on | 200 ms | **0.6** | 0 | 0/10 | 1 / 0 |
| `SIGSTOP` primary | on | 200 ms | 206 | 0 | 0/10 | 12 / 0 |
| `SIGSTOP` primary | **off** | 200 ms | 209 | **11** | **7/10** | 0 / 11 |
| `SIGSTOP` primary | on | 50 ms | 53 | 0 | 0/10 | 13 / 0 |

* **A dead primary fails over in under 1 ms:** the kernel resets the TCP connection, so the error arrives
  at once.
* **A frozen primary costs exactly the timeout** (206 ms at 200 ms, 53 ms at 50 ms), because nothing
  tells the server it is gone.
* **Fencing:** a frozen primary still has the client's last write in its socket buffer. When it wakes up
  (after failover, after the writer has moved on), it forwards that write to the backup. Without epochs
  the backup applies it and an acknowledged newer generation is overwritten: 11 blocks lost across 7 of
  10 trials. With epochs the backup rejects it: 25 rejected, 0 lost in 20 trials.
* One `kill -9` trial took the 200 ms timeout path rather than the reset. Most likely the kill landed
  while no request was outstanding on that connection, so the next request went out on a socket whose
  peer was already closing.

### 5. Latency breakdown with ftrace and bpftrace (`results/trace.md`)

Each request is joined by sector across four points:
1. `block_rq_issue`
2. the server seeing it (`fetch`)
3. the server queueing the commit (`commit`)
4. `block_rq_complete`

**ftrace** uses block events plus `trace_marker` lines from `--trace`, on the TSC clock. Values are µs,
p50 / p99, over 20,000 requests:

| run | issue → server sees it | server work | commit → complete | total |
|---|---:|---:|---:|---:|
| ram, QD1 | **13.8** / 142 | 2.7 / 50 | 1.9 / 16 | 19.7 / 176 |
| file, QD1 | 11.7 / 60 | **23.6** / 115 | 1.8 / 4.6 | 37.7 / 151 |
| ram, QD32 | 57.3 / 367 | 1.4 / 16 | 29.6 / 180 | 91.4 / 510 |

**bpftrace** (`guest/phases.bt`) uses the same tracepoints plus uprobes on two empty `noinline` functions
in the server. It agrees on the handoff: 14.3 µs average, with the histogram mode in [8, 16) µs.

* **At QD1, about 70% of a ublk request is the handoff:** queueing task_work to the server thread and
  waking it.
* **For the file backend, the server's own io_uring read of the backing file dominates** (23.6 µs).
* **At QD32 the time is queueing on both sides,** not work.

**What tracing costs** (ublk-ram, QD1, median of 3):

| tracing | IOPS | p50 µs | p99 µs |
|---|---:|---:|---:|
| none | 31.2k | 24.4 | 102 |
| ftrace (2 events + 2 trace_marker writes per I/O) | 26.9k | 28.5 | 111 |
| bpftrace (2 tracepoints + 2 uprobes per I/O) | 10.0k | 67.1 | 545 |

**The uprobes triple the latency** (each one is a trap into the kernel, and expensive in a nested VM). So
bpftrace's *server work* average (18 µs) is mostly its own cost. ftrace's 2.7 µs is the number to
believe. The handoff phase starts in the kernel before any uprobe fires, which is why the two tools agree
on it.

## Not done / limits

* All numbers come from one noisy nested-virtualisation laptop: no bare metal and no real NVMe.
* The `file` backend sits on tmpfs, so the data survives the server's death but not the guest's. No
  `O_DIRECT` backing file and no crash-consistency test across power loss.
* No zero-copy (`UBLK_F_SUPPORT_ZERO_COPY` / `AUTO_BUF_REG`): the kernel copies data between the bio and
  the server's buffer.
* The `repl` backend is synchronous per queue (one request at a time per queue thread). It exists to
  measure failover, not throughput. There is no re-sync of a returning node and no failback after a
  second failure.
* The fail-mode EBUSY delay (section 3) is found, not explained.

## Layout and running it

```
src/nano_ublk.c  control path, queue threads, --poll-us     src/node.c     storage node (epochs, chain replication)
src/backends.c   null / ram / file (io_uring) / repl         tools/zwriter.c generation-stamped writer + checker
guest/tests.sh   suites: smoke perf batch recovery repl trace recdbg       guest/phases.bt  bpftrace script
scripts/         kernel, tools, initramfs, QEMU runner, parse.py
```

```
scripts/build-kernel.sh                 # 6.18.62 + kernel/ublk.config  ->  $UB_BUILD/k-ublk
NANO_BLK_SRC=../nano-blk scripts/build-nanoblk.sh
scripts/build-tools.sh                  # static nano-ublk binaries; fio, perf, bpftrace from Ubuntu debs (no root)
scripts/run-guest.sh smoke              # or perf | batch | recovery | repl | trace [MEM_MB] [SMP]
python3 scripts/parse.py results/raw/*.log
```

CI (`.github/workflows/ci.yml`) builds with `-Werror` and runs the smoke, recovery and repl suites in a
KVM guest on a GitHub runner.
