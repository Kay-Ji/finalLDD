// SPDX-License-Identifier: GPL-2.0
/*
 * Fault-injection variant of sbpipe: omits mutex locking in read()/write().
 * Used ONLY by the test suite to prove that concurrency bugs are detected.
 */
#define SBPIPE_BUGGY_NOLOCK
#include "sbpipe.c"
