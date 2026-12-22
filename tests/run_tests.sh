#!/usr/bin/env bash
set -u

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
DRIVER_DIR="$REPO_DIR/driver"
BIN="$SCRIPT_DIR/test_sbpipe"
LOG_DIR="$REPO_DIR/logs"

STRESS_SEC=60
CAPACITY=4096
BUGGY=0
LOG_FILE=""

while [[ $# -gt 0 ]]; do
	case "$1" in
		--stress-sec) STRESS_SEC="$2"; shift 2 ;;
		--capacity)   CAPACITY="$2"; shift 2 ;;
		--buggy)      BUGGY=1; shift ;;
		--log)        LOG_FILE="$2"; shift 2 ;;
		*) echo "Usage: $0 [--stress-sec N] [--capacity N] [--buggy] [--log FILE]"; exit 2 ;;
	esac
done

if [[ $EUID -ne 0 ]]; then
	echo "ERROR: Please run as root (sudo $0 ...)" >&2
	exit 2
fi

mkdir -p "$LOG_DIR"
if [[ -z "$LOG_FILE" ]]; then
	if [[ $BUGGY -eq 1 ]]; then
		LOG_FILE="$LOG_DIR/run_buggy_latest.log"
	else
		LOG_FILE="$LOG_DIR/run_latest.log"
	fi
fi

if [[ $BUGGY -eq 1 ]]; then
	MOD_NAME="sbpipe_buggy"
	KO_PATH="$DRIVER_DIR/sbpipe_buggy.ko"
else
	MOD_NAME="sbpipe"
	KO_PATH="$DRIVER_DIR/sbpipe.ko"
fi

# Capture stdout/stderr both to terminal and raw log file
exec > >(tee "$LOG_FILE") 2>&1

echo "============================================================"
echo "sbpipe test runner"
echo "Date       : $(date -Is)"
echo "Kernel     : $(uname -r)"
echo "Arch / CPU : $(uname -m) / $(nproc) CPUs"
echo "Module     : $MOD_NAME ($KO_PATH)"
echo "Capacity   : $CAPACITY"
echo "Stress sec : $STRESS_SEC"
echo "Log file   : $LOG_FILE"
echo "============================================================"

if [[ ! -f "$KO_PATH" ]]; then
	echo "[FAIL] Module not found: $KO_PATH (run 'make -C driver' first)"
	exit 1
fi
if [[ ! -x "$BIN" ]]; then
	echo "[FAIL] Test binary not found: $BIN (compile test_sbpipe.c first)"
	exit 1
fi

# Unload any leftover sbpipe/sbpipe_buggy module
rmmod sbpipe 2>/dev/null || true
rmmod sbpipe_buggy 2>/dev/null || true

DMESG_START=$(dmesg | wc -l)
OVERALL_RC=0

echo "--- Loading $MOD_NAME (capacity=$CAPACITY) ---"
if ! insmod "$KO_PATH" capacity="$CAPACITY"; then
	echo "[FAIL] insmod $KO_PATH failed"
	exit 1
fi
sleep 0.2

if [[ $BUGGY -eq 1 ]]; then
	ATOMIC_TIMEOUT=30
	STRESS_TIMEOUT=$((STRESS_SEC + 30))
	echo "--- Fault-injection run (TC-17): expecting test failure on NO-LOCK build ---"
	timeout "$ATOMIC_TIMEOUT" "$BIN" --capacity "$CAPACITY" --stress-sec "$STRESS_SEC" --mode atomic64
	RC_A=$?
	if [[ $RC_A -eq 124 ]]; then
		echo "[INFO] TC-17: atomic64 timed out after ${ATOMIC_TIMEOUT}s (hang/lost-wakeup detected)"
	fi
	timeout "$STRESS_TIMEOUT" "$BIN" --capacity "$CAPACITY" --stress-sec "$STRESS_SEC" --mode stress
	RC_S=$?
	if [[ $RC_S -eq 124 ]]; then
		echo "[INFO] TC-17: stress timed out after ${STRESS_TIMEOUT}s (hang/lost-wakeup detected)"
	fi
	echo "--- Fault-injection results: atomic64_rc=$RC_A stress_rc=$RC_S ---"
	if [[ $RC_A -ne 0 || $RC_S -ne 0 ]]; then
		echo "[PASS] TC-17 (fault_injection): test suite successfully detected concurrency bug!"
		OVERALL_RC=0
	else
		echo "[FAIL] TC-17 (fault_injection): test suite did NOT detect bug in $MOD_NAME"
		OVERALL_RC=1
	fi
else
	echo "--- Running functional + concurrency + stress tests (TC-01..TC-15) ---"
	if ! "$BIN" --capacity "$CAPACITY" --stress-sec "$STRESS_SEC" --mode all; then
		echo "[FAIL] C test suite reported failure"
		OVERALL_RC=1
	fi

	echo "--- Running TC-14 (rmmod busy refusal and clean unload) ---"
	exec 9<>/dev/sbpipe0
	if rmmod "$MOD_NAME" 2>/dev/null; then
		echo "[FAIL] TC-14 (rmmod): rmmod succeeded while /dev/sbpipe0 was open!"
		OVERALL_RC=1
		exec 9>&-
	else
		echo "[INFO] TC-14: rmmod refused while /dev/sbpipe0 open (expected)"
		exec 9>&-
		if ! rmmod "$MOD_NAME"; then
			echo "[FAIL] TC-14 (rmmod): rmmod failed after closing all handles"
			OVERALL_RC=1
		elif [[ -e /dev/sbpipe0 || -e /dev/sbpipe1 ]]; then
			echo "[FAIL] TC-14 (rmmod): device nodes left behind after rmmod"
			OVERALL_RC=1
		else
			echo "[PASS] TC-14 (rmmod): refused when busy, unloaded cleanly with no leftover nodes"
		fi
	fi

	echo "--- Running TC-16a (tight capacity=64 wrap-around & contention check) ---"
	if insmod "$KO_PATH" capacity=64; then
		sleep 0.2
		if ! "$BIN" --capacity 64 --stress-sec 5 --mode all; then
			echo "[FAIL] TC-16a (capacity=64): failed"
			OVERALL_RC=1
		else
			echo "[PASS] TC-16a (capacity=64): passed"
		fi
		rmmod "$MOD_NAME" || { echo "[FAIL] TC-16a: rmmod failed"; OVERALL_RC=1; }
	else
		echo "[FAIL] TC-16a: insmod capacity=64 failed"
		OVERALL_RC=1
	fi
fi

# Clean up module if still loaded (e.g. buggy path or error path)
if lsmod | grep -q "^${MOD_NAME}\b"; then
	rmmod "$MOD_NAME" || OVERALL_RC=1
fi

echo "--- Checking dmesg for oops / BUG / WARNING (TC-16) ---"
DMESG_NEW="$(dmesg | tail -n +$((DMESG_START + 1)))"
echo "=== RAW DMESG (new lines) ==="
echo "$DMESG_NEW"
echo "=== END RAW DMESG ==="

if echo "$DMESG_NEW" | grep -Eqi "BUG:|WARNING:|Oops:|Call Trace:|scheduling while atomic|sleeping function called from invalid context|segfault|kernel BUG|Unable to handle kernel"; then
	echo "[FAIL] TC-16 (dmesg): kernel error/warning detected in dmesg!"
	OVERALL_RC=1
else
	echo "[PASS] TC-16 (dmesg): no oops, BUG, or WARNING detected"
fi

echo "============================================================"
echo "OVERALL EXIT CODE: $OVERALL_RC"
echo "============================================================"
exit "$OVERALL_RC"
