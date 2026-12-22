# sbpipe — Pipe-like Character Device Driver (ELT3297 Final)

Character device kernel module developed from `simplebuf.c` providing two independent pipe-like devices (`/dev/sbpipe0`, `/dev/sbpipe1`) with per-device ring buffer, `struct mutex` synchronization, wait queues, `O_NONBLOCK`, `poll()`, and a full automated verification suite.

## Platform

- **Host / VM:** VMware Virtual Platform (Ubuntu, `x86_64`)
- **Kernel:** `7.0.0-48-generic` (`SMP PREEMPT_DYNAMIC`)
- **CPUs:** `2`
- **Kernel headers:** `/lib/modules/7.0.0-48-generic/build`

## Repository Layout

```text
.
├── driver/
│   ├── sbpipe.c          # Main mutex-based sbpipe kernel module
│   ├── sbpipe_buggy.c    # Fault-injection variant (omits mutex in read/write)
│   └── Makefile          # Kbuild Makefile for sbpipe.ko & sbpipe_buggy.ko
├── tests/
│   ├── test_sbpipe.c     # C test suite (TC-01..TC-13, TC-15 stress 4W+4R)
│   ├── Makefile          # Build script for test_sbpipe
│   └── run_tests.sh      # Single runner script (loads/unloads, tests, dmesg)
├── logs/                 # Raw unmodified test + dmesg logs
├── docs/
│   ├── report.html       # Printable report source (12pt, <= 10 pages + appendix)
│   └── build_pdf.sh      # Exports docs/report.html to docs/report.pdf via WebKit2GTK
├── simplebuf.c           # Original classroom baseline (unchanged)
└── final.pdf             # Assignment specification
```

## Prerequisites

Install build tools on Ubuntu (one time):

```bash
sudo apt update
sudo apt install -y build-essential linux-headers-$(uname -r)
```

## Build

```bash
# Build kernel modules (sbpipe.ko and sbpipe_buggy.ko)
make -C driver

# Build userspace test suite
make -C tests
```

## Run Tests

Run the full automated suite (TC-01..TC-16, including 60-second 4W+4R stress test, `rmmod` check, `capacity=64` wrap-around check, and `dmesg` check). Raw output is saved to `logs/run_latest.log`:

```bash
sudo ./tests/run_tests.sh
```

Run the fault-injection verification against `sbpipe_buggy.ko` (proves the test suite detects real concurrency failures). Raw output is saved to `logs/run_buggy_latest.log`:

```bash
sudo ./tests/run_tests.sh --buggy --stress-sec 10
```

Options for `tests/run_tests.sh`:
- `--stress-sec N` : duration of TC-15 multi-threaded stress test (default: `60`).
- `--capacity N`   : ring buffer capacity in bytes (default: `4096`, min: `64`).
- `--buggy`        : load `sbpipe_buggy.ko` and run fault-injection check (TC-17).
- `--log FILE`     : override output log path.

Exit code is `0` iff all checks pass and `dmesg` contains no oops/BUG/WARNING.

## Manual Module Usage

```bash
sudo insmod driver/sbpipe.ko capacity=4096 trace=0
ls -l /dev/sbpipe0 /dev/sbpipe1
sudo rmmod sbpipe
```

## Generate PDF Report

```bash
./docs/build_pdf.sh
```
