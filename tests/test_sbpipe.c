#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define DEV0 "/dev/sbpipe0"
#define DEV1 "/dev/sbpipe1"
#define ATOMIC_MAX 64
#define PKT_MAGIC 0x53425031U /* "SBP1" */
#define STRESS_WRITERS 4
#define STRESS_READERS 4

static int g_capacity = 4096;
static int g_stress_sec = 60;
static volatile sig_atomic_t g_sig_count = 0;

/* ---------- Helpers ---------- */

static uint64_t now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000ULL);
}

static void sleep_ms(unsigned int ms)
{
	struct timespec ts;

	ts.tv_sec = ms / 1000U;
	ts.tv_nsec = (long)(ms % 1000U) * 1000000L;
	while (nanosleep(&ts, &ts) == -1 && errno == EINTR)
		;
}

static uint32_t crc32_calc(const void *data, size_t len)
{
	const uint8_t *p = (const uint8_t *)data;
	uint32_t crc = 0xFFFFFFFFU;

	for (size_t i = 0; i < len; i++) {
		crc ^= p[i];
		for (int b = 0; b < 8; b++)
			crc = (crc >> 1) ^ (0xEDB88320U & -(crc & 1U));
	}
	return ~crc;
}

static ssize_t write_all(int fd, const void *buf, size_t len)
{
	const uint8_t *p = (const uint8_t *)buf;
	size_t off = 0;

	while (off < len) {
		ssize_t r = write(fd, p + off, len - off);

		if (r < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (r == 0)
			return (ssize_t)off;
		off += (size_t)r;
	}
	return (ssize_t)off;
}

static ssize_t read_all(int fd, void *buf, size_t len)
{
	uint8_t *p = (uint8_t *)buf;
	size_t off = 0;

	while (off < len) {
		ssize_t r = read(fd, p + off, len - off);

		if (r < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (r == 0)
			break;
		off += (size_t)r;
	}
	return (ssize_t)off;
}

static void drain_device(const char *path)
{
	int fd = open(path, O_RDONLY | O_NONBLOCK);
	uint8_t tmp[1024];

	if (fd < 0)
		return;
	while (read(fd, tmp, sizeof(tmp)) > 0)
		;
	close(fd);
}

static void sig_handler(int sig)
{
	(void)sig;
	g_sig_count++;
}

static int fail_msg(const char *tc, const char *msg)
{
	fprintf(stderr, "[FAIL] %s: %s\n", tc, msg);
	return 1;
}

/* ---------- TC-01: Device nodes ---------- */

static int test_nodes(void)
{
	struct stat st0, st1;
	int fd0, fd1;

	if (stat(DEV0, &st0) != 0)
		return fail_msg("TC-01", "stat /dev/sbpipe0 failed");
	if (stat(DEV1, &st1) != 0)
		return fail_msg("TC-01", "stat /dev/sbpipe1 failed");
	if (!S_ISCHR(st0.st_mode) || !S_ISCHR(st1.st_mode))
		return fail_msg("TC-01", "device nodes are not character devices");
	if (major(st0.st_rdev) != major(st1.st_rdev))
		return fail_msg("TC-01", "major numbers differ");
	if (minor(st0.st_rdev) + 1 != minor(st1.st_rdev))
		return fail_msg("TC-01", "minor numbers are not consecutive");

	fd0 = open(DEV0, O_RDWR);
	fd1 = open(DEV1, O_RDWR);
	if (fd0 < 0 || fd1 < 0) {
		if (fd0 >= 0) close(fd0);
		if (fd1 >= 0) close(fd1);
		return fail_msg("TC-01", "open failed on sbpipe devices");
	}
	close(fd0);
	close(fd1);

	printf("[PASS] TC-01 (nodes): major=%u minors=%u,%u\n",
	       major(st0.st_rdev), minor(st0.st_rdev), minor(st1.st_rdev));
	return 0;
}

/* ---------- TC-02: Device isolation ---------- */

static int test_isolation(void)
{
	const char *m0 = "MSG_FOR_DEV0";
	const char *m1 = "MSG_FOR_DEV1";
	char buf[64];
	int fd0, fd1;
	struct pollfd pfd;
	ssize_t n;

	drain_device(DEV0);
	drain_device(DEV1);

	fd0 = open(DEV0, O_RDWR | O_NONBLOCK);
	fd1 = open(DEV1, O_RDWR | O_NONBLOCK);
	if (fd0 < 0 || fd1 < 0)
		return fail_msg("TC-02", "open failed");

	if (write_all(fd0, m0, strlen(m0)) != (ssize_t)strlen(m0)) {
		close(fd0); close(fd1);
		return fail_msg("TC-02", "write to dev0 failed");
	}

	/* dev1 must still report empty (not readable) */
	pfd.fd = fd1;
	pfd.events = POLLIN;
	pfd.revents = 0;
	if (poll(&pfd, 1, 150) != 0) {
		close(fd0); close(fd1);
		return fail_msg("TC-02", "dev1 became readable after writing dev0");
	}

	if (write_all(fd1, m1, strlen(m1)) != (ssize_t)strlen(m1)) {
		close(fd0); close(fd1);
		return fail_msg("TC-02", "write to dev1 failed");
	}

	memset(buf, 0, sizeof(buf));
	n = read_all(fd0, buf, strlen(m0));
	if (n != (ssize_t)strlen(m0) || memcmp(buf, m0, strlen(m0)) != 0) {
		close(fd0); close(fd1);
		return fail_msg("TC-02", "dev0 data mismatch");
	}

	memset(buf, 0, sizeof(buf));
	n = read_all(fd1, buf, strlen(m1));
	if (n != (ssize_t)strlen(m1) || memcmp(buf, m1, strlen(m1)) != 0) {
		close(fd0); close(fd1);
		return fail_msg("TC-02", "dev1 data mismatch");
	}

	close(fd0);
	close(fd1);
	printf("[PASS] TC-02 (isolation): dev0 and dev1 have independent state\n");
	return 0;
}

/* ---------- TC-03: Stream semantics (lseek -> ESPIPE) ---------- */

static int test_stream(void)
{
	const char *paths[2] = { DEV0, DEV1 };
	int whences[3] = { SEEK_SET, SEEK_CUR, SEEK_END };

	for (int d = 0; d < 2; d++) {
		int fd = open(paths[d], O_RDWR);

		if (fd < 0)
			return fail_msg("TC-03", "open failed");
		for (int w = 0; w < 3; w++) {
			errno = 0;
			if (lseek(fd, 0, whences[w]) != (off_t)-1 || errno != ESPIPE) {
				close(fd);
				return fail_msg("TC-03", "lseek did not return ESPIPE");
			}
		}
		close(fd);
	}
	printf("[PASS] TC-03 (stream): lseek returns ESPIPE for all whences\n");
	return 0;
}

/* ---------- TC-04: FIFO order & wrap-around ---------- */

static int test_fifo(void)
{
	size_t cap = (size_t)g_capacity;
	size_t s1 = (cap * 7) / 10;
	size_t r1 = cap / 2;
	size_t s2 = (cap * 6) / 10;
	size_t total = s1 + s2;
	uint8_t *tx = malloc(total);
	uint8_t *rx = malloc(total);
	int fd;
	ssize_t n;

	if (!tx || !rx) {
		free(tx); free(rx);
		return fail_msg("TC-04", "malloc failed");
	}
	for (size_t i = 0; i < total; i++)
		tx[i] = (uint8_t)((i * 37 + 13) & 0xFF);

	drain_device(DEV0);
	fd = open(DEV0, O_RDWR | O_NONBLOCK);
	if (fd < 0) {
		free(tx); free(rx);
		return fail_msg("TC-04", "open failed");
	}

	if (write_all(fd, tx, s1) != (ssize_t)s1) {
		close(fd); free(tx); free(rx);
		return fail_msg("TC-04", "initial write failed");
	}
	if (read_all(fd, rx, r1) != (ssize_t)r1) {
		close(fd); free(tx); free(rx);
		return fail_msg("TC-04", "first read failed");
	}
	/* Second write forces wrap-around across ring buffer end */
	if (write_all(fd, tx + s1, s2) != (ssize_t)s2) {
		close(fd); free(tx); free(rx);
		return fail_msg("TC-04", "wrap-around write failed");
	}
	if (read_all(fd, rx + r1, total - r1) != (ssize_t)(total - r1)) {
		close(fd); free(tx); free(rx);
		return fail_msg("TC-04", "second read failed");
	}
	if (memcmp(tx, rx, total) != 0) {
		close(fd); free(tx); free(rx);
		return fail_msg("TC-04", "FIFO byte mismatch after wrap-around");
	}

	errno = 0;
	n = read(fd, rx, 1);
	if (n != -1 || errno != EAGAIN) {
		close(fd); free(tx); free(rx);
		return fail_msg("TC-04", "buffer not empty after consuming all bytes");
	}

	close(fd);
	free(tx);
	free(rx);
	printf("[PASS] TC-04 (fifo): FIFO order and wrap-around verified (%zu bytes, cap=%zu)\n",
	       total, cap);
	return 0;
}

/* ---------- TC-05: Blocking read ---------- */

struct delayed_write_arg {
	int fd;
	unsigned int delay_ms;
	const char *msg;
	bool close_only;
};

static void *delayed_writer_thread(void *arg)
{
	struct delayed_write_arg *a = (struct delayed_write_arg *)arg;

	sleep_ms(a->delay_ms);
	if (!a->close_only)
		(void)write_all(a->fd, a->msg, strlen(a->msg));
	else
		close(a->fd);
	return NULL;
}

static int test_block_read(void)
{
	const char *msg = "WAKE_UP_READER";
	char buf[64];
	int rfd, wfd;
	pthread_t th;
	struct delayed_write_arg arg;
	uint64_t t0, dt;
	ssize_t n;

	drain_device(DEV0);
	rfd = open(DEV0, O_RDONLY);
	wfd = open(DEV0, O_WRONLY);
	if (rfd < 0 || wfd < 0)
		return fail_msg("TC-05", "open failed");

	arg.fd = wfd;
	arg.delay_ms = 200;
	arg.msg = msg;
	arg.close_only = false;

	pthread_create(&th, NULL, delayed_writer_thread, &arg);
	t0 = now_ms();
	memset(buf, 0, sizeof(buf));
	n = read(rfd, buf, sizeof(buf));
	dt = now_ms() - t0;
	pthread_join(th, NULL);

	close(rfd);
	close(wfd);

	if (n != (ssize_t)strlen(msg) || memcmp(buf, msg, strlen(msg)) != 0)
		return fail_msg("TC-05", "blocking read returned wrong data");
	if (dt < 150)
		return fail_msg("TC-05", "read did not block until writer wrote");

	printf("[PASS] TC-05 (block_read): blocked %llums and received exact data\n",
	       (unsigned long long)dt);
	return 0;
}

/* ---------- TC-06: EOF when no writers remain ---------- */

static int test_eof(void)
{
	const char *msg = "LAST_BYTES";
	char buf[64];
	int rfd, wfd;
	pthread_t th;
	struct delayed_write_arg arg;
	uint64_t t0, dt;
	ssize_t n;

	drain_device(DEV0);

	/* Subcase A: no writer open at all */
	rfd = open(DEV0, O_RDONLY);
	if (rfd < 0)
		return fail_msg("TC-06", "open failed (A)");
	n = read(rfd, buf, sizeof(buf));
	close(rfd);
	if (n != 0)
		return fail_msg("TC-06", "expected EOF=0 with no writer (A)");

	/* Subcase B: drain buffered bytes after writer closed, then EOF */
	rfd = open(DEV0, O_RDONLY);
	wfd = open(DEV0, O_WRONLY);
	if (rfd < 0 || wfd < 0)
		return fail_msg("TC-06", "open failed (B)");
	if (write_all(wfd, msg, strlen(msg)) != (ssize_t)strlen(msg))
		return fail_msg("TC-06", "write failed (B)");
	close(wfd);

	memset(buf, 0, sizeof(buf));
	n = read_all(rfd, buf, strlen(msg));
	if (n != (ssize_t)strlen(msg) || memcmp(buf, msg, strlen(msg)) != 0) {
		close(rfd);
		return fail_msg("TC-06", "failed to drain data before EOF (B)");
	}
	n = read(rfd, buf, sizeof(buf));
	close(rfd);
	if (n != 0)
		return fail_msg("TC-06", "expected EOF=0 after drain (B)");

	/* Subcase C: sleeping reader woken by last writer close */
	rfd = open(DEV0, O_RDONLY);
	wfd = open(DEV0, O_WRONLY);
	if (rfd < 0 || wfd < 0)
		return fail_msg("TC-06", "open failed (C)");

	arg.fd = wfd;
	arg.delay_ms = 200;
	arg.msg = NULL;
	arg.close_only = true;
	pthread_create(&th, NULL, delayed_writer_thread, &arg);

	t0 = now_ms();
	n = read(rfd, buf, sizeof(buf));
	dt = now_ms() - t0;
	pthread_join(th, NULL);
	close(rfd);

	if (n != 0 || dt < 150)
		return fail_msg("TC-06", "sleeping reader did not wake with EOF=0 (C)");

	printf("[PASS] TC-06 (eof): immediate EOF, drain-then-EOF, and wake-on-close (%llums)\n",
	       (unsigned long long)dt);
	return 0;
}

/* ---------- TC-07: Partial write when remaining space < count (>64B) ---------- */

static int test_partial_write(void)
{
	size_t cap = (size_t)g_capacity;
	size_t rem = 32;
	size_t pre = cap - rem;
	size_t big = 128; /* > 64 so partial write is required */
	uint8_t *buf = malloc(cap + big);
	uint8_t *rx = malloc(cap);
	int fd;
	ssize_t n;

	if (!buf || !rx) {
		free(buf); free(rx);
		return fail_msg("TC-07", "malloc failed");
	}
	for (size_t i = 0; i < cap + big; i++)
		buf[i] = (uint8_t)(i & 0xFF);

	drain_device(DEV0);
	fd = open(DEV0, O_RDWR);
	if (fd < 0) {
		free(buf); free(rx);
		return fail_msg("TC-07", "open failed");
	}

	if (write_all(fd, buf, pre) != (ssize_t)pre) {
		close(fd); free(buf); free(rx);
		return fail_msg("TC-07", "prefill write failed");
	}
	n = write(fd, buf + pre, big);
	if (n != (ssize_t)rem) {
		close(fd); free(buf); free(rx);
		fprintf(stderr, "       expected partial write=%zu, got %zd\n", rem, n);
		return fail_msg("TC-07", "partial write returned wrong byte count");
	}
	if (read_all(fd, rx, cap) != (ssize_t)cap || memcmp(rx, buf, cap) != 0) {
		close(fd); free(buf); free(rx);
		return fail_msg("TC-07", "data mismatch after partial write");
	}

	close(fd);
	free(buf);
	free(rx);
	printf("[PASS] TC-07 (partial_write): wrote %zu/%zu bytes and read back exact %zu bytes\n",
	       rem, big, cap);
	return 0;
}

/* ---------- TC-08: Blocking write when full ---------- */

struct delayed_read_arg {
	int fd;
	unsigned int delay_ms;
	size_t nbytes;
};

static void *delayed_reader_thread(void *arg)
{
	struct delayed_read_arg *a = (struct delayed_read_arg *)arg;
	uint8_t *tmp = malloc(a->nbytes);

	sleep_ms(a->delay_ms);
	if (tmp) {
		(void)read_all(a->fd, tmp, a->nbytes);
		free(tmp);
	}
	return NULL;
}

static int test_block_write(void)
{
	size_t cap = (size_t)g_capacity;
	uint8_t *fill = malloc(cap);
	uint8_t extra[64];
	uint8_t check[64];
	int fd;
	pthread_t th;
	struct delayed_read_arg arg;
	uint64_t t0, dt;
	ssize_t n;

	if (!fill)
		return fail_msg("TC-08", "malloc failed");
	memset(fill, 0xAA, cap);
	memset(extra, 0x55, sizeof(extra));

	drain_device(DEV0);
	fd = open(DEV0, O_RDWR);
	if (fd < 0) {
		free(fill);
		return fail_msg("TC-08", "open failed");
	}
	if (write_all(fd, fill, cap) != (ssize_t)cap) {
		close(fd); free(fill);
		return fail_msg("TC-08", "fill write failed");
	}

	arg.fd = fd;
	arg.delay_ms = 200;
	arg.nbytes = 64;
	pthread_create(&th, NULL, delayed_reader_thread, &arg);

	t0 = now_ms();
	n = write(fd, extra, sizeof(extra));
	dt = now_ms() - t0;
	pthread_join(th, NULL);

	if (n != (ssize_t)sizeof(extra) || dt < 150) {
		close(fd); free(fill);
		return fail_msg("TC-08", "write did not block properly when buffer full");
	}

	/* Drain remaining cap - 64 bytes of 0xAA, then verify trailing 64 bytes of 0x55 */
	if (read_all(fd, fill, cap - 64) != (ssize_t)(cap - 64) ||
	    read_all(fd, check, 64) != 64 ||
	    memcmp(check, extra, 64) != 0) {
		close(fd); free(fill);
		return fail_msg("TC-08", "data mismatch after blocking write");
	}

	close(fd);
	free(fill);
	printf("[PASS] TC-08 (block_write): blocked %llums on full buffer and completed\n",
	       (unsigned long long)dt);
	return 0;
}

/* ---------- TC-09: Atomic write (<= 64B, variable length, 4 writers, 1 reader) ---------- */

struct __attribute__((packed)) var_hdr {
	uint32_t magic;
	uint8_t writer_id;
	uint8_t total_len;
	uint16_t seq;
};

struct atomic_writer_arg {
	int id;
	int fd;
	int count;
	int *stop;
	uint64_t deadline_ms;
	bool failed;
};

/*
 * Write a complete <=64B packet in a single write() syscall using O_NONBLOCK.
 * Returns 1 on success, 0 if stopped, -2 if deadline expired, -1 on error.
 */
static int write_pkt_nonblock(int fd, const void *buf, size_t len,
			      const int *stop, uint64_t deadline_ms)
{
	unsigned int eagain_spins = 0;

	for (;;) {
		if (stop && __atomic_load_n(stop, __ATOMIC_ACQUIRE))
			return 0;
		if (now_ms() >= deadline_ms)
			return -2;

		ssize_t r = write(fd, buf, len);
		if (r == (ssize_t)len)
			return 1;
		if (r < 0 && errno == EINTR)
			continue;
		if (r < 0 && errno == EAGAIN) {
			struct pollfd pfd = { .fd = fd, .events = POLLOUT };
			int pr = poll(&pfd, 1, 100);

			if (pr < 0 && errno != EINTR)
				return -1;
			/* Avoid busy-spin when POLLOUT reports free>0 but free<len */
			if (++eagain_spins >= 8) {
				sleep_ms(1);
				eagain_spins = 0;
			}
			continue;
		}
		return -1;
	}
}

static void *atomic_writer_fn(void *arg)
{
	struct atomic_writer_arg *a = (struct atomic_writer_arg *)arg;
	int fd = a->fd;
	uint8_t pkt[ATOMIC_MAX];

	if (fd < 0) {
		a->failed = true;
		return NULL;
	}
	for (int s = 0; s < a->count; s++) {
		size_t total = 16 + ((size_t)(s + a->id * 7) % (ATOMIC_MAX - 16 + 1)); /* 16..64 */
		struct var_hdr hdr = {
			.magic = PKT_MAGIC,
			.writer_id = (uint8_t)a->id,
			.total_len = (uint8_t)total,
			.seq = (uint16_t)s,
		};
		size_t payload_len = total - sizeof(hdr) - sizeof(uint32_t);
		uint32_t crc;

		memcpy(pkt, &hdr, sizeof(hdr));
		for (size_t i = 0; i < payload_len; i++)
			pkt[sizeof(hdr) + i] = (uint8_t)((a->id * 31 + s * 13 + i) & 0xFF);
		crc = crc32_calc(pkt, total - sizeof(uint32_t));
		memcpy(pkt + total - sizeof(uint32_t), &crc, sizeof(crc));

		/* Single write() <= 64 bytes MUST be atomic */
		int wr = write_pkt_nonblock(fd, pkt, total, a->stop, a->deadline_ms);
		if (wr == 0)
			break;
		if (wr != 1) {
			a->failed = true;
			break;
		}
	}
	close(fd);
	return NULL;
}

static int test_atomic64(void)
{
	const int nwriters = 4;
	const int per_writer = 2000;
	pthread_t wt[4];
	struct atomic_writer_arg wa[4];
	uint8_t seen[4][2000];
	uint8_t buf[ATOMIC_MAX];
	int stop = 0;
	int rfd, received = 0, expected = nwriters * per_writer;
	int errors = 0;
	int read_sizes[4] = { 17, 33, 64, 45 };
	int rsi = 0;
	uint64_t deadline;

	/* Small staging buffer for odd-sized stream reassembly */
	uint8_t stream[ATOMIC_MAX * 8];
	size_t spos = 0;

	memset(seen, 0, sizeof(seen));
	drain_device(DEV0);
	rfd = open(DEV0, O_RDONLY | O_NONBLOCK);
	if (rfd < 0)
		return fail_msg("TC-09", "open reader failed");

	/* Open all writer fds before starting reader loop to avoid premature EOF */
	for (int i = 0; i < nwriters; i++) {
		wa[i].fd = open(DEV0, O_WRONLY | O_NONBLOCK);
		if (wa[i].fd < 0) {
			for (int j = 0; j < i; j++)
				close(wa[j].fd);
			close(rfd);
			return fail_msg("TC-09", "open writer failed");
		}
	}

	deadline = now_ms() + 15000;
	for (int i = 0; i < nwriters; i++) {
		wa[i].id = i;
		wa[i].count = per_writer;
		wa[i].stop = &stop;
		wa[i].deadline_ms = deadline;
		wa[i].failed = false;
		if (pthread_create(&wt[i], NULL, atomic_writer_fn, &wa[i]) != 0) {
			wa[i].failed = true;
			close(wa[i].fd);
			for (int j = i + 1; j < nwriters; j++) {
				wa[j].failed = true;
				close(wa[j].fd);
			}
			__atomic_store_n(&stop, 1, __ATOMIC_RELEASE);
			for (int j = 0; j < i; j++)
				pthread_join(wt[j], NULL);
			close(rfd);
			return fail_msg("TC-09", "pthread_create writer failed");
		}
	}

	while (now_ms() < deadline) {
		struct pollfd pfd = { .fd = rfd, .events = POLLIN };
		int pr = poll(&pfd, 1, 500);

		if (pr < 0) {
			if (errno == EINTR)
				continue;
			errors++;
			break;
		}
		if (pr == 0)
			continue;

		size_t want = (size_t)read_sizes[rsi++ & 3];
		if (want > sizeof(stream) - spos)
			want = sizeof(stream) - spos;
		ssize_t n = read(rfd, stream + spos, want);
		if (n < 0) {
			if (errno == EINTR || errno == EAGAIN)
				continue;
			errors++;
			break;
		}
		if (n == 0)
			break; /* EOF */
		spos += (size_t)n;

		size_t off = 0;
		while (spos - off >= sizeof(struct var_hdr)) {
			struct var_hdr hdr;
			memcpy(&hdr, stream + off, sizeof(hdr));
			if (hdr.magic != PKT_MAGIC ||
			    hdr.writer_id >= nwriters ||
			    hdr.total_len < 16 ||
			    hdr.total_len > ATOMIC_MAX ||
			    hdr.seq >= per_writer) {
				errors++;
				break;
			}
			if (spos - off < hdr.total_len)
				break;

			memcpy(buf, stream + off, hdr.total_len);
			uint32_t exp_crc, got_crc;
			memcpy(&got_crc, buf + hdr.total_len - 4, 4);
			exp_crc = crc32_calc(buf, hdr.total_len - 4);
			if (got_crc != exp_crc) {
				errors++;
				break;
			}
			if (seen[hdr.writer_id][hdr.seq]) {
				errors++;
				break;
			}
			seen[hdr.writer_id][hdr.seq] = 1;
			received++;
			off += hdr.total_len;
		}
		if (errors > 0)
			break;
		if (off > 0) {
			memmove(stream, stream + off, spos - off);
			spos -= off;
		}
	}

	__atomic_store_n(&stop, 1, __ATOMIC_RELEASE);
	for (int i = 0; i < nwriters; i++) {
		pthread_join(wt[i], NULL);
		if (wa[i].failed)
			errors++;
	}
	close(rfd);

	if (errors > 0 || received != expected || spos != 0) {
		fprintf(stderr, "       received=%d/%d errors=%d leftover=%zu\n",
			received, expected, errors, spos);
		return fail_msg("TC-09", "atomic <=64B packet integrity violated");
	}
	printf("[PASS] TC-09 (atomic64): %d/%d variable-size packets (16..64B) intact\n",
	       received, expected);
	return 0;
}

/* ---------- TC-10: O_NONBLOCK ---------- */

static int test_nonblock(void)
{
	size_t cap = (size_t)g_capacity;
	uint8_t *fill = malloc(cap);
	uint8_t tmp[16];
	int fd;
	ssize_t n;

	if (!fill)
		return fail_msg("TC-10", "malloc failed");
	memset(fill, 0x33, cap);

	drain_device(DEV0);
	fd = open(DEV0, O_RDWR | O_NONBLOCK);
	if (fd < 0) {
		free(fill);
		return fail_msg("TC-10", "open failed");
	}

	errno = 0;
	n = read(fd, tmp, sizeof(tmp));
	if (n != -1 || errno != EAGAIN) {
		close(fd); free(fill);
		return fail_msg("TC-10", "nonblock read on empty did not return EAGAIN");
	}

	if (write_all(fd, fill, cap) != (ssize_t)cap) {
		close(fd); free(fill);
		return fail_msg("TC-10", "fill write failed");
	}

	errno = 0;
	n = write(fd, tmp, sizeof(tmp));
	if (n != -1 || errno != EAGAIN) {
		close(fd); free(fill);
		return fail_msg("TC-10", "nonblock write on full did not return EAGAIN");
	}

	close(fd);
	free(fill);
	drain_device(DEV0);
	printf("[PASS] TC-10 (nonblock): EAGAIN on empty read and full write\n");
	return 0;
}

/* ---------- TC-11: Signal interruption (-ERESTARTSYS) ---------- */

struct signal_arg {
	pthread_t target;
	unsigned int delay_ms;
	int wfd;
	const char *wake_msg;
};

static void *signal_sender_thread(void *arg)
{
	struct signal_arg *a = (struct signal_arg *)arg;

	sleep_ms(a->delay_ms);
	pthread_kill(a->target, SIGUSR1);
	if (a->wake_msg && a->wfd >= 0) {
		sleep_ms(150);
		(void)write_all(a->wfd, a->wake_msg, strlen(a->wake_msg));
	}
	return NULL;
}

static int test_signal(void)
{
	struct sigaction sa, old_sa;
	pthread_t th;
	struct signal_arg sarg;
	char buf[32];
	uint8_t *fill;
	int fd;
	ssize_t n;

	/* Subcase A: read() without SA_RESTART -> EINTR */
	drain_device(DEV0);
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = sig_handler;
	sigemptyset(&sa.sa_mask);
	sa.sa_flags = 0;
	sigaction(SIGUSR1, &sa, &old_sa);
	g_sig_count = 0;

	fd = open(DEV0, O_RDWR);
	if (fd < 0)
		return fail_msg("TC-11", "open failed (A)");

	sarg.target = pthread_self();
	sarg.delay_ms = 150;
	sarg.wfd = -1;
	sarg.wake_msg = NULL;
	pthread_create(&th, NULL, signal_sender_thread, &sarg);
	errno = 0;
	n = read(fd, buf, sizeof(buf));
	pthread_join(th, NULL);
	if (n != -1 || errno != EINTR || g_sig_count < 1) {
		close(fd);
		sigaction(SIGUSR1, &old_sa, NULL);
		return fail_msg("TC-11", "blocking read did not return EINTR on signal (A)");
	}

	/* Subcase B: write() without SA_RESTART -> EINTR */
	fill = malloc((size_t)g_capacity);
	if (!fill) {
		close(fd);
		sigaction(SIGUSR1, &old_sa, NULL);
		return fail_msg("TC-11", "malloc failed");
	}
	memset(fill, 0x42, (size_t)g_capacity);
	if (write_all(fd, fill, (size_t)g_capacity) != g_capacity) {
		close(fd); free(fill);
		sigaction(SIGUSR1, &old_sa, NULL);
		return fail_msg("TC-11", "fill failed (B)");
	}
	g_sig_count = 0;
	pthread_create(&th, NULL, signal_sender_thread, &sarg);
	errno = 0;
	n = write(fd, buf, sizeof(buf));
	pthread_join(th, NULL);
	close(fd);
	free(fill);
	if (n != -1 || errno != EINTR || g_sig_count < 1) {
		sigaction(SIGUSR1, &old_sa, NULL);
		return fail_msg("TC-11", "blocking write did not return EINTR on signal (B)");
	}

	/* Subcase C: read() WITH SA_RESTART -> kernel restarts syscall from -ERESTARTSYS */
	drain_device(DEV0);
	sa.sa_flags = SA_RESTART;
	sigaction(SIGUSR1, &sa, NULL);
	g_sig_count = 0;

	fd = open(DEV0, O_RDWR);
	if (fd < 0) {
		sigaction(SIGUSR1, &old_sa, NULL);
		return fail_msg("TC-11", "open failed (C)");
	}
	sarg.target = pthread_self();
	sarg.delay_ms = 120;
	sarg.wfd = fd;
	sarg.wake_msg = "RESTART_OK";
	pthread_create(&th, NULL, signal_sender_thread, &sarg);
	memset(buf, 0, sizeof(buf));
	n = read(fd, buf, sizeof(buf));
	pthread_join(th, NULL);
	close(fd);
	sigaction(SIGUSR1, &old_sa, NULL);

	if (g_sig_count < 1 || n != 10 || memcmp(buf, "RESTART_OK", 10) != 0)
		return fail_msg("TC-11", "read with SA_RESTART did not restart properly (C)");

	printf("[PASS] TC-11 (signal): read/write EINTR (no SA_RESTART) and restart (SA_RESTART)\n");
	return 0;
}

/* ---------- TC-12: Invalid user pointer (-EFAULT, buffer unchanged) ---------- */

static int test_efault(void)
{
	const char *seed = "ABCDEFGH";
	char buf[32];
	long pagesz = sysconf(_SC_PAGESIZE);
	uint8_t *map;
	int fd;
	ssize_t n;

	drain_device(DEV0);
	fd = open(DEV0, O_RDWR | O_NONBLOCK);
	if (fd < 0)
		return fail_msg("TC-12", "open failed");

	/* Seed known data into buffer */
	if (write_all(fd, seed, strlen(seed)) != (ssize_t)strlen(seed)) {
		close(fd);
		return fail_msg("TC-12", "seed write failed");
	}

	/* NULL / unmapped pointers via direct syscall (avoids glibc fortify/access warnings) */
	errno = 0;
	if (syscall(SYS_write, fd, (const void *)NULL, (size_t)16) != -1 || errno != EFAULT) {
		close(fd);
		return fail_msg("TC-12", "write(NULL) did not return EFAULT");
	}
	errno = 0;
	if (syscall(SYS_read, fd, (void *)NULL, (size_t)8) != -1 || errno != EFAULT) {
		close(fd);
		return fail_msg("TC-12", "read(NULL) did not return EFAULT");
	}
	errno = 0;
	if (syscall(SYS_write, fd, (const void *)0x1, (size_t)16) != -1 || errno != EFAULT) {
		close(fd);
		return fail_msg("TC-12", "write(0x1) did not return EFAULT");
	}
	errno = 0;
	if (syscall(SYS_read, fd, (void *)0x1, (size_t)8) != -1 || errno != EFAULT) {
		close(fd);
		return fail_msg("TC-12", "read(0x1) did not return EFAULT");
	}

	/* Partially valid cross-page buffer (page 1 RW, page 2 PROT_NONE) */
	map = mmap(NULL, (size_t)pagesz * 2, PROT_READ | PROT_WRITE,
		   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (map == MAP_FAILED) {
		close(fd);
		return fail_msg("TC-12", "mmap failed");
	}
	memset(map, 'X', (size_t)pagesz);
	if (mprotect(map + pagesz, (size_t)pagesz, PROT_NONE) != 0) {
		munmap(map, (size_t)pagesz * 2);
		close(fd);
		return fail_msg("TC-12", "mprotect failed");
	}

	errno = 0;
	if (write(fd, map + pagesz - 16, 32) != -1 || errno != EFAULT) {
		munmap(map, (size_t)pagesz * 2);
		close(fd);
		return fail_msg("TC-12", "cross-page write did not return EFAULT");
	}
	/* Read crossing into PROT_NONE: ring has 8 bytes, request 20 bytes crossing boundary */
	errno = 0;
	if (read(fd, map + pagesz - 4, 8) != -1 || errno != EFAULT) {
		munmap(map, (size_t)pagesz * 2);
		close(fd);
		return fail_msg("TC-12", "cross-page read did not return EFAULT");
	}

	munmap(map, (size_t)pagesz * 2);

	/* Buffer contents must be completely unchanged */
	memset(buf, 0, sizeof(buf));
	n = read(fd, buf, sizeof(buf));
	if (n != (ssize_t)strlen(seed) || memcmp(buf, seed, strlen(seed)) != 0) {
		close(fd);
		return fail_msg("TC-12", "buffer changed after EFAULT");
	}
	errno = 0;
	if (read(fd, buf, 1) != -1 || errno != EAGAIN) {
		close(fd);
		return fail_msg("TC-12", "unexpected extra bytes after EFAULT");
	}

	close(fd);
	printf("[PASS] TC-12 (efault): NULL, 0x1, and cross-page fault return EFAULT with buffer intact\n");
	return 0;
}

/* ---------- TC-13: poll() ---------- */

static int test_poll(void)
{
	size_t cap = (size_t)g_capacity;
	uint8_t *fill = malloc(cap);
	struct pollfd pfd;
	pthread_t th;
	struct delayed_write_arg warg;
	struct delayed_read_arg rarg;
	int fd, rfd;
	uint64_t t0, dt;

	if (!fill)
		return fail_msg("TC-13", "malloc failed");
	memset(fill, 0x77, cap);

	drain_device(DEV0);
	fd = open(DEV0, O_RDWR);
	if (fd < 0) {
		free(fill);
		return fail_msg("TC-13", "open failed");
	}

	/* 1. Empty + writer open: POLLOUT only */
	pfd.fd = fd;
	pfd.events = POLLIN | POLLOUT;
	pfd.revents = 0;
	if (poll(&pfd, 1, 100) != 1 || !(pfd.revents & POLLOUT) || (pfd.revents & POLLIN)) {
		close(fd); free(fill);
		return fail_msg("TC-13", "empty+writer poll state wrong");
	}

	/* 2. Partial data: POLLIN | POLLOUT */
	if (write_all(fd, "HI", 2) != 2) {
		close(fd); free(fill);
		return fail_msg("TC-13", "write HI failed");
	}
	pfd.revents = 0;
	if (poll(&pfd, 1, 100) != 1 || !(pfd.revents & POLLIN) || !(pfd.revents & POLLOUT)) {
		close(fd); free(fill);
		return fail_msg("TC-13", "partial data poll state wrong");
	}

	/* 3. Full: POLLIN only */
	if (write_all(fd, fill, cap - 2) != (ssize_t)(cap - 2)) {
		close(fd); free(fill);
		return fail_msg("TC-13", "fill failed");
	}
	pfd.revents = 0;
	if (poll(&pfd, 1, 100) != 1 || !(pfd.revents & POLLIN) || (pfd.revents & POLLOUT)) {
		close(fd); free(fill);
		return fail_msg("TC-13", "full poll state wrong");
	}

	/* 4. Sleeping poll(POLLOUT) wakes when reader frees space */
	rarg.fd = fd;
	rarg.delay_ms = 200;
	rarg.nbytes = 64;
	pthread_create(&th, NULL, delayed_reader_thread, &rarg);
	pfd.events = POLLOUT;
	pfd.revents = 0;
	t0 = now_ms();
	int pr = poll(&pfd, 1, 2000);
	dt = now_ms() - t0;
	pthread_join(th, NULL);
	if (pr != 1 || !(pfd.revents & POLLOUT) || dt < 150) {
		close(fd); free(fill);
		return fail_msg("TC-13", "poll(POLLOUT) did not wake properly");
	}
	close(fd);
	drain_device(DEV0);

	/* 5. Sleeping poll(POLLIN) wakes when writer writes */
	fd = open(DEV0, O_RDWR);
	warg.fd = fd;
	warg.delay_ms = 200;
	warg.msg = "PING";
	warg.close_only = false;
	pthread_create(&th, NULL, delayed_writer_thread, &warg);
	pfd.fd = fd;
	pfd.events = POLLIN;
	pfd.revents = 0;
	t0 = now_ms();
	pr = poll(&pfd, 1, 2000);
	dt = now_ms() - t0;
	pthread_join(th, NULL);
	close(fd);
	drain_device(DEV0);
	if (pr != 1 || !(pfd.revents & POLLIN) || dt < 150) {
		free(fill);
		return fail_msg("TC-13", "poll(POLLIN) did not wake properly");
	}

	/* 6. Empty + no writer: returns immediately with POLLIN or POLLHUP */
	rfd = open(DEV0, O_RDONLY);
	if (rfd < 0) {
		free(fill);
		return fail_msg("TC-13", "open rfd failed");
	}
	pfd.fd = rfd;
	pfd.events = POLLIN;
	pfd.revents = 0;
	pr = poll(&pfd, 1, 100);
	close(rfd);
	free(fill);
	if (pr != 1 || !(pfd.revents & (POLLIN | POLLHUP)))
		return fail_msg("TC-13", "EOF poll did not signal POLLIN/POLLHUP");

	printf("[PASS] TC-13 (poll): empty/partial/full/wake/EOF states verified\n");
	return 0;
}

/* ---------- TC-15: Multi-threaded stress test (4W + 4R, >= 60s) ---------- */

struct __attribute__((packed)) stress_pkt {
	uint32_t magic;
	uint32_t writer_id;
	uint64_t seq;
	uint8_t payload[44];
	uint32_t crc;
};

struct stress_state {
	pthread_mutex_t lock;
	uint64_t stop_ms;
	uint64_t sent[STRESS_WRITERS];
	uint64_t bytes_written;
	uint64_t bytes_read;
	uint64_t packets_read;
	uint64_t bad_len;
	uint64_t bad_magic;
	uint64_t bad_crc;
	uint64_t duplicates;
	uint64_t writer_errors;
	uint64_t reader_errors;
	uint8_t *seen_bits[STRESS_WRITERS];
	size_t seen_bytes[STRESS_WRITERS];
};

static int mark_seen(struct stress_state *st, uint32_t wid, uint64_t seq)
{
	size_t byte_idx = (size_t)(seq >> 3);
	uint8_t mask = (uint8_t)(1U << (seq & 7U));

	if (wid >= STRESS_WRITERS)
		return -1;
	if (byte_idx >= st->seen_bytes[wid]) {
		size_t new_sz = st->seen_bytes[wid] ? st->seen_bytes[wid] : 4096;
		while (new_sz <= byte_idx)
			new_sz *= 2;
		uint8_t *nb = realloc(st->seen_bits[wid], new_sz);
		if (!nb)
			return -2;
		memset(nb + st->seen_bytes[wid], 0, new_sz - st->seen_bytes[wid]);
		st->seen_bits[wid] = nb;
		st->seen_bytes[wid] = new_sz;
	}
	if (st->seen_bits[wid][byte_idx] & mask)
		return 1; /* duplicate */
	st->seen_bits[wid][byte_idx] |= mask;
	return 0;
}

static uint64_t count_missing(struct stress_state *st)
{
	uint64_t missing = 0;

	for (uint32_t w = 0; w < STRESS_WRITERS; w++) {
		for (uint64_t s = 0; s < st->sent[w]; s++) {
			size_t bi = (size_t)(s >> 3);
			uint8_t mask = (uint8_t)(1U << (s & 7U));
			if (bi >= st->seen_bytes[w] || !(st->seen_bits[w][bi] & mask))
				missing++;
		}
	}
	return missing;
}

struct stress_worker_arg {
	struct stress_state *st;
	uint32_t id;
	int fd;
};

static void *stress_writer_fn(void *arg)
{
	struct stress_worker_arg *wa = (struct stress_worker_arg *)arg;
	struct stress_state *st = wa->st;
	struct stress_pkt pkt;
	uint64_t seq = 0;
	int fd = wa->fd;

	if (fd < 0) {
		pthread_mutex_lock(&st->lock);
		st->writer_errors++;
		pthread_mutex_unlock(&st->lock);
		return NULL;
	}

	while (now_ms() < st->stop_ms) {
		pkt.magic = PKT_MAGIC;
		pkt.writer_id = wa->id;
		pkt.seq = seq;
		for (size_t i = 0; i < sizeof(pkt.payload); i++)
			pkt.payload[i] = (uint8_t)((wa->id * 53 + seq * 7 + i) & 0xFF);
		pkt.crc = crc32_calc(&pkt, sizeof(pkt) - sizeof(pkt.crc));

		int wr = write_pkt_nonblock(fd, &pkt, sizeof(pkt), NULL, st->stop_ms);
		if (wr == 0 || wr == -2)
			break;
		if (wr != 1) {
			pthread_mutex_lock(&st->lock);
			st->writer_errors++;
			pthread_mutex_unlock(&st->lock);
			break;
		}
		seq++;
	}

	close(fd);
	pthread_mutex_lock(&st->lock);
	st->sent[wa->id] = seq;
	st->bytes_written += seq * sizeof(pkt);
	pthread_mutex_unlock(&st->lock);
	return NULL;
}

static void *stress_reader_fn(void *arg)
{
	struct stress_worker_arg *ra = (struct stress_worker_arg *)arg;
	struct stress_state *st = ra->st;
	struct stress_pkt pkt;
	uint64_t hard_deadline = st->stop_ms + 15000ULL;
	int fd = open(DEV0, O_RDONLY | O_NONBLOCK);

	if (fd < 0) {
		pthread_mutex_lock(&st->lock);
		st->reader_errors++;
		pthread_mutex_unlock(&st->lock);
		return NULL;
	}

	while (now_ms() < hard_deadline) {
		struct pollfd pfd = { .fd = fd, .events = POLLIN };
		int pr = poll(&pfd, 1, 1000);

		if (pr < 0) {
			if (errno == EINTR)
				continue;
			pthread_mutex_lock(&st->lock);
			st->reader_errors++;
			pthread_mutex_unlock(&st->lock);
			break;
		}
		if (pr == 0)
			continue;

		ssize_t r = read(fd, &pkt, sizeof(pkt));
		if (r == 0)
			break; /* EOF */
		if (r < 0) {
			if (errno == EINTR || errno == EAGAIN)
				continue;
			pthread_mutex_lock(&st->lock);
			st->reader_errors++;
			pthread_mutex_unlock(&st->lock);
			break;
		}

		pthread_mutex_lock(&st->lock);
		st->bytes_read += (uint64_t)r;
		if ((size_t)r != sizeof(pkt)) {
			st->bad_len++;
			pthread_mutex_unlock(&st->lock);
			continue;
		}
		if (pkt.magic != PKT_MAGIC || pkt.writer_id >= STRESS_WRITERS) {
			st->bad_magic++;
			pthread_mutex_unlock(&st->lock);
			continue;
		}
		uint32_t exp_crc = crc32_calc(&pkt, sizeof(pkt) - sizeof(pkt.crc));
		if (pkt.crc != exp_crc) {
			st->bad_crc++;
			pthread_mutex_unlock(&st->lock);
			continue;
		}
		int ms = mark_seen(st, pkt.writer_id, pkt.seq);
		if (ms == 1)
			st->duplicates++;
		else if (ms < 0)
			st->reader_errors++;
		else
			st->packets_read++;
		pthread_mutex_unlock(&st->lock);
	}

	close(fd);
	return NULL;
}

static int test_stress(void)
{
	struct stress_state st;
	pthread_t wt[STRESS_WRITERS], rt[STRESS_READERS];
	struct stress_worker_arg wa[STRESS_WRITERS], ra[STRESS_READERS];
	uint64_t total_sent = 0, missing = 0;
	uint64_t t0, dt;

	if (sizeof(struct stress_pkt) != 64)
		return fail_msg("TC-15", "stress_pkt size is not 64 bytes");

	memset(&st, 0, sizeof(st));
	pthread_mutex_init(&st.lock, NULL);

	drain_device(DEV0);
	/* Open all writer fds before starting reader threads to avoid premature EOF */
	for (uint32_t i = 0; i < STRESS_WRITERS; i++) {
		wa[i].fd = open(DEV0, O_WRONLY | O_NONBLOCK);
		if (wa[i].fd < 0) {
			for (uint32_t j = 0; j < i; j++)
				close(wa[j].fd);
			pthread_mutex_destroy(&st.lock);
			return fail_msg("TC-15", "open writer failed");
		}
	}

	t0 = now_ms();
	st.stop_ms = t0 + (uint64_t)g_stress_sec * 1000ULL;

	for (uint32_t i = 0; i < STRESS_READERS; i++) {
		ra[i].st = &st;
		ra[i].id = i;
		ra[i].fd = -1;
		pthread_create(&rt[i], NULL, stress_reader_fn, &ra[i]);
	}
	for (uint32_t i = 0; i < STRESS_WRITERS; i++) {
		wa[i].st = &st;
		wa[i].id = i;
		if (pthread_create(&wt[i], NULL, stress_writer_fn, &wa[i]) != 0) {
			close(wa[i].fd);
			pthread_mutex_lock(&st.lock);
			st.writer_errors++;
			pthread_mutex_unlock(&st.lock);
			wt[i] = 0;
		}
	}

	for (uint32_t i = 0; i < STRESS_WRITERS; i++) {
		if (wt[i] != 0)
			pthread_join(wt[i], NULL);
	}
	for (uint32_t i = 0; i < STRESS_READERS; i++)
		pthread_join(rt[i], NULL);

	dt = now_ms() - t0;
	for (uint32_t i = 0; i < STRESS_WRITERS; i++)
		total_sent += st.sent[i];
	missing = count_missing(&st);

	for (uint32_t i = 0; i < STRESS_WRITERS; i++)
		free(st.seen_bits[i]);
	pthread_mutex_destroy(&st.lock);

	printf("[INFO] TC-15 (stress): dur=%.1fs sent=%llu pkt (%llu B) read=%llu pkt (%llu B) "
	       "missing=%llu dup=%llu bad_len=%llu bad_magic=%llu bad_crc=%llu w_err=%llu r_err=%llu\n",
	       (double)dt / 1000.0,
	       (unsigned long long)total_sent,
	       (unsigned long long)st.bytes_written,
	       (unsigned long long)st.packets_read,
	       (unsigned long long)st.bytes_read,
	       (unsigned long long)missing,
	       (unsigned long long)st.duplicates,
	       (unsigned long long)st.bad_len,
	       (unsigned long long)st.bad_magic,
	       (unsigned long long)st.bad_crc,
	       (unsigned long long)st.writer_errors,
	       (unsigned long long)st.reader_errors);

	if (total_sent == 0 || missing != 0 || st.duplicates != 0 ||
	    st.bad_len != 0 || st.bad_magic != 0 || st.bad_crc != 0 ||
	    st.writer_errors != 0 || st.reader_errors != 0 ||
	    st.bytes_written != st.bytes_read) {
		return fail_msg("TC-15", "multi-threaded stress verification failed");
	}
	printf("[PASS] TC-15 (stress): every byte written was read exactly once (4W+4R, %.1fs)\n",
	       (double)dt / 1000.0);
	return 0;
}

/* ---------- CLI dispatch ---------- */

int main(int argc, char **argv)
{
	const char *mode = "all";
	int rc = 0;

	setvbuf(stdout, NULL, _IOLBF, 0);

	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--capacity") == 0 && i + 1 < argc) {
			g_capacity = atoi(argv[++i]);
		} else if (strcmp(argv[i], "--stress-sec") == 0 && i + 1 < argc) {
			g_stress_sec = atoi(argv[++i]);
		} else if (strcmp(argv[i], "--mode") == 0 && i + 1 < argc) {
			mode = argv[++i];
		} else {
			fprintf(stderr, "Usage: %s [--capacity N] [--stress-sec N] [--mode all|stress|atomic64]\n", argv[0]);
			return 2;
		}
	}

	if (strcmp(mode, "atomic64") == 0)
		return test_atomic64();
	if (strcmp(mode, "stress") == 0)
		return test_stress();

	rc |= test_nodes();
	rc |= test_isolation();
	rc |= test_stream();
	rc |= test_fifo();
	rc |= test_block_read();
	rc |= test_eof();
	rc |= test_partial_write();
	rc |= test_block_write();
	rc |= test_atomic64();
	rc |= test_nonblock();
	rc |= test_signal();
	rc |= test_efault();
	rc |= test_poll();
	rc |= test_stress();

	return rc ? 1 : 0;
}
