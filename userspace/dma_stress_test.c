/*
 * Virtio Custom DMA Engine - User-Space Zero-Copy Multi-Threaded Stress Test
 *
 * Exercises /dev/virtio_custom via mmap() (coherent DMA zero-copy buffer) and
 * concurrent ioctl(VIRTIO_CUSTOM_IOC_DMA) calls across multiple pthreads to
 * validate per-request completion, kmem_cache slab allocation, and spinlock
 * synchronization under load.
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "uapi_virtio_custom.h"

#define DEV_PATH "/dev/virtio_custom"

/* Per-thread context pointing to a disjoint [src, dst] slice in mmap'd DMA RAM. */
struct worker_ctx {
	int tid;
	int fd;             /* Open /dev/virtio_custom descriptor (owned or shared) */
	uint8_t *base;      /* User-space virtual base of mmap'd coherent DMA buffer */
	size_t src_offset;  /* Byte offset of this thread's source buffer */
	size_t dst_offset;  /* Byte offset of this thread's destination buffer */
	uint32_t len;       /* Payload size in bytes per DMA operation */
	int iters;          /* Number of FILL -> COPY -> INVERT iterations */
	bool own_fd;        /* True in per-thread-fd mode; false in shared-fd (-S) mode */
	size_t map_size;
	int errors;
	uint64_t ops_done;
	uint64_t bytes_done;
};

/* Round val up to a power-of-two boundary (used for page-aligned mmap slots). */
static size_t align_up(size_t val, size_t align)
{
	return (val + align - 1) & ~(align - 1);
}

/*
 * Negative sanity tests: verify that malformed requests are rejected with
 * EINVAL and never trigger out-of-bounds DMA or corrupt hardware stats.
 */
static int run_error_path_checks(void)
{
	long page_size = sysconf(_SC_PAGESIZE);
	size_t map_size = (size_t)page_size * 2;
	int fd;
	void *buf;
	struct virtio_custom_dma_req req;

	fd = open(DEV_PATH, O_RDWR);
	if (fd < 0) {
		perror("open(" DEV_PATH ")");
		return -1;
	}

	buf = mmap(NULL, map_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (buf == MAP_FAILED) {
		perror("mmap");
		close(fd);
		return -1;
	}

	/* Check 1: zero-length transfer must fail with EINVAL */
	memset(&req, 0, sizeof(req));
	req.opcode = VIRTIO_CUSTOM_DMA_COPY;
	req.len = 0;
	if (ioctl(fd, VIRTIO_CUSTOM_IOC_DMA, &req) != -1 || errno != EINVAL) {
		fprintf(stderr, "[ERROR CHECK] len=0 expected EINVAL, got errno=%d\n", errno);
		munmap(buf, map_size);
		close(fd);
		return -1;
	}

	/* Check 2: out-of-bounds offset must fail with EINVAL */
	memset(&req, 0, sizeof(req));
	req.opcode = VIRTIO_CUSTOM_DMA_COPY;
	req.len = 64;
	req.src_offset = map_size - 32;
	req.dst_offset = 0;
	if (ioctl(fd, VIRTIO_CUSTOM_IOC_DMA, &req) != -1 || errno != EINVAL) {
		fprintf(stderr, "[ERROR CHECK] OOB offset expected EINVAL, got errno=%d\n", errno);
		munmap(buf, map_size);
		close(fd);
		return -1;
	}

	/* Check 3: invalid opcode must fail with EINVAL */
	memset(&req, 0, sizeof(req));
	req.opcode = 99;
	req.len = 64;
	if (ioctl(fd, VIRTIO_CUSTOM_IOC_DMA, &req) != -1 || errno != EINVAL) {
		fprintf(stderr, "[ERROR CHECK] invalid opcode expected EINVAL, got errno=%d\n", errno);
		munmap(buf, map_size);
		close(fd);
		return -1;
	}

	munmap(buf, map_size);
	close(fd);
	printf("[Sanity] Error-path validation passed (len=0, OOB offset, invalid opcode -> EINVAL)\n");
	return 0;
}

/*
 * Worker thread loop: repeatedly exercises all three hardware DMA opcodes
 * (FILL -> COPY -> INVERT) on this thread's zero-copy mmap'd buffer slice,
 * verifying every byte in user space to detect any concurrency corruption.
 */
static void *worker_fn(void *arg)
{
	struct worker_ctx *w = (struct worker_ctx *)arg;
	uint8_t *src = w->base + w->src_offset;
	uint8_t *dst = w->base + w->dst_offset;

	for (int iter = 0; iter < w->iters; iter++) {
		uint8_t pat = (uint8_t)(((w->tid * 31) + iter) ^ 0x5A);
		struct virtio_custom_dma_req req;

		/* 1. Hardware DMA FILL into src */
		memset(&req, 0, sizeof(req));
		req.opcode = VIRTIO_CUSTOM_DMA_FILL;
		req.len = w->len;
		req.dst_offset = w->src_offset;
		req.pattern = pat;

		if (ioctl(w->fd, VIRTIO_CUSTOM_IOC_DMA, &req) != 0 ||
		    req.status != VIRTIO_CUSTOM_STATUS_OK ||
		    req.transferred != w->len) {
			fprintf(stderr, "[T%d iter %d] DMA FILL failed (errno=%d status=%u)\n",
				w->tid, iter, errno, req.status);
			w->errors++;
			break;
		}
		for (uint32_t k = 0; k < w->len; k++) {
			if (src[k] != pat) {
				fprintf(stderr, "[T%d iter %d] FILL mismatch at %u: got 0x%02x want 0x%02x\n",
					w->tid, iter, k, src[k], pat);
				w->errors++;
				break;
			}
		}
		if (w->errors)
			break;
		w->ops_done++;
		w->bytes_done += w->len;

		/* 2. Hardware DMA COPY src -> dst */
		memset(dst, 0, w->len);
		memset(&req, 0, sizeof(req));
		req.opcode = VIRTIO_CUSTOM_DMA_COPY;
		req.len = w->len;
		req.src_offset = w->src_offset;
		req.dst_offset = w->dst_offset;

		if (ioctl(w->fd, VIRTIO_CUSTOM_IOC_DMA, &req) != 0 ||
		    req.status != VIRTIO_CUSTOM_STATUS_OK ||
		    req.transferred != w->len) {
			fprintf(stderr, "[T%d iter %d] DMA COPY failed (errno=%d status=%u)\n",
				w->tid, iter, errno, req.status);
			w->errors++;
			break;
		}
		if (memcmp(src, dst, w->len) != 0) {
			fprintf(stderr, "[T%d iter %d] COPY memcmp mismatch\n", w->tid, iter);
			w->errors++;
			break;
		}
		w->ops_done++;
		w->bytes_done += w->len;

		/* 3. Hardware DMA INVERT src -> dst */
		memset(dst, 0, w->len);
		memset(&req, 0, sizeof(req));
		req.opcode = VIRTIO_CUSTOM_DMA_INVERT;
		req.len = w->len;
		req.src_offset = w->src_offset;
		req.dst_offset = w->dst_offset;

		if (ioctl(w->fd, VIRTIO_CUSTOM_IOC_DMA, &req) != 0 ||
		    req.status != VIRTIO_CUSTOM_STATUS_OK ||
		    req.transferred != w->len) {
			fprintf(stderr, "[T%d iter %d] DMA INVERT failed (errno=%d status=%u)\n",
				w->tid, iter, errno, req.status);
			w->errors++;
			break;
		}
		uint8_t inv = (uint8_t)(~pat);
		for (uint32_t k = 0; k < w->len; k++) {
			if (dst[k] != inv) {
				fprintf(stderr, "[T%d iter %d] INVERT mismatch at %u: got 0x%02x want 0x%02x\n",
					w->tid, iter, k, dst[k], inv);
				w->errors++;
				break;
			}
		}
		if (w->errors)
			break;
		w->ops_done++;
		w->bytes_done += w->len;
	}

	return NULL;
}

static void usage(const char *prog)
{
	fprintf(stderr,
		"Usage: %s [-t threads] [-i iters] [-s size_bytes] [-S]\n"
		"  -t  Number of concurrent threads (default: 8)\n"
		"  -i  Iterations per thread (default: 100)\n"
		"  -s  DMA transfer size in bytes (default: 4096)\n"
		"  -S  Share a single FD and mmap buffer across all threads\n",
		prog);
}

int main(int argc, char **argv)
{
	int num_threads = 8;
	int iters = 100;
	uint32_t len = 4096;
	bool shared_fd = false;
	int opt;

	while ((opt = getopt(argc, argv, "t:i:s:Sh")) != -1) {
		switch (opt) {
		case 't':
			num_threads = atoi(optarg);
			break;
		case 'i':
			iters = atoi(optarg);
			break;
		case 's':
			len = (uint32_t)strtoul(optarg, NULL, 0);
			break;
		case 'S':
			shared_fd = true;
			break;
		default:
			usage(argv[0]);
			return 1;
		}
	}

	if (num_threads <= 0 || iters <= 0 || len == 0) {
		usage(argv[0]);
		return 1;
	}

	if (run_error_path_checks() != 0)
		return 1;

	long page_size = sysconf(_SC_PAGESIZE);
	size_t slot_size = align_up((size_t)len * 2, (size_t)page_size);

	pthread_t *threads = calloc((size_t)num_threads, sizeof(*threads));
	struct worker_ctx *ctxs = calloc((size_t)num_threads, sizeof(*ctxs));
	if (!threads || !ctxs) {
		perror("calloc");
		free(threads);
		free(ctxs);
		return 1;
	}

	int common_fd = -1;
	uint8_t *common_base = MAP_FAILED;
	size_t common_map_size = slot_size * (size_t)num_threads;

	if (shared_fd) {
		common_fd = open(DEV_PATH, O_RDWR);
		if (common_fd < 0) {
			perror("open(" DEV_PATH ")");
			return 1;
		}
		common_base = mmap(NULL, common_map_size, PROT_READ | PROT_WRITE,
				   MAP_SHARED, common_fd, 0);
		if (common_base == MAP_FAILED) {
			perror("mmap(shared)");
			close(common_fd);
			return 1;
		}
	}

	for (int t = 0; t < num_threads; t++) {
		ctxs[t].tid = t;
		ctxs[t].len = len;
		ctxs[t].iters = iters;

		if (shared_fd) {
			ctxs[t].fd = common_fd;
			ctxs[t].base = common_base;
			ctxs[t].src_offset = (size_t)t * slot_size;
			ctxs[t].dst_offset = ctxs[t].src_offset + len;
			ctxs[t].own_fd = false;
			ctxs[t].map_size = common_map_size;
		} else {
			ctxs[t].fd = open(DEV_PATH, O_RDWR);
			if (ctxs[t].fd < 0) {
				perror("open(" DEV_PATH ")");
				return 1;
			}
			ctxs[t].base = mmap(NULL, slot_size, PROT_READ | PROT_WRITE,
					    MAP_SHARED, ctxs[t].fd, 0);
			if (ctxs[t].base == MAP_FAILED) {
				perror("mmap(per-thread)");
				close(ctxs[t].fd);
				return 1;
			}
			ctxs[t].src_offset = 0;
			ctxs[t].dst_offset = len;
			ctxs[t].own_fd = true;
			ctxs[t].map_size = slot_size;
		}
	}

	printf("[Stress] Starting %d threads x %d iters x 3 ops (size=%u B, mode=%s)...\n",
	       num_threads, iters, len, shared_fd ? "shared-fd" : "per-thread-fd");

	struct timespec ts_start, ts_end;
	clock_gettime(CLOCK_MONOTONIC, &ts_start);

	for (int t = 0; t < num_threads; t++) {
		if (pthread_create(&threads[t], NULL, worker_fn, &ctxs[t]) != 0) {
			perror("pthread_create");
			return 1;
		}
	}

	uint64_t total_ops = 0;
	uint64_t total_bytes = 0;
	int total_errors = 0;

	for (int t = 0; t < num_threads; t++) {
		pthread_join(threads[t], NULL);
		total_ops += ctxs[t].ops_done;
		total_bytes += ctxs[t].bytes_done;
		total_errors += ctxs[t].errors;

		if (ctxs[t].own_fd) {
			munmap(ctxs[t].base, ctxs[t].map_size);
			close(ctxs[t].fd);
		}
	}

	clock_gettime(CLOCK_MONOTONIC, &ts_end);

	if (shared_fd) {
		munmap(common_base, common_map_size);
		close(common_fd);
	}

	free(threads);
	free(ctxs);

	double elapsed = (double)(ts_end.tv_sec - ts_start.tv_sec) +
			 (double)(ts_end.tv_nsec - ts_start.tv_nsec) / 1e9;
	double mb = (double)total_bytes / (1024.0 * 1024.0);
	double ops_sec = elapsed > 0.0 ? (double)total_ops / elapsed : 0.0;
	double mb_sec = elapsed > 0.0 ? mb / elapsed : 0.0;

	printf("[Result] ops=%llu, bytes=%llu (%.2f MiB), time=%.3fs, %.1f ops/s, %.2f MiB/s, errors=%d\n",
	       (unsigned long long)total_ops,
	       (unsigned long long)total_bytes,
	       mb, elapsed, ops_sec, mb_sec, total_errors);

	return total_errors == 0 ? 0 : 1;
}
