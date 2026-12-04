# Helpers for guest/tests.sh (busybox sh).

emit() { echo "NUB $*"; }

now_ms() { awk '{printf "%d", $1 * 1000}' /proc/uptime; }

# More precise than /proc/uptime: CLOCK_MONOTONIC via busybox date is seconds
# only, so read the kernel's ns clock from /proc/timer_list's "now at" line.
now_ns() { awk '/^now at/ {print $3; exit}' /proc/timer_list; }

wait_for() {   # FILE PATTERN [tries*50ms]
	i=0
	while [ $i -lt "${3:-200}" ]; do
		grep -q "$2" "$1" 2>/dev/null && return 0
		sleep 0.05; i=$((i + 1))
	done
	return 1
}

# ublk_up LOG ARGS...: start "nano-ublk add --dev-id 0 ARGS" in the background.
ublk_up() {
	_log=$1; shift
	nano-ublk add --dev-id 0 "$@" >"$_log" 2>&1 &
	UPID=$!
	if ! wait_for "$_log" "NUB ready"; then
		echo "ublk_up failed:"; cat "$_log"; kill -9 "$UPID" 2>/dev/null; ublk_del; return 1
	fi
	i=0; while [ ! -b /dev/ublkb0 ] && [ $i -lt 100 ]; do sleep 0.02; i=$((i + 1)); done
}

# ublk_down LOG: SIGTERM -> STOP_DEV, threads exit, DEL_DEV.  Sets UEXIT to
# the server's exit line.  Never call it inside $(...): wait needs the parent.
ublk_down() {
	kill -TERM "$UPID" 2>/dev/null
	wait "$UPID" 2>/dev/null
	UEXIT=$(grep 'NUB exit' "$1")
}

# Remove whatever is left of device 0 (after a kill -9).
ublk_del() { nano-ublk del --dev-id 0 >/dev/null 2>&1; true; }

# fio_json TAG fio-args...: one line "NUBFIO TAG {compact json}".
fio_json() {
	_tag=$1; shift
	fio --output-format=json "$@" >/tmp/fio.json 2>/tmp/fio.err
	_rc=$?
	echo "NUBFIO $_tag rc=$_rc $(tr -d ' \n\t' </tmp/fio.json)"
	[ $_rc -eq 0 ] || { echo "fio rc=$_rc:"; tail -5 /tmp/fio.err; }
	return $_rc
}

# Fill a device so reads hit real data, not unallocated pages.
fill() { fio --name=fill --filename="$1" --rw=write --bs=128k --iodepth=16 --ioengine=io_uring \
	--direct=1 --size="${2:-128M}" >/dev/null 2>&1; }

# dev_t as the block tracepoints print it: MAJOR << 20 | MINOR
devt() { awk -F: '{print $1 * 1048576 + $2}' "/sys/block/$1/dev"; }
