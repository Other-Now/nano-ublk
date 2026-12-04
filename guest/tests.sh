# nano-ublk guest suites (busybox sh), run by /init:  sh /tests.sh SUITE
#   smoke     fio verify on every backend; graceful stop/del
#   perf      fio randread 4k, QD 1/32/128: ublk vs null_blk / brd / nano_blk / loop
#   batch     batched vs per-SQE io_uring_enter, with perf stat on the server
#   recovery  kill -9 the server mid-write, recover, check for lost acked writes
#   repl      failover time (kill -9 / SIGSTOP of the primary) and zombie fencing
#   trace     ftrace + bpftrace latency breakdown, and what tracing costs
. /lib.sh
SUITE=${1:-smoke}
REPS=${REPS:-3}
RT=${RT:-6}
SZ=128

FIOBASE="--direct=1 --ioengine=io_uring --bs=4k --size=${SZ}M --lat_percentiles=1 --group_reporting"

suite_smoke() {
	for be in null ram file; do
		ublk_up /tmp/u.log --backend $be --file /tmp/ublk.img --size $SZ -q 2 || continue
		if [ $be = null ]; then
			fio --name=io --filename=/dev/ublkb0 $FIOBASE --rw=randrw --iodepth=32 --runtime=2 --time_based >/dev/null 2>&1
			rc=$?
		else
			fio --name=verify --filename=/dev/ublkb0 $FIOBASE --rw=randwrite --iodepth=32 --size=64M \
				--verify=crc32c --do_verify=1 --verify_fatal=1 >/tmp/v.out 2>&1
			rc=$?
		fi
		[ $rc -eq 0 ] || tail -20 /tmp/v.out
		ublk_down /tmp/u.log
		emit "{\"test\":\"smoke\",\"backend\":\"$be\",\"fio_rc\":$rc,\"exit\":\"$UEXIT\"}"
		[ -b /dev/ublkb0 ] && emit '{"test":"smoke","error":"ublkb0 still present after stop"}'
	done
	# repl over two local nodes
	nano-ublk-node --port 7001 --file /tmp/b.img --size 64 >/tmp/nb.log 2>&1 & NB=$!
	nano-ublk-node --port 7000 --file /tmp/p.img --size 64 --backup 127.0.0.1:7001 >/tmp/np.log 2>&1 & NP=$!
	wait_for /tmp/nb.log ready; wait_for /tmp/np.log ready
	ublk_up /tmp/u.log --backend repl --nodes 127.0.0.1:7000,127.0.0.1:7001 --size 64 -q 2 || { emit "{\"test\":\"smoke\",\"backend\":\"repl\",\"error\":\"setup\"}"; kill $NP $NB; return; }
	fio --name=verify --filename=/dev/ublkb0 $FIOBASE --rw=randwrite --iodepth=8 --size=32M \
		--verify=crc32c --do_verify=1 --verify_fatal=1 >/tmp/v.out 2>&1
	rc=$?
	[ $rc -eq 0 ] || tail -20 /tmp/v.out
	ublk_down /tmp/u.log
	# the backup must hold the same bytes as the primary
	same=$(cmp /tmp/p.img /tmp/b.img >/dev/null 2>&1 && echo true || echo false)
	kill $NP $NB; wait $NP $NB 2>/dev/null
	emit "{\"test\":\"smoke\",\"backend\":\"repl\",\"fio_rc\":$rc,\"replicas_identical\":$same}"
	rm -f /tmp/*.img
}

# ---------------------------------------------------------------- perf
dev_up() {   # NAME -> sets DEV
	case $1 in
	null_blk) DEV=/dev/nullb0 ;;
	brd) DEV=/dev/ram0 ;;
	nano_blk) insmod /lib/nano_blk.ko size_mb=$SZ nr_queues=1 && DEV=/dev/nblk0 ;;
	loop) dd if=/dev/zero of=/tmp/loop.img bs=1M count=$SZ 2>/dev/null; DEV=$(losetup -f); losetup "$DEV" /tmp/loop.img ;;
	ublk-null) ublk_up /tmp/u.log --backend null --size $SZ -q 1 -d 128 $UARGS; DEV=/dev/ublkb0 ;;
	ublk-ram) ublk_up /tmp/u.log --backend ram --size $SZ -q 1 -d 128 $UARGS; DEV=/dev/ublkb0 ;;
	ublk-file) ublk_up /tmp/u.log --backend file --file /tmp/ublk.img --size $SZ -q 1 -d 128 $UARGS; DEV=/dev/ublkb0 ;;
	esac
}
dev_down() {
	case $1 in
	nano_blk) rmmod nano_blk ;;
	loop) losetup -d "$DEV"; rm -f /tmp/loop.img ;;
	ublk-*) ublk_down /tmp/u.log; rm -f /tmp/ublk.img ;;
	esac
}

suite_perf() {
	for rep in $(seq 1 $REPS); do
		for d in null_blk ublk-null brd nano_blk ublk-ram loop ublk-file; do
			dev_up $d || { emit "{\"test\":\"perf\",\"dev\":\"$d\",\"error\":\"setup\"}"; continue; }
			[ $d = null_blk ] || [ $d = ublk-null ] || fill $DEV ${SZ}M
			for qd in 1 32 128; do
				fio_json "perf dev=$d qd=$qd rep=$rep" --name=rr --filename=$DEV $FIOBASE --rw=randread \
					--iodepth=$qd --time_based --runtime=$RT --ramp_time=1
			done
			dev_down $d
		done
	done
}

# --------------------------------------------------------------- batch
suite_batch() {
	for rep in $(seq 1 $REPS); do
		for be in null ram; do
			for mode in batch nobatch poll; do
				case $mode in batch) UARGS="" ;; nobatch) UARGS=--no-batch ;; poll) UARGS="--poll-us ${POLL_US:-50}" ;; esac
				dev_up ublk-$be
				[ $be = ram ] && fill $DEV ${SZ}M
				for qd in 1 32 128; do
					# perf stat counts the server process (all its threads) over the
					# middle of the fio run.
					fio --name=rr --filename=$DEV $FIOBASE --rw=randread --iodepth=$qd --time_based \
						--runtime=$RT --output-format=json >/tmp/fio.json 2>&1 &
					FP=$!
					sleep 1
					perf stat -x, -e task-clock,context-switches,syscalls:sys_enter_io_uring_enter \
						-p $UPID -o /tmp/ps.txt -- sleep $((RT - 2)) >/dev/null 2>&1
					wait $FP
					echo "NUBFIO batch be=$be mode=$mode qd=$qd rep=$rep rc=0 $(tr -d ' \n\t' </tmp/fio.json)"
					echo "NUBPERF be=$be mode=$mode qd=$qd rep=$rep secs=$((RT - 2)) $(grep -v '^#' /tmp/ps.txt | grep . | tr '\n' '|')"
				done
				ublk_down /tmp/u.log
				emit "{\"test\":\"batch-exit\",\"be\":\"$be\",\"mode\":\"$mode\",\"rep\":$rep,\"exit\":\"$UEXIT\"}"
				rm -f /tmp/ublk.img
			done
		done
	done
}

# ------------------------------------------------------------ recovery
# 16 threads x 2048 blocks (128 MiB), each block written exactly once
# (--rounds 1); the server is killed early in the pass.  Blocks acked before
# the kill must still be there after recovery: a backend that lost them
# (ram dies with the process) shows up in the check.
recovery_trial() {   # VARIANT BACKEND RECOVERY TRIAL
	ublk_del; rm -f /tmp/rec.img
	ublk_up /tmp/u.log --backend $2 --file /tmp/rec.img --size $SZ -q 2 -d 64 --recovery $3 || return
	zwriter write /dev/ublkb0 --rounds 1 --secs 30 --threads 16 --blocks 2048 --state /tmp/zstate >/tmp/zw.out 2>&1 &
	ZP=$!
	sleep ${KILL_AT:-0.15}
	t0=$(now_ns)
	kill -9 $UPID
	wait $UPID 2>/dev/null
	rec=fail
	rm -f /tmp/r.log
	if [ $3 != none ]; then
		nano-ublk recover --dev-id 0 --backend $2 --file /tmp/rec.img --size $SZ >/tmp/r.log 2>&1 &
		UPID=$!
		wait_for /tmp/r.log "NUB ready" 400 && rec=ok
	fi
	t1=$(now_ns)
	wait $ZP
	zw=$(grep '^ZW {' /tmp/zw.out | cut -c4-)
	stall=$(grep -c '^ZW stall' /tmp/zw.out)
	ebusy=$(sed -n 's/.*recovery started after \([0-9.]*\) ms.*/\1/p' /tmp/r.log 2>/dev/null)
	if [ $rec = ok ]; then
		zc=$(zwriter check /dev/ublkb0 --state /tmp/zstate | grep '^ZC {' | cut -c4-)
		ublk_down /tmp/r.log
	else
		zc='{"error":"device gone"}'
	fi
	ublk_del
	emit "{\"test\":\"recovery\",\"variant\":\"$1\",\"trial\":$4,\"recovered\":\"$rec\",\"kill_to_ready_ms\":$(( (t1 - t0) / 1000000 )),\"ebusy_ms\":${ebusy:-null},\"stalls_over_5ms\":$stall,\"writer\":${zw:-null},\"check\":${zc:-null}}"
}

suite_recovery() {
	N=${N:-5}
	for t in $(seq 1 $N); do
		recovery_trial file-reissue file reissue $t
		recovery_trial file-fail file fail $t
		recovery_trial ram-reissue ram reissue $t
	done
	recovery_trial file-none file none 1
	rm -f /tmp/rec.img
}

# ---------------------------------------------------------------- repl
nodes_up() {   # [--no-fence]
	rm -f /tmp/p.img /tmp/b.img
	nano-ublk-node --port 7001 --file /tmp/b.img --size 64 $1 >/tmp/nb.log 2>&1 & NB=$!
	nano-ublk-node --port 7000 --file /tmp/p.img --size 64 --backup 127.0.0.1:7001 $1 >/tmp/np.log 2>&1 & NP=$!
	wait_for /tmp/nb.log ready; wait_for /tmp/np.log ready
}
node_stats() { grep '^NODE {' "$1" | cut -c6-; }

repl_trial() {   # KIND(kill|stop) FENCE(fence|nofence) TRIAL TIMEOUT_MS
	nf=""; [ $2 = nofence ] && nf=--no-fence
	nodes_up $nf
	ublk_up /tmp/u.log --backend repl --nodes 127.0.0.1:7000,127.0.0.1:7001 --size 64 -q 2 -d 32 \
		--timeout-ms $4 || return
	zwriter write /dev/ublkb0 --secs 2 --threads 8 --blocks 64 --state /tmp/zstate >/tmp/zw.out 2>&1 &
	ZP=$!
	sleep 0.7
	if [ $1 = kill ]; then kill -9 $NP; else kill -STOP $NP; fi
	wait $ZP
	# The paused primary wakes up after the writer is done: anything it still
	# had queued now reaches the backup with the old epoch.
	if [ $1 = stop ]; then kill -CONT $NP; sleep 0.5; fi
	zc=$(zwriter check /dev/ublkb0 --state /tmp/zstate | grep '^ZC {' | cut -c4-)
	fo=$(grep 'NUB failover' /tmp/u.log | head -1 | sed 's/^NUB failover //')
	zw=$(grep '^ZW {' /tmp/zw.out | cut -c4-)
	ublk_down /tmp/u.log
	kill -TERM $NB $NP 2>/dev/null; wait $NB $NP 2>/dev/null
	emit "{\"test\":\"repl\",\"kind\":\"$1\",\"fence\":\"$2\",\"timeout_ms\":$4,\"trial\":$3,\"failover\":\"$fo\",\"writer\":${zw:-null},\"check\":${zc:-null},\"backup\":$(node_stats /tmp/nb.log | head -1),\"primary\":$(node_stats /tmp/np.log | head -1 | grep . || echo null)}"
}

suite_repl() {
	N=${N:-10}
	for t in $(seq 1 $N); do
		repl_trial kill fence $t 200
		repl_trial stop fence $t 200
		repl_trial stop nofence $t 200
		repl_trial stop fence $t 50
	done
}

# --------------------------------------------------------------- trace
TSC_MHZ=$(dmesg | sed -n 's/.*tsc: Refined TSC clocksource calibration: \([0-9.]*\) MHz.*/\1/p' | tail -1)
[ -n "$TSC_MHZ" ] || TSC_MHZ=$(dmesg | sed -n 's/.*tsc: Detected \([0-9.]*\) MHz.*/\1/p' | head -1)
TR=/sys/kernel/tracing

# Join block_rq_issue -> "nub fetch" marker -> "nub commit" marker ->
# block_rq_complete by sector, on one ftrace buffer with the TSC clock.
ftrace_breakdown() {   # LABEL
	maj=$(cut -d: -f1 /sys/block/ublkb0/dev)
	awk -v maj="$maj," -v mhz="$TSC_MHZ" -v label="$1" '
	function q(arr, n, p,   k) { k = int(n * p); if (k >= n) k = n - 1; return arr[k] }
	{
		for (i = 1; i <= NF; i++) if ($i ~ /^(block_rq_issue|block_rq_complete|tracing_mark_write):$/) break
		if (i > NF) next
		ts = $(i - 1); sub(":", "", ts); ev = $i
		if (ev == "block_rq_issue:") { if (index($(i + 1), maj) != 1) next; iss[$(i + 5)] = ts }
		else if (ev == "block_rq_complete:") {
			if (index($(i + 1), maj) != 1) next; s = $(i + 4)
			if ((s in iss) && (s in fet) && (s in com)) {
				a[n] = fet[s] - iss[s]; b[n] = com[s] - fet[s]; c[n] = ts - com[s]; tot[n] = ts - iss[s]; n++
			}
			delete iss[s]; delete fet[s]; delete com[s]
		} else {
			s = $(i + 5); sub("s=", "", s)
			if ($(i + 2) == "fetch") fet[s] = ts; else if ($(i + 2) == "commit") com[s] = ts
		}
	}
	END {
		if (n == 0) { print "NUB {\"test\":\"ftrace\",\"label\":\"" label "\",\"error\":\"no joined requests\"}"; exit }
		# percentiles via a simple sort of each column (n is ~20k: fine)
		for (col = 0; col < 4; col++) {
			delete v
			for (k = 0; k < n; k++) v[k] = (col == 0 ? a[k] : col == 1 ? b[k] : col == 2 ? c[k] : tot[k])
			m = n
			for (gap = int(m / 2); gap > 0; gap = int(gap / 2))
				for (x = gap; x < m; x++) { t = v[x]; for (y = x; y >= gap && v[y - gap] > t; y -= gap) v[y] = v[y - gap]; v[y] = t }
			p50[col] = q(v, m, 0.5) * 1000 / mhz; p99[col] = q(v, m, 0.99) * 1000 / mhz
		}
		printf "NUB {\"test\":\"ftrace\",\"label\":\"%s\",\"requests\":%d,\"tsc_mhz\":%s,", label, n, mhz
		printf "\"issue_to_fetch_ns\":[%.0f,%.0f],\"fetch_to_commit_ns\":[%.0f,%.0f],", p50[0], p99[0], p50[1], p99[1]
		printf "\"commit_to_complete_ns\":[%.0f,%.0f],\"total_ns\":[%.0f,%.0f]}\n", p50[2], p99[2], p50[3], p99[3]
	}' $TR/trace
}

ftrace_run() {   # LABEL BACKEND QD
	ublk_up /tmp/u.log --backend $2 --file /tmp/ublk.img --size $SZ -q 1 --trace
	fill /dev/ublkb0 ${SZ}M
	echo 0 > $TR/tracing_on; echo > $TR/trace
	echo x86-tsc > $TR/trace_clock
	echo 32768 > $TR/buffer_size_kb
	echo 1 > $TR/events/block/block_rq_issue/enable
	echo 1 > $TR/events/block/block_rq_complete/enable
	echo 1 > $TR/tracing_on
	fio --name=t --filename=/dev/ublkb0 $FIOBASE --rw=randread --iodepth=$3 --number_ios=20000 >/dev/null 2>&1
	echo 0 > $TR/tracing_on
	echo 0 > $TR/events/block/enable
	ftrace_breakdown "$1"
	echo > $TR/trace
	ublk_down /tmp/u.log; rm -f /tmp/ublk.img
}

suite_trace() {
	emit "{\"test\":\"trace-env\",\"tsc_mhz\":\"$TSC_MHZ\"}"
	export BPFTRACE_KERNEL_SOURCE=/kheaders BPFTRACE_KERNEL_BUILD=/kheaders
	ftrace_run ram-qd1 ram 1
	ftrace_run file-qd1 file 1
	ftrace_run ram-qd32 ram 32

	# bpftrace: the same phases from uprobes on the server's probe functions
	for be in ram file; do
		ublk_up /tmp/u.log --backend $be --file /tmp/ublk.img --size $SZ -q 1
		fill /dev/ublkb0 ${SZ}M
		bpftrace /phases.bt "$(devt ublkb0)" >/tmp/bt.out 2>&1 &
		BP=$!
		wait_for /tmp/bt.out Attaching 400; sleep 1
		fio --name=t --filename=/dev/ublkb0 $FIOBASE --rw=randread --iodepth=1 --number_ios=20000 >/dev/null 2>&1
		kill -INT $BP; wait $BP
		echo "NUBBT-BEGIN $be"; cat /tmp/bt.out; echo "NUBBT-END"
		ublk_down /tmp/u.log; rm -f /tmp/ublk.img
	done

	# What tracing costs: QD1 latency with nothing / ftrace+markers / bpftrace uprobes.
	for rep in $(seq 1 $REPS); do
		for mode in none ftrace bpftrace; do
			a=""; [ $mode = ftrace ] && a=--trace
			ublk_up /tmp/u.log --backend ram --size $SZ -q 1 $a
			fill /dev/ublkb0 ${SZ}M
			if [ $mode = ftrace ]; then
				echo 1 > $TR/events/block/block_rq_issue/enable; echo 1 > $TR/events/block/block_rq_complete/enable
				echo 1 > $TR/tracing_on
			elif [ $mode = bpftrace ]; then
				bpftrace /phases.bt "$(devt ublkb0)" >/tmp/bt.out 2>&1 & BP=$!
				wait_for /tmp/bt.out Attaching 400; sleep 1
			fi
			fio_json "overhead mode=$mode rep=$rep" --name=t --filename=/dev/ublkb0 $FIOBASE --rw=randread \
				--iodepth=1 --time_based --runtime=$RT --ramp_time=1
			if [ $mode = ftrace ]; then echo 0 > $TR/tracing_on; echo 0 > $TR/events/block/enable; echo > $TR/trace; fi
			if [ $mode = bpftrace ]; then kill -INT $BP; wait $BP; fi
			ublk_down /tmp/u.log
		done
	done
}

suite_debug() {
	ublk_up /tmp/u.log --backend null --size 64 -q 1 -d 4 || return
	cat /tmp/u.log
	kill -TERM $UPID
	sleep 1
	echo "--- after TERM"; cat /tmp/u.log
	for t in /proc/$UPID/task/*; do echo "$t $(cat $t/comm) wchan=$(cat $t/wchan) state=$(grep State $t/status)"; cat $t/stack 2>/dev/null; done
}

suite_recdbg() {
	TR=/sys/kernel/tracing
	for mode in fail reissue; do
		ublk_del; rm -f /tmp/rec.img
		ublk_up /tmp/u.log --backend file --file /tmp/rec.img --size $SZ -q 2 -d 64 --recovery $mode || return
		zwriter write /dev/ublkb0 --rounds 1 --secs 30 --threads 16 --blocks 2048 --state /tmp/zstate >/tmp/zw.out 2>&1 &
		ZP=$!
		sleep 0.15
		echo > $TR/trace
		echo ${GRAPH_FN:-ublk_ch_release_work_fn} > $TR/set_graph_function
		echo ${GRAPH_DEPTH:-2} > $TR/max_graph_depth
		echo function_graph > $TR/current_tracer
		echo 1 > $TR/tracing_on
		echo "KILL" > $TR/trace_marker
		kill -9 $UPID; wait $UPID 2>/dev/null
		nano-ublk recover --dev-id 0 --backend file --file /tmp/rec.img --size $SZ >/tmp/r.log 2>&1 & UPID=$!
		wait_for /tmp/r.log "NUB ready" 400
		echo "READY" > $TR/trace_marker
		echo 0 > $TR/tracing_on
		echo "=== mode=$mode"; cat /tmp/r.log | grep recovery
		grep -v '^#' $TR/trace | grep -E '[#*@$] +[0-9.]+ us|KILL|READY' | head -${GRAPH_LINES:-40}
		echo nop > $TR/current_tracer; echo > $TR/set_graph_function
		wait $ZP
		ublk_down /tmp/r.log
	done
}

emit "{\"test\":\"env\",\"suite\":\"$SUITE\",\"kernel\":\"$(uname -r)\",\"cpus\":$(nproc),\"mem_kb\":$(awk '/MemTotal/ {print $2}' /proc/meminfo)}"
suite_$SUITE
