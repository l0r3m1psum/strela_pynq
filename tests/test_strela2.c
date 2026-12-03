#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <drm/drm.h>
#include <linux/sync_file.h>

#include "kselftest.h"
#include "strela_drm.h"

#define STRELA_TESTING_BITSTREAMS
#include "strela.h"

/* The free list libstrela hands out buffers from. The library keeps it private,
 * so the allocator suite compiles its own copy of the source, and uses only the
 * free list from it. */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#include "allocators.c"
#pragma GCC diagnostic pop

static strela_word
max(strela_word a, strela_word b) { return a > b ? a : b; }

/* Failures within the test that is currently running. */
static int failures;

#define CHECK(cond, fmt, ...)                                                  \
	do {                                                                   \
		if (!(cond)) {                                                 \
			ksft_print_msg("%s:%d: " fmt "\n", __func__, __LINE__, \
				       ##__VA_ARGS__);                         \
			failures++;                                            \
		}                                                              \
	} while (0)

/* ------------------------------------------------------------------------- */

/* Open the n-th STRELA. Accel minors are handed out in probe order and shared
 * with every other accelerator in the system, so the node number means nothing:
 * ask each one what driver is behind it. */
static int strela_open(int nth)
{
	char path[32];
	int found = 0;

	for (int minor = 0; minor < 8; minor++) {
		char name[16] = { 0 };
		struct drm_version version = {
			.name = name,
			.name_len = sizeof name - 1,
		};
		int fd;

		snprintf(path, sizeof path, "/dev/accel/accel%d", minor);
		fd = open(path, O_RDWR | O_CLOEXEC);
		if (fd < 0)
			continue;

		if (ioctl(fd, DRM_IOCTL_VERSION, &version) == 0 &&
		    strcmp(name, "strela") == 0 && found++ == nth)
			return fd;

		close(fd);
	}

	return -1;
}

/* The N in /dev/accel/accelN behind an open device, which is how libstrela
 * names a device. */
static unsigned strela_minor(int fd)
{
	struct stat st;

	if (fstat(fd, &st) < 0)
		ksft_exit_fail_msg("fstat: %s\n", strerror(errno));
	return minor(st.st_rdev);
}

#define PARAM_DIR "/sys/module/strela2/parameters/"

/* Module parameters are fixed at load time; tests only read them and adapt.
 * Returns false when the parameter is not there, which is how a test detects
 * real hardware rather than the simulator. */
static bool get_param(const char *name, unsigned int *value)
{
	char path[128];
	char buf[32];
	int fd, len;

	snprintf(path, sizeof path, PARAM_DIR "%s", name);
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return false;

	len = read(fd, buf, sizeof buf - 1);
	close(fd);
	if (len <= 0)
		return false;

	buf[len] = '\0';
	return sscanf(buf, "%u", value) == 1;
}

static long now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec * 1000L + ts.tv_nsec / 1000000;
}

static int gem_new(int fd, __u64 size, __u32 *handle)
{
	struct drm_strela_gem_new args = { .size = size };
	int ret = ioctl(fd, DRM_IOCTL_STRELA_GEM_NEW, &args);

	if (ret == 0)
		*handle = args.handle;
	return ret;
}

/* Like gem_new, but also maps the buffer: GEM_NEW hands back the fake mmap
 * offset to pass to mmap(2). */
static int gem_new_mapped(int fd, __u64 size, __u32 *handle, void **ptr)
{
	struct drm_strela_gem_new args = { .size = size };

	if (ioctl(fd, DRM_IOCTL_STRELA_GEM_NEW, &args) < 0)
		return -1;

	*ptr = mmap(NULL, args.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd,
		    args.offset);
	if (*ptr == MAP_FAILED)
		return -1;

	*handle = args.handle;
	return 0;
}

static int gem_sync(int fd, __u32 handle, __u32 flags, __u64 offset, __u64 length)
{
	struct drm_strela_gem_sync args = {
		.handle = handle, .flags = flags,
		.offset = offset, .length = length,
	};

	return ioctl(fd, DRM_IOCTL_STRELA_GEM_SYNC, &args);
}

static int gem_close(int fd, __u32 handle)
{
	struct drm_gem_close args = { .handle = handle };

	return ioctl(fd, DRM_IOCTL_GEM_CLOSE, &args);
}

/* Sync objects: created by userspace, handed to submit, waited on afterwards. */
static __u32 syncobj_new(int fd)
{
	struct drm_syncobj_create args = { 0 };

	if (ioctl(fd, DRM_IOCTL_SYNCOBJ_CREATE, &args) < 0)
		return 0;
	return args.handle;
}

static void syncobj_put(int fd, __u32 handle)
{
	struct drm_syncobj_destroy args = { .handle = handle };

	if (handle)
		ioctl(fd, DRM_IOCTL_SYNCOBJ_DESTROY, &args);
}

/* DRM_IOCTL_SYNCOBJ_WAIT takes an absolute CLOCK_MONOTONIC deadline, so a
 * timeout of 0 means "is it signalled right now". */
static bool syncobj_wait(int fd, __u32 handle, int timeout_ms)
{
	struct timespec ts;
	struct drm_syncobj_wait args = {
		.handles = (__u64)(uintptr_t)&handle,
		.count_handles = 1,
		.flags = DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL,
	};

	clock_gettime(CLOCK_MONOTONIC, &ts);
	args.timeout_nsec = (__s64)ts.tv_sec * 1000000000 + ts.tv_nsec +
			    (__s64)timeout_ms * 1000000;

	return ioctl(fd, DRM_IOCTL_SYNCOBJ_WAIT, &args) == 0;
}

/* Sync object handles are per open file. Moving a fence to another device means
 * exporting the object as an fd and importing it there. Returns a handle valid
 * on dst_fd, or 0. */
static __u32 syncobj_import(int dst_fd, int src_fd, __u32 handle)
{
	struct drm_syncobj_handle export = { .handle = handle };
	struct drm_syncobj_handle import = { 0 };
	int ret;

	if (ioctl(src_fd, DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, &export) < 0)
		return 0;

	import.fd = export.fd;
	ret = ioctl(dst_fd, DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE, &import);
	close(export.fd);

	return ret == 0 ? import.handle : 0;
}

/* A wait says only "signalled", never why. The fence's error is visible through
 * a sync_file export, which is how a test tells a failed job from a good one. */
static int syncobj_status(int fd, __u32 handle)
{
	struct drm_syncobj_handle export = {
		.handle = handle,
		.flags = DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE,
	};
	struct sync_fence_info fence_info = { 0 };
	struct sync_file_info info = {
		.num_fences = 1,
		.sync_fence_info = (__u64)(uintptr_t)&fence_info,
	};
	int ret;

	if (ioctl(fd, DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, &export) < 0)
		return -errno;

	ret = ioctl(export.fd, SYNC_IOC_FILE_INFO, &info);
	close(export.fd);
	if (ret < 0)
		return -errno;

	return fence_info.status;
}

/* DRM_IOCTL_STRELA_SUBMIT, for callers that fill in only the columns they use.
 * Every binding has to name a buffer, so the ones left zeroed are pointed at a
 * spare one, with their count still 0. The job holds its own reference to the
 * spare, so the handle can go as soon as the submit returns. */
static int strela_submit(int fd, struct drm_strela_submit *args)
{
	__u32 spare;
	int ret, err;

	if (gem_new(fd, STRELA_WORD_SIZE, &spare))
		return -1;

	for (int i = 0; i < STRELA_NUM_IO_COLS; i++) {
		if (!args->inputs[i].handle)
			args->inputs[i].handle = spare;
		if (!args->outputs[i].handle)
			args->outputs[i].handle = spare;
	}

	ret = ioctl(fd, DRM_IOCTL_STRELA_SUBMIT, args);
	err = errno;
	gem_close(fd, spare);
	errno = err;
	return ret;
}

/* Submit a job reading in_handle and writing out_handle, optionally waiting for
 * in_syncobj first (0 means no dependency). The completion fence lands in
 * out_syncobj. Returns 0, or -1 with errno set. */
static int submit_after(int fd, __u32 config, __u32 in_handle, __u32 out_handle,
			__u32 out_syncobj, __u32 in_syncobj)
{
	struct drm_strela_submit args = {
		.config = { .handle = config, .count = 80 },
		.out_syncobj = out_syncobj,
		.in_syncobj = in_syncobj,
	};

	if (in_syncobj)
		args.flags |= DRM_STRELA_SUBMIT_WAIT_SYNCOBJ;

	args.inputs[0] = (struct drm_strela_strided_binding){
		.handle = in_handle, .count = 16, .stride = 1,
	};
	args.outputs[0] = (struct drm_strela_binding){
		.handle = out_handle, .count = 16,
	};

	return strela_submit(fd, &args);
}

/* Submit with a fresh sync object; returns its handle, or 0 with errno set. */
static __u32 submit(int fd, __u32 config, __u32 in_handle, __u32 out_handle)
{
	__u32 sync = syncobj_new(fd);

	if (!sync)
		return 0;

	if (submit_after(fd, config, in_handle, out_handle, sync, 0) < 0) {
		int err = errno;

		syncobj_put(fd, sync);
		errno = err;
		return 0;
	}

	return sync;
}

/* Buffers big enough for the bindings above. */
static int make_buffers(int fd, __u32 *config, __u32 *in, __u32 *out)
{
	uint32_t *config_ptr;

	if (gem_new_mapped(fd, 80 * STRELA_WORD_SIZE, config, (void **)&config_ptr) ||
	    gem_new(fd, 16 * STRELA_WORD_SIZE, in) ||
	    gem_new(fd, 16 * STRELA_WORD_SIZE, out))
		return -1;

	/* We have to configure the fabric to avoid the CGRA timing out. */
	CHECK(gem_sync(fd, *config, DRM_STRELA_SYNC_PREP | DRM_STRELA_SYNC_WRITE,
		0, sizeof bypass_kernel_bitstream) == 0,
		"sync(config) failed: %s", strerror(errno));
	memcpy(config_ptr, bypass_kernel_bitstream, sizeof bypass_kernel_bitstream);
	CHECK(gem_sync(fd, *config, DRM_STRELA_SYNC_FINI | DRM_STRELA_SYNC_WRITE,
		0, sizeof bypass_kernel_bitstream) == 0,
		"sync(config) failed: %s", strerror(errno));
	return 0;
}

/* ------------------------------------------------------------------------- */

/* A job runs to completion and its fence signals. */
static void test_single_job(int fd)
{
	__u32 config, in, out, sync;

	CHECK(make_buffers(fd, &config, &in, &out) == 0, "gem_new failed: %s",
	      strerror(errno));

	sync = submit(fd, config, in, out);
	CHECK(sync != 0, "submit failed: %s", strerror(errno));
	if (!sync)
		return;

	CHECK(syncobj_wait(fd, sync, 2000), "fence never signalled");
	syncobj_put(fd, sync);
}

/* TODO(Diego): libsterla should allocate a single GEM BO for kernels and
 * sub-allocate from there. gem_sync should take additional arguments,
 * for the sync range, which the underlying IOCTL already has. */

/* The simulator's bypass kernel copies every enabled column from its input to
 * its output, so a job is observable as data movement and not only as a fence
 * that signals. Three columns are bound and the fourth is left with a count of
 * 0, which must be skipped rather than copied.
 *
 * Skipped on real hardware, where the CGRA computes whatever it was configured
 * to compute.
 *
 * This is also the only test that drives DRM_IOCTL_STRELA_GEM_SYNC around a
 * job, both ways: clean before submitting, invalidate once the fence signals.
 * The invalidate is what caught the allocation direction — it is an API
 * violation unless the buffer was allocated DMA_BIDIRECTIONAL, which is why the
 * driver allocates its own rather than calling drm_gem_dma_create(). Run this
 * against a CONFIG_DMA_API_DEBUG kernel or it proves nothing. */
static void test_data_is_copied(int fd)
{
	enum { N = 16, COLS = 3 };
	__u32 config, in[COLS], out[COLS], sync;
	__u32 *in_ptr[COLS], *out_ptr[COLS], *config_ptr;
	struct drm_strela_submit args = { 0 };
	int c, i;

	if (gem_new_mapped(fd, 80 * STRELA_WORD_SIZE, &config, (void **)&config_ptr)) {
		CHECK(false, "gem_new_mapped(config) failed: %s", strerror(errno));
		return;
	}
	CHECK(gem_sync(fd, config, DRM_STRELA_SYNC_PREP | DRM_STRELA_SYNC_WRITE,
		0, sizeof bypass_kernel_bitstream) == 0,
		"sync(config) failed: %s", strerror(errno));
	memcpy(config_ptr, bypass_kernel_bitstream, sizeof bypass_kernel_bitstream);
	CHECK(gem_sync(fd, config, DRM_STRELA_SYNC_FINI | DRM_STRELA_SYNC_WRITE,
		0, sizeof bypass_kernel_bitstream) == 0,
		"sync(config) failed: %s", strerror(errno));

	for (c = 0; c < COLS; c++) {
		if (gem_new_mapped(fd, N * STRELA_WORD_SIZE, &in[c],
				   (void **)&in_ptr[c]) ||
		    gem_new_mapped(fd, N * STRELA_WORD_SIZE, &out[c],
				   (void **)&out_ptr[c])) {
			CHECK(false, "buffer setup failed: %s", strerror(errno));
			return;
		}

		CHECK(gem_sync(fd, in[c], DRM_STRELA_SYNC_PREP | DRM_STRELA_SYNC_WRITE,
			0, N * STRELA_WORD_SIZE) == 0,
			"sync(in %d) failed: %s", c, strerror(errno));
		CHECK(gem_sync(fd, out[c], DRM_STRELA_SYNC_PREP | DRM_STRELA_SYNC_WRITE,
			0, N * STRELA_WORD_SIZE) == 0,
			"sync(out %d) failed: %s", c, strerror(errno));
		/* Distinct per column, so a crossed pair fails loudly. */
		for (i = 0; i < N; i++) {
			in_ptr[c][i] = 0xc0ffee00u + c * 0x100u + i;
			out_ptr[c][i] = 0xdeadbeefu;
		}
		CHECK(gem_sync(fd, out[c], DRM_STRELA_SYNC_FINI | DRM_STRELA_SYNC_WRITE,
			0, N * STRELA_WORD_SIZE) == 0,
			"sync(out %d) failed: %s", c, strerror(errno));
		CHECK(gem_sync(fd, in[c], DRM_STRELA_SYNC_FINI | DRM_STRELA_SYNC_WRITE,
			0, N * STRELA_WORD_SIZE) == 0,
			"sync(in %d) failed: %s", c, strerror(errno));
	}

	sync = syncobj_new(fd);
	CHECK(sync != 0, "syncobj_new failed");

	args.config = (struct drm_strela_binding){
		.handle = config, .count = 80,
	};
	args.out_syncobj = sync;
	for (c = 0; c < COLS; c++) {
		args.inputs[c] = (struct drm_strela_strided_binding){
			.handle = in[c], .count = N, .stride = 1,
		};
		args.outputs[c] = (struct drm_strela_binding){
			.handle = out[c], .count = N,
		};
	}
	/* Column 3 is left for strela_submit() to mark unused. */

	CHECK(strela_submit(fd, &args) == 0,
	      "submit failed: %s", strerror(errno));
	CHECK(syncobj_wait(fd, sync, 4000), "fence never signalled");
	CHECK(syncobj_status(fd, sync) > 0, "the job reported an error");
	syncobj_put(fd, sync);

	for (c = 0; c < COLS; c++) {
		CHECK(gem_sync(fd, out[c], DRM_STRELA_SYNC_PREP | DRM_STRELA_SYNC_READ,
			0, N * STRELA_WORD_SIZE) == 0,
		      "invalidate(out %d) failed: %s", c, strerror(errno));
		for (i = 0; i < N; i++)
			CHECK(out_ptr[c][i] == 0xc0ffee00u + c * 0x100u + i,
			      "column %d word %d is 0x%08x, expected 0x%08x",
			      c, i, out_ptr[c][i],
			      0xc0ffee00u + c * 0x100u + i);
		CHECK(gem_sync(fd, out[c], DRM_STRELA_SYNC_FINI | DRM_STRELA_SYNC_READ,
			0, N * STRELA_WORD_SIZE) == 0,
		      "invalidate(out %d) failed: %s", c, strerror(errno));

		munmap(in_ptr[c], N * STRELA_WORD_SIZE);
		munmap(out_ptr[c], N * STRELA_WORD_SIZE);
	}
}

/* GEM_SYNC's own argument checking, which nothing else covers. A partial range
 * is the interesting case: the driver allows it deliberately, because the DMA
 * API lets a sync cover less than the mapping. */
static void test_gem_sync_args(int fd)
{
	const __u32 both = DRM_STRELA_SYNC_RW;
	__u32 handle;
	/* Exactly one page. GEM objects are page-granular — GEM_NEW rounds the
	 * requested size up — and the ioctl checks ranges against the object,
	 * so asking for less than a page would leave the tail of it legal and
	 * the out-of-range cases below would pass. */
	__u64 size = (__u64)sysconf(_SC_PAGESIZE);

	if (gem_new(fd, size, &handle)) {
		CHECK(false, "gem_new failed: %s", strerror(errno));
		return;
	}

	CHECK(gem_sync(fd, handle, both, 0, size) == 0,
	      "whole-buffer sync failed: %s", strerror(errno));
#if 0
	CHECK(gem_sync(fd, handle, DRM_STRELA_SYNC_RW,
		       STRELA_WORD_SIZE, STRELA_WORD_SIZE) == 0,
	      "one-word sync failed: %s", strerror(errno));
	CHECK(gem_sync(fd, handle, 0, 0, size) == 0,
	      "sync with no direction failed: %s", strerror(errno));
#endif

	CHECK(gem_sync(fd, handle, 1u << 7, 0, size) < 0,
	      "sync accepted an unknown flag");
	CHECK(gem_sync(fd, handle, both, 0, size + 1) < 0,
	      "sync accepted a range past the end");
	CHECK(gem_sync(fd, handle, both, size, STRELA_WORD_SIZE) < 0,
	      "sync accepted an offset at the end");
	CHECK(gem_sync(fd, 0xdeadbeef, both, 0, size) < 0,
	      "sync accepted a bogus handle");

	gem_close(fd, handle);
}

/* Submit does not wait for the job: it queues it and returns. This is the whole
 * point of the rewrite, and the reason the old blocking ioctls are gone.
 *
 * Checked logically rather than by timing: with slow jobs, submit must return
 * while the fence is still unsignalled. A timing threshold cannot tell the two
 * apart under emulation, where an ioctl costs more than a job. */
static void test_submit_is_async(int fd)
{
	__u32 config, in, out, sync;

	CHECK(make_buffers(fd, &config, &in, &out) == 0, "gem_new failed");

	sync = submit(fd, config, in, out);
	CHECK(sync != 0, "submit failed: %s", strerror(errno));
	if (!sync)
		return;

	CHECK(!syncobj_wait(fd, sync, 0),
	      "fence already signalled when submit returned; submit is blocking?");
	CHECK(syncobj_wait(fd, sync, 4000), "job never finished");
	syncobj_put(fd, sync);
}

/* A job the hardware never finishes must not hang the driver: the timeout work
 * fails the fence (with -ECANCELED), and the queue keeps moving. */
static void test_timeout(int fd)
{
	__u32 config, in, out, sync, next;

	CHECK(make_buffers(fd, &config, &in, &out) == 0, "gem_new failed");

	sync = submit(fd, config, in, out);
	CHECK(sync != 0, "submit failed: %s", strerror(errno));
	if (!sync)
		return;

	CHECK(syncobj_wait(fd, sync, 4000),
	      "fence never signalled; a timed-out job must still signal");

	/* A wait cannot report this, so ask the fence itself. */
	CHECK(syncobj_status(fd, sync) < 0,
	      "fence reports status %d; expected an error", syncobj_status(fd, sync));

	syncobj_put(fd, sync);

	/* Every job times out in this configuration, so the check is that the
	 * device keeps accepting and retiring work rather than wedging. */
	next = submit(fd, config, in, out);
	CHECK(next != 0, "submit after a timeout failed: %s", strerror(errno));
	if (next) {
		CHECK(syncobj_wait(fd, next, 4000),
		      "device did not recover after a timeout");
		syncobj_put(fd, next);
	}
}

/* The device runs one job at a time, in submission order: when job k signals,
 * every earlier job has already signalled. Note this holds even though the
 * simulator jitters its delays. */
static void test_fifo_order(int fd)
{
	enum { N = 6 };
	__u32 config, in, out;
	__u32 sync[N];

	CHECK(make_buffers(fd, &config, &in, &out) == 0, "gem_new failed");

	for (int i = 0; i < N; i++) {
		sync[i] = submit(fd, config, in, out);
		CHECK(sync[i] != 0, "submit %d failed", i);
	}

	for (int i = 0; i < N; i++) {
		CHECK(syncobj_wait(fd, sync[i], 2000), "job %d never finished", i);

		/* Zero timeout: state right now, no waiting. */
		for (int j = 0; j < i; j++)
			CHECK(syncobj_wait(fd, sync[j], 0),
			      "job %d finished before job %d", i, j);
	}

	for (int i = 0; i < N; i++)
		syncobj_put(fd, sync[i]);
}

/* The kernel holds a reference to every buffer a queued job uses, so dropping
 * the userspace handle right after submitting is safe. Run this under KASAN:
 * without those references it is a use-after-free. */
static void test_buffers_outlive_handles(int fd)
{
	__u32 config, in, out, sync;

	CHECK(make_buffers(fd, &config, &in, &out) == 0, "gem_new failed");

	sync = submit(fd, config, in, out);
	CHECK(sync != 0, "submit failed: %s", strerror(errno));
	if (!sync)
		return;

	CHECK(gem_close(fd, config) == 0, "gem_close(config) failed");
	CHECK(gem_close(fd, in) == 0, "gem_close(in) failed");
	CHECK(gem_close(fd, out) == 0, "gem_close(out) failed");

	CHECK(syncobj_wait(fd, sync, 2000),
	      "job did not survive its handles being closed");
	syncobj_put(fd, sync);
}

/* A rejected submit returns an error, queues nothing, and leaks no fd. */
static void test_bad_handle(int fd)
{
	struct drm_strela_submit args = {
		.config = { .handle = 0xdeadbeef, .count = 80 },
		.out_syncobj = syncobj_new(fd),
	};
	int before, after;

	/* Count open fds by probing for the lowest free one. */
	before = dup(0);
	close(before);

	CHECK(strela_submit(fd, &args) < 0,
	      "submit with a bogus handle succeeded");
	CHECK(errno == ENOENT || errno == EINVAL, "unexpected errno %d (%s)",
	      errno, strerror(errno));

	after = dup(0);
	close(after);
	CHECK(before == after, "submit leaked an fd on the error path");
	syncobj_put(fd, args.out_syncobj);
}

/* Each device has its own queue: a busy device does not hold up another one.
 * Needs two devices and slow jobs, or the queue drains while it is being filled
 * — which is what happens under emulation, where an ioctl costs more than a
 * job. */
static void test_devices_are_independent(int fd0)
{
	__u32 config0, in0, out0, config1, in1, out1;
	__u32 sync0, sync1;
	unsigned int job_us;
	int fd1 = strela_open(1);

	if (fd1 < 0) {
		ksft_test_result_skip("devices are independent (needs two devices)\n");
		return;
	}

	if (!get_param("sim_job_delay_us", &job_us) || job_us < 10000) {
		ksft_test_result_skip("devices are independent (needs slow jobs)\n");
		close(fd1);
		return;
	}

	CHECK(make_buffers(fd0, &config0, &in0, &out0) == 0, "gem_new(0) failed");
	CHECK(make_buffers(fd1, &config1, &in1, &out1) == 0, "gem_new(1) failed");

	/* Give device 0 a backlog, then submit a single job to device 1. */
	for (int i = 0; i < 4; i++)
		syncobj_put(fd0, submit(fd0, config0, in0, out0));

	sync0 = submit(fd0, config0, in0, out0);
	sync1 = submit(fd1, config1, in1, out1);
	CHECK(sync0 && sync1, "submit failed");

	/* Device 1 has one job; device 0 has five. If the queues were shared,
	 * device 1's job could not finish first. */
	CHECK(syncobj_wait(fd1, sync1, 4000), "device 1 job never finished");
	CHECK(!syncobj_wait(fd0, sync0, 0),
	      "device 0 drained its whole queue first; shared queue?");

	CHECK(syncobj_wait(fd0, sync0, 4000), "device 0 job never finished");

	syncobj_put(fd0, sync0);
	syncobj_put(fd1, sync1);
	close(fd1);
}

/* Two processes submitting at once both make progress. The old driver refused
 * the second open() with EBUSY. */
static void test_two_processes(int fd)
{
	pid_t pid = fork();
	int status = 0;

	if (pid == 0) {
		int own_fd = strela_open(0);
		__u32 config, in, out, sync;

		if (own_fd < 0 || make_buffers(own_fd, &config, &in, &out))
			_exit(1);

		sync = submit(own_fd, config, in, out);
		_exit(sync && syncobj_wait(own_fd, sync, 4000) ? 0 : 1);
	}

	CHECK(pid > 0, "fork failed");
	test_single_job(fd);

	waitpid(pid, &status, 0);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0,
	      "the other process could not use the device");
}

/* A job can wait for someone else's fence before it runs. Uses two devices, so
 * that without the dependency the second job would finish first: they have
 * independent queues. */
static void test_in_fence(int fd0)
{
	__u32 config0, in0, out0, config1, in1, out1;
	__u32 sync0, sync1, imported;
	long start_ms, elapsed_ms;
	unsigned int job_us, job_ms;
	int fd1 = strela_open(1);

	if (fd1 < 0) {
		ksft_test_result_skip("in-fence (needs two devices)\n");
		return;
	}

	if (!get_param("sim_job_delay_us", &job_us) || job_us < 10000) {
		ksft_test_result_skip("in-fence (needs slow simulated jobs)\n");
		close(fd1);
		return;
	}
	job_ms = job_us / 1000;

	CHECK(make_buffers(fd0, &config0, &in0, &out0) == 0, "gem_new(0) failed");
	CHECK(make_buffers(fd1, &config1, &in1, &out1) == 0, "gem_new(1) failed");

	sync0 = submit(fd0, config0, in0, out0);
	CHECK(sync0 != 0, "submit on device 0 failed: %s", strerror(errno));
	if (!sync0)
		goto out;

	/* Sync object handles are per open file, so the fence has to be exported
	 * from one device and imported into the other. */
	imported = syncobj_import(fd1, fd0, sync0);
	CHECK(imported != 0, "could not move the sync object between devices: %s",
	      strerror(errno));

	sync1 = syncobj_new(fd1);
	CHECK(submit_after(fd1, config1, in1, out1, sync1, imported) == 0,
	      "submit with an in-fence failed: %s", strerror(errno));

	/* Device 1 is idle, so only the dependency can hold this back. Both jobs
	 * take sim_job_delay_us, so with the dependency honoured the second
	 * cannot finish before two job durations have passed; without it, it
	 * would finish after one, alongside the first. Emulation only makes
	 * this slower, never faster, so the lower bound is safe. */
	start_ms = now_ms();
	CHECK(syncobj_wait(fd1, sync1, 8000), "the dependent job never ran");
	elapsed_ms = now_ms() - start_ms;

	CHECK(elapsed_ms > (long)(job_ms + job_ms / 2),
	      "the dependent job finished in %ldms; two jobs of %ums each should take longer",
	      elapsed_ms, job_ms);
	CHECK(syncobj_wait(fd0, sync0, 0),
	      "the dependent job finished before the job it waits on");

	syncobj_put(fd1, sync1);
	syncobj_put(fd1, imported);
	syncobj_put(fd0, sync0);
out:
	close(fd1);
}

/* Queue n jobs as a chain: each waits for the previous one's out-fence and
 * reads the buffer the previous one wrote. The data only reaches the last
 * buffer if every job ran, and ran after the one before it. */
static void queue_chained_jobs(int fd, int n)
{
	enum { SIZE = 16 * STRELA_WORD_SIZE };
	__u32 config, unused_in, unused_out;
	/* NOTE(Diego): hmm VLA bad but I guess fine for testing. */
	__u32 buf[n + 1], sync[n];
	__u32 *first, *last;
	int i;

	/* Just to load the kernel... */
	CHECK(make_buffers(fd, &config, &unused_in, &unused_out) == 0,
	      "gem_new failed: %s", strerror(errno));
	/* TODO: write a unified function that based on the arguments passed
	 * just creates the BO or maps them as well (also the name should
	 * reflect that it setup a kernel. */
	if (gem_new_mapped(fd, SIZE, &buf[0], (void **)&first) ||
	    gem_new_mapped(fd, SIZE, &buf[n], (void **)&last)) {
		CHECK(false, "buffer setup failed: %s", strerror(errno));
		return;
	}
	for (i = 1; i < n; i++)
		CHECK(gem_new(fd, SIZE, &buf[i]) == 0, "gem_new(%d) failed: %s",
		      i, strerror(errno));

	CHECK(gem_sync(fd, buf[0], DRM_STRELA_SYNC_PREP | DRM_STRELA_SYNC_WRITE,
		0, SIZE) == 0, "sync(first) failed: %s", strerror(errno));
	CHECK(gem_sync(fd, buf[n], DRM_STRELA_SYNC_PREP | DRM_STRELA_SYNC_WRITE,
		0, SIZE) == 0, "sync(last) failed: %s", strerror(errno));
	for (i = 0; i < 16; i++) {
		first[i] = 0xc0ffee00u + i;
		last[i] = 0xdeadbeefu;
	}
	CHECK(gem_sync(fd, buf[n], DRM_STRELA_SYNC_FINI | DRM_STRELA_SYNC_WRITE,
		0, SIZE) == 0, "sync(last) failed: %s", strerror(errno));
	CHECK(gem_sync(fd, buf[0], DRM_STRELA_SYNC_FINI | DRM_STRELA_SYNC_WRITE,
		0, SIZE) == 0, "sync(first) failed: %s", strerror(errno));

	for (i = 0; i < n; i++) {
		sync[i] = syncobj_new(fd);
		CHECK(sync[i] != 0, "syncobj_new(%d) failed", i);
		CHECK(submit_after(fd, config, buf[i], buf[i + 1], sync[i],
				   i ? sync[i - 1] : 0) == 0,
		      "submit %d failed: %s", i, strerror(errno));
	}

	CHECK(syncobj_wait(fd, sync[n - 1], 4000), "the last job never finished");

	/* Positive means signalled without error, so this also catches a job
	 * that is still pending once the one waiting on it is done. */
	for (i = 0; i < n; i++)
		CHECK(syncobj_status(fd, sync[i]) > 0, "job %d has fence status %d",
		      i, syncobj_status(fd, sync[i]));

	CHECK(gem_sync(fd, buf[n], DRM_STRELA_SYNC_PREP | DRM_STRELA_SYNC_READ,
		0, SIZE) == 0, "sync(last) failed: %s", strerror(errno));
	for (i = 0; i < 16; i++)
		CHECK(last[i] == 0xc0ffee00u + i,
		      "word %d is 0x%08x after %d jobs, expected 0x%08x",
		      i, last[i], n, 0xc0ffee00u + i);
	CHECK(gem_sync(fd, buf[n], DRM_STRELA_SYNC_FINI | DRM_STRELA_SYNC_READ,
		0, SIZE) == 0, "sync(last) failed: %s", strerror(errno));

	for (i = 0; i < n; i++)
		syncobj_put(fd, sync[i]);
	munmap(first, SIZE);
	munmap(last, SIZE);
}

static void test_fence_chain(int fd)
{
	queue_chained_jobs(fd, 4);
}

/* What the CGRA wrote must survive the CPU's cache being flushed out from under
 * it. The output buffer is new and the CPU never touches it before the job, so
 * any lines of it still in the cache are left over from the driver's
 * allocation. Those lines must be clean. A dirty one written back after the job
 * overwrites the output, and the invalidate before reading cannot help: it
 * comes too late.
 *
 * Writing over several times the Zynq's 512 KB L2 evicts every line, so a dirty
 * line fails this every time, not just when an eviction happens to fall in the
 * window. queue_chained_jobs() caught this only 1 run in 10. Under QEMU, with no
 * caches, this passes trivially. */
static void test_cache_flood_keeps_output(int fd)
{
	enum { N = 16, SIZE = N * STRELA_WORD_SIZE, FLOOD = 4 << 20, LINE = 32 };
	__u32 config, unused_in, unused_out, in, out, sync;
	__u32 *in_ptr, *out_ptr;
	volatile unsigned char *flood;
	int i;

	CHECK(make_buffers(fd, &config, &unused_in, &unused_out) == 0,
	      "gem_new failed: %s", strerror(errno));
	if (gem_new_mapped(fd, SIZE, &in, (void **)&in_ptr) ||
	    gem_new_mapped(fd, SIZE, &out, (void **)&out_ptr)) {
		CHECK(false, "buffer setup failed: %s", strerror(errno));
		return;
	}

	CHECK(gem_sync(fd, in, DRM_STRELA_SYNC_PREP | DRM_STRELA_SYNC_WRITE,
		0, SIZE) == 0, "sync(in) failed: %s", strerror(errno));
	for (i = 0; i < N; i++)
		in_ptr[i] = 0xf100d000u + i;
	CHECK(gem_sync(fd, in, DRM_STRELA_SYNC_FINI | DRM_STRELA_SYNC_WRITE,
		0, SIZE) == 0, "sync(in) failed: %s", strerror(errno));

	sync = submit(fd, config, in, out);
	CHECK(sync != 0, "submit failed: %s", strerror(errno));
	if (!sync)
		return;
	CHECK(syncobj_wait(fd, sync, 2000), "fence never signalled");
	syncobj_put(fd, sync);

	/* One write per cache line. Through a volatile pointer, so that the
	 * compiler cannot drop the writes to memory that is freed right after. */
	flood = malloc(FLOOD);
	if (!flood) {
		CHECK(false, "no memory to flood the cache with");
		return;
	}
	for (i = 0; i < FLOOD; i += LINE)
		flood[i] = (unsigned char)i;
	free((void *)flood);

	CHECK(gem_sync(fd, out, DRM_STRELA_SYNC_PREP | DRM_STRELA_SYNC_READ,
		0, SIZE) == 0, "sync(out) failed: %s", strerror(errno));
	for (i = 0; i < N; i++)
		CHECK(out_ptr[i] == 0xf100d000u + i,
		      "word %d is 0x%08x, expected 0x%08x",
		      i, out_ptr[i], 0xf100d000u + i);
	CHECK(gem_sync(fd, out, DRM_STRELA_SYNC_FINI | DRM_STRELA_SYNC_READ,
		0, SIZE) == 0, "sync(out) failed: %s", strerror(errno));

	munmap(in_ptr, SIZE);
	munmap(out_ptr, SIZE);
}

/* A bad in-fence handle is rejected, and the flag is what makes the field
 * count: without it the field is ignored, which is how old userspace keeps
 * working. */
static void test_in_fence_bad_handle(int fd)
{
	struct drm_strela_submit args = {
		.flags = DRM_STRELA_SUBMIT_WAIT_SYNCOBJ,
		.in_syncobj = 0xdeadbeef,
	};
	__u32 config, in, out, sync;

	CHECK(make_buffers(fd, &config, &in, &out) == 0, "gem_new failed");
	args.out_syncobj = syncobj_new(fd);
	args.config = (struct drm_strela_binding){
		.handle = config, .count = 80,
	};
	args.inputs[0] = (struct drm_strela_strided_binding){
		.handle = in, .count = 16, .stride = 1,
	};
	args.outputs[0] = (struct drm_strela_binding){
		.handle = out, .count = 16,
	};

	CHECK(strela_submit(fd, &args) < 0,
	      "submit accepted a sync object that does not exist");
	CHECK(errno == ENOENT || errno == EINVAL, "unexpected errno %d (%s)",
	      errno, strerror(errno));
	syncobj_put(fd, args.out_syncobj);

	/* Same bogus handle, no flag: ignored. */
	sync = submit(fd, config, in, out);
	CHECK(sync != 0, "submit without the flag failed: %s", strerror(errno));
	if (sync) {
		CHECK(syncobj_wait(fd, sync, 8000), "job never finished");
		syncobj_put(fd, sync);
	}
}

/* Leaves jobs queued on purpose and returns without waiting for them. The
 * module is unloaded right after this suite, so removal has to stop the one
 * on the device and free what was started: the harness fails the run if that
 * path warns, hangs or leaks. */
static void test_leave_work_queued(int fd)
{
	__u32 config, in, out;

	CHECK(make_buffers(fd, &config, &in, &out) == 0, "gem_new failed");

	for (int i = 0; i < 4; i++) {
		__u32 sync = submit(fd, config, in, out);

		/* Dropping the sync object leaves the job in flight with nobody
		 * waiting, which is the case teardown has to handle. */
		CHECK(sync != 0, "submit %d failed: %s", i, strerror(errno));
		syncobj_put(fd, sync);
	}
}

static void test_lib_allocator_exhaustion(int fd)
{
	unsigned which = strela_minor(fd);
	strela_dev *dev = strela_dev_init(which);

	// The function is idempotent.
	dev = strela_dev_init(which);

	// printf("Testing STRELA %d\n", which);
	CHECK(strela_dev_ok(dev), "strela_dev_init failed");

	if (strela_dev_ok(dev)) {
		for (int i = 0; i < 1000; i++) {
			strela_kernel kernel = strela_kernel_alloc(dev);
			strela_buffer input = strela_buffer_alloc(dev, 1000);
			(void) kernel;
			(void) input;
		}
		CHECK(strela_dev_get_err(dev).errnum == -STRELA_ERR_NO_MEM,
			"This test should have exhausted memory");
		strela_dev_deinit(dev);
		dev = strela_dev_init(which);
	}
}

/* strela_kernel_free_all() with kernels still free must give back each slot
 * exactly once: as many allocations succeed as there are slots, and no handle
 * is handed out twice. */
static void test_lib_kernel_free_all(int fd)
{
	enum { SLOTS = 128 };
	strela_dev *dev = strela_dev_init(strela_minor(fd));
	bool seen[SLOTS] = { false };
	int n = 0;

	strela_kernel_alloc(dev);
	strela_kernel_free_all(dev);
	CHECK(strela_dev_ok(dev), "initialization failed");

	while (strela_dev_ok(dev) && n <= SLOTS) {
		strela_kernel kernel = strela_kernel_alloc(dev);

		if (!strela_dev_ok(dev))
			break;
		CHECK(kernel.handle < SLOTS && !seen[kernel.handle],
		      "allocation %d handed out kernel %u twice", n, kernel.handle);
		if (kernel.handle >= SLOTS || seen[kernel.handle])
			break;
		seen[kernel.handle] = true;
		n++;
	}
	CHECK(n == SLOTS, "%d kernels were allocated, expected %d", n, SLOTS);
	CHECK(strela_dev_get_err(dev).errnum == -STRELA_ERR_NO_MEM,
	      "the pool did not run out: error %d", strela_dev_get_err(dev).errnum);

	strela_dev_reset_err(dev);
	strela_kernel_free_all(dev);
}

static void test_lib_basic(int fd) {
	unsigned count = 0;
	CHECK(strela_dev_count(&count) != -1, "Can't count STRELAs");

	for (unsigned i = 0; i < count; i++) {
		strela_dev *dev = strela_dev_init(i);
		CHECK(strela_dev_ok(dev), "STRELA dev not ok");
		strela_dev_deinit(dev);
	}

}

/* Every STRELA open at the same time. Each one holds its own contiguous tensor
 * area for as long as it is open, so this is what runs out of CMA first when
 * the areas are too large for the board. Fill half of each area with a pattern
 * of its own, then check that none was overwritten by another device and that
 * a device rejects pointers into another device's area. */
static void test_lib_all_devices_at_once(int fd)
{
	enum { WORDS = 4 * 1024 * 1024 }; /* 16 MiB */
	// 8 is the maximum number of supported by libstrela (STRELA_DEVICE_MAX)
	strela_dev *devs[8] = { 0 };
	strela_word *ptrs[8] = { 0 };
	unsigned count = 0;
	(void) fd;

	CHECK(strela_dev_count(&count) != -1, "Can't count STRELAs");
	if (count > ARRAY_SIZE(devs))
		count = ARRAY_SIZE(devs);

	for (unsigned i = 0; i < count; i++) {
		devs[i] = strela_dev_init(i);
		CHECK(strela_dev_ok(devs[i]),
		      "STRELA %u failed to open with %u already open: error %d",
		      i, i, strela_dev_get_err(devs[i]).errnum);
	}

	for (unsigned i = 0; i < count; i++) {
		if (!strela_dev_ok(devs[i]))
			continue;
		strela_buffer b = strela_buffer_alloc(devs[i], WORDS);
		CHECK(b.valid, "STRELA %u can't allocate %u words: error %d",
		      i, WORDS, strela_dev_get_err(devs[i]).errnum);
		if (!b.valid)
			continue;
		ptrs[i] = strela_buffer_to_ptr(devs[i], b);
		for (unsigned w = 0; w < WORDS; w++)
			ptrs[i][w] = (strela_word) (i << 28 | w);
	}

	for (unsigned i = 0; i < count; i++) {
		if (!ptrs[i])
			continue;
		unsigned bad = 0;
		for (unsigned w = 0; w < WORDS; w++)
			bad += ptrs[i][w] != (strela_word) (i << 28 | w);
		CHECK(bad == 0, "STRELA %u: %u words overwritten", i, bad);

		for (unsigned j = 0; j < count; j++) {
			if (j == i || !strela_dev_ok(devs[j]))
				continue;
			CHECK(!strela_buffer_from_ptr(devs[j], ptrs[i]).valid,
			      "STRELA %u accepts a pointer into STRELA %u", j, i);
		}
	}

	for (unsigned i = 0; i < count; i++)
		if (devs[i])
			strela_dev_deinit(devs[i]);
}

/* libstrela syncs whole cache lines: a flush is rounded out to them, an
 * invalidate must already cover them exactly, since rounding it would discard a
 * neighbour's unflushed data. Buffers that get invalidated are therefore
 * allocated in multiples of this. */
/* TODO: this should be pubblically exposed by strela.h or strela_drm.h */
enum { LIB_SYNC_WORDS = 64 / sizeof(strela_word) };

/* Runs one new job to completion and frees it. */
static strela_job_state lib_run(strela_dev *dev, strela_kernel kernel,
				strela_conf *conf)
{
	strela_job job = strela_job_config(dev, kernel, conf);
	strela_job_state state;

	strela_job_submit(dev, job);
	strela_job_wait(dev, job, 2000);
	state = strela_job_poll(dev, job);
	/* The driver fails a job well before two seconds. */
	CHECK(state != STRELA_JOB_PENDING, "the job is still pending");
	if (job.valid)
		strela_job_free(dev, job);
	return state;
}

static void test_lib_bypass(int fd)
{

	strela_dev *dev = strela_dev_init(strela_minor(fd));
	size_t len = 10;
	size_t alloc_len = LIB_SYNC_WORDS;

	strela_kernel kernel = strela_kernel_alloc(dev);
	strela_kernel_set(dev, kernel, bypass_kernel_bitstream);
	strela_buffer input = strela_buffer_alloc(dev, alloc_len);
	strela_buffer output = strela_buffer_alloc(dev, alloc_len);
	strela_word *output_ref = malloc(sizeof *output_ref * len);

	CHECK(output_ref && strela_dev_ok(dev), "initialization failed");

	if (output_ref && strela_dev_ok(dev)) {
		strela_word *input_ptr = strela_buffer_to_ptr(dev, input);
		strela_word *output_ptr = strela_buffer_to_ptr(dev, output);
		for (size_t i = 0; i < len; i++) {
			input_ptr[i] = i;
		}
		memset(output_ptr, 0, sizeof *output_ptr * len);
		memcpy(output_ref, strela_buffer_to_ptr(dev, input), sizeof *output_ref * len);

		// We do this just to test the library functionality.
		strela_buffer input_copy = strela_buffer_from_ptr(dev, input_ptr);
		CHECK(memcmp(&input, &input_copy, sizeof input) == 0,
			"strela_buffer_from_ptr(dev, strela_buffer_to_ptr(dev, buf)) == buf"
			" is not true (note that the padding between the field of "
			"the struct should be zero).");
	}

	size_t len1 = len/4;
	size_t len2 = len1 + len%4;
	// Here we do not care if input or output are valid or not since if we
	// calculate junk values because one of the two buffers is not valid it
	// means that the context is not okay and the strela_job_config function
	// will ignore the data.
	strela_conf conf = {
		.inp0_offset = input.offset_words_from_base + len1*0, .inp0_count = len1, .inp0_stride = 1,
		.inp1_offset = input.offset_words_from_base + len1*1, .inp1_count = len1, .inp1_stride = 1,
		.inp2_offset = input.offset_words_from_base + len1*2, .inp2_count = len1, .inp2_stride = 1,
		.inp3_offset = input.offset_words_from_base + len1*3, .inp3_count = len2, .inp3_stride = 1,

		.out0_offset = output.offset_words_from_base + len1*0, .out0_count = len1,
		.out1_offset = output.offset_words_from_base + len1*1, .out1_count = len1,
		.out2_offset = output.offset_words_from_base + len1*2, .out2_count = len1,
		.out3_offset = output.offset_words_from_base + len1*3, .out3_count = len2,
	};

	// The device must see what the CPU wrote. That includes the zeroes in the
	// output: left dirty in the cache they could be written back later, over
	// what the device put there.
	strela_buffer_flush(dev, input, 0, len);
	strela_buffer_flush(dev, output, 0, len);
	// There is no problem running the same configuration more than once.
	for (int i = 0; i < 2; i++)
		CHECK(lib_run(dev, kernel, &conf) == STRELA_JOB_OK, "execution %d did not complete", i);
	// Not necessary to free here but this is the earliest time that it is
	// safe to do: no job names the kernel any more.
	strela_kernel_free(dev, kernel);
	// The CPU must see what the device wrote.
	strela_buffer_inval(dev, output, 0, alloc_len);
	// Not necessary to free here but this is the earliest time that it is
	// safe to do.
	strela_buffer_free(dev, input);

	CHECK(output_ref && strela_dev_ok(dev),
		"Could not execute bypass because: %d\n", strela_dev_get_err(dev).errnum);

	if (output_ref && strela_dev_ok(dev)) {
		printf("Results of bypass kernel:\n");
		// inspect_mem("input", strela_buffer_to_ptr(dev, input), len);
		// inspect_mem("output", strela_buffer_to_ptr(dev, output), len);
		// inspect_mem("output_ref", output_ref, len);
		CHECK(memcmp(strela_buffer_to_ptr(dev, output), output_ref, sizeof (strela_word) * len) == 0,
			"bypass made mistakes");
	}

	strela_buffer_free(dev, output);

	strela_dev_reset_err(dev);
	// This is not necessary but it is something that the library should be
	// capable of doing.
	strela_buffer_free_all(dev);
	strela_kernel_free_all(dev);
}

/* Correct use only: every buffer is flushed after the CPU writes it and
 * invalidated after the device does, while buffers are freed and reallocated
 * around them. The allocator's headers live in the same non-coherent memory, in
 * cache lines of their own that no sync covers. If a sync ever reached one, a
 * header or a neighbour's data would change here.
 *
 * Only real hardware can fail this: QEMU does not model the caches. */
static void test_lib_sync_stress(int fd)
{
	enum { BUFS = 24, ROUNDS = 96, MAX_WORDS = 4 * LIB_SYNC_WORDS, EVICT = 4 << 20 };
	strela_dev *dev = strela_dev_init(strela_minor(fd));
	strela_kernel kernel = strela_kernel_alloc(dev);
	strela_buffer bufs[BUFS];
	static strela_word shadow[BUFS][MAX_WORDS];
	volatile unsigned char *evict = malloc(EVICT);
	strela_word gen = 1;
	bool ok = true;

	strela_kernel_set(dev, kernel, bypass_kernel_bitstream);
	for (int i = 0; i < BUFS; i++) {
		bufs[i] = strela_buffer_alloc(dev, (1 + i % 4) * LIB_SYNC_WORDS);
		if (!strela_dev_ok(dev))
			break;
		for (size_t w = 0; w < bufs[i].size_words; w++)
			shadow[i][w] = strela_buffer_to_ptr(dev, bufs[i])[w] = gen++;
	}
	CHECK(evict && strela_dev_ok(dev), "initialization failed");

	for (int r = 0; ok && evict && strela_dev_ok(dev) && r < ROUNDS; r++) {
		int in = r % BUFS, out = (r * 7 + 3) % BUFS, re = (r * 5 + 11) % BUFS;
		size_t n;

		if (out == in)
			out = (out + 1) % BUFS;
		n = bufs[in].size_words < bufs[out].size_words
			? bufs[in].size_words : bufs[out].size_words;

		/* The CPU rewrites the input; both ends are flushed. */
		for (size_t w = 0; w < bufs[in].size_words; w++)
			shadow[in][w] = strela_buffer_to_ptr(dev, bufs[in])[w] = gen++;
		strela_buffer_flush(dev, bufs[in], 0, bufs[in].size_words);
		strela_buffer_flush(dev, bufs[out], 0, bufs[out].size_words);

		strela_conf conf = {
			.inp0_offset = bufs[in].offset_words_from_base, .inp0_count = n, .inp0_stride = 1,
			.out0_offset = bufs[out].offset_words_from_base, .out0_count = n,
		};
		ok = lib_run(dev, kernel, &conf) == STRELA_JOB_OK;
		CHECK(ok, "round %d: the job did not complete", r);
		strela_buffer_inval(dev, bufs[out], 0, bufs[out].size_words);
		memcpy(shadow[out], shadow[in], n * sizeof(strela_word));

		/* Allocator traffic next to live buffers: headers and free-list
		 * nodes are written, and stay dirty in the cache. */
		if (re != in && re != out) {
			strela_buffer_free(dev, bufs[re]);
			bufs[re] = strela_buffer_alloc(dev, (1 + (r + re) % 4) * LIB_SYNC_WORDS);
			if (!strela_dev_ok(dev))
				break;
			for (size_t w = 0; w < bufs[re].size_words; w++)
				shadow[re][w] = strela_buffer_to_ptr(dev, bufs[re])[w] = gen++;
		}

		/* Push everything out of the caches, so the next read comes from
		 * memory. */
		for (size_t i = 0; i < EVICT; i += 32)
			evict[i]++;

		for (int i = 0; ok && i < BUFS; i++) {
			strela_word *ptr = strela_buffer_to_ptr(dev, bufs[i]);
			strela_buffer seen = strela_buffer_from_ptr(dev, ptr);

			ok = seen.size_words == bufs[i].size_words;
			CHECK(ok, "round %d: the header of buffer %d says %zu words, not %zu",
			      r, i, seen.size_words, bufs[i].size_words);
			for (size_t w = 0; ok && w < bufs[i].size_words; w++) {
				ok = ptr[w] == shadow[i][w];
				CHECK(ok, "round %d (in %d, out %d, realloc %d): buffer %d word %zu is 0x%x, expected 0x%x",
				      r, in, out, re, i, w, ptr[w], shadow[i][w]);
			}
		}
	}
	CHECK(strela_dev_ok(dev), "the library failed: %d", strela_dev_get_err(dev).errnum);

	free((void *)evict);
	strela_dev_deinit(dev);
}

static void test_lib_partial_relu(int fd)
{
	strela_dev *dev = strela_dev_init(strela_minor(fd));
	size_t len = 10;
	size_t alloc_len = LIB_SYNC_WORDS;

	strela_kernel kernel = strela_kernel_alloc(dev);
	strela_kernel_set(dev, kernel, relu_kernel_bitstream);
	// STRELA can do in-place updates.
	strela_buffer input_output = strela_buffer_alloc(dev, alloc_len);
	strela_word *output_ref = malloc(sizeof *output_ref * len);

	CHECK(output_ref && strela_dev_ok(dev), "initialization failed");

	if (output_ref && strela_dev_ok(dev)) {
		strela_word *input_output_ptr = strela_buffer_to_ptr(dev, input_output);
		for (size_t i = 0; i < len; i++) {
			input_output_ptr[i] = i%2 == 0 ? 1 : -1;
			output_ref[i] = max(0, input_output_ptr[i]);
		}
		// printf("Before relu kernel:\n");
		// inspect_mem("input_output", strela_buffer_to_ptr(dev, input_output), len);
		// inspect_mem("output_ref", output_ref, len);
	}


	size_t len1 = len/2;
	size_t len2 = len1 + len%2;
	(void) len2;

	strela_conf conf = {
	#if 0
		.inp0_offset = input_output.offset_words_from_base + len1*0, .inp0_count = len1, .inp0_stride = 1,
		.inp3_offset = input_output.offset_words_from_base + len1*1, .inp3_count = len2, .inp3_stride = 1,

		.out0_offset = input_output.offset_words_from_base + len1*0, .out0_count = len1,
		.out3_offset = input_output.offset_words_from_base + len1*1, .out3_count = len2,
	#else
		.inp0_offset = input_output.offset_words_from_base, .inp0_count = len, .inp0_stride = 1,
		.out0_offset = input_output.offset_words_from_base, .out0_count = len,
	#endif
	};

	strela_buffer_flush(dev, input_output, 0, len);
	CHECK(lib_run(dev, kernel, &conf) == STRELA_JOB_OK, "the job did not complete");
	strela_buffer_inval(dev, input_output, 0, alloc_len);

	CHECK(output_ref && strela_dev_ok(dev),
		"Could not execute relu because: %d\n", strela_dev_get_err(dev).errnum);

	if (output_ref && strela_dev_ok(dev)) {
		printf("Results of relu kernel:\n");
		// inspect_mem("input_output", strela_buffer_to_ptr(dev, input_output), len);
		// inspect_mem("output_ref", output_ref, len);
		CHECK(memcmp(strela_buffer_to_ptr(dev, input_output), output_ref, sizeof (strela_word) * len) == 0,
			"relu made mistakes");
	}

	strela_buffer_free(dev, input_output);
	strela_kernel_free(dev, kernel);
	strela_dev_reset_err(dev);
	strela_buffer_free_all(dev);
	strela_kernel_free_all(dev);
}

/* An input column takes one word in every `stride`. A stride of 0 never
 * advances, so the first word is delivered `count` times: measured on the
 * board, and what the simulator copies too (DESIGN.md H11). */
static void test_input_stride(int fd)
{
	enum { N = 8, WORDS = 2 * N, BYTES = WORDS * STRELA_WORD_SIZE };
	static const __u32 strides[] = { 2, 0 };
	__u32 config, unused_in, unused_out, in, out;
	__u32 *in_ptr, *out_ptr;

	CHECK(make_buffers(fd, &config, &unused_in, &unused_out) == 0,
	      "gem_new failed: %s", strerror(errno));
	if (gem_new_mapped(fd, BYTES, &in, (void **)&in_ptr) ||
	    gem_new_mapped(fd, BYTES, &out, (void **)&out_ptr)) {
		CHECK(false, "buffer setup failed: %s", strerror(errno));
		return;
	}

	for (size_t s = 0; s < ARRAY_SIZE(strides); s++) {
		__u32 stride = strides[s];
		__u32 sync = syncobj_new(fd);
		struct drm_strela_submit args = {
			.config = { .handle = config, .count = 80 },
			.inputs[0] = { .handle = in, .count = N, .stride = stride },
			.outputs[0] = { .handle = out, .count = N },
			.out_syncobj = sync,
		};

		CHECK(sync != 0, "syncobj_new failed");

		CHECK(gem_sync(fd, in, DRM_STRELA_SYNC_PREP | DRM_STRELA_SYNC_WRITE, 0, BYTES) == 0 &&
		      gem_sync(fd, out, DRM_STRELA_SYNC_PREP | DRM_STRELA_SYNC_WRITE, 0, BYTES) == 0,
		      "sync failed: %s", strerror(errno));
		for (int i = 0; i < WORDS; i++) {
			in_ptr[i] = 0xa000u + i;
			out_ptr[i] = 0xdeadbeefu;
		}
		CHECK(gem_sync(fd, in, DRM_STRELA_SYNC_FINI | DRM_STRELA_SYNC_WRITE, 0, BYTES) == 0 &&
		      gem_sync(fd, out, DRM_STRELA_SYNC_FINI | DRM_STRELA_SYNC_WRITE, 0, BYTES) == 0,
		      "sync failed: %s", strerror(errno));

		CHECK(strela_submit(fd, &args) == 0,
		      "stride %u: submit failed: %s", stride, strerror(errno));
		CHECK(syncobj_wait(fd, sync, 4000), "stride %u: fence never signalled", stride);
		CHECK(syncobj_status(fd, sync) > 0, "stride %u: the job reported an error", stride);
		syncobj_put(fd, sync);

		CHECK(gem_sync(fd, out, DRM_STRELA_SYNC_PREP | DRM_STRELA_SYNC_READ, 0, BYTES) == 0,
		      "sync failed: %s", strerror(errno));
		for (int i = 0; i < N; i++)
			CHECK(out_ptr[i] == 0xa000u + i * stride,
			      "stride %u: word %d is 0x%08x, expected 0x%08x",
			      stride, i, out_ptr[i], 0xa000u + i * stride);
		/* Nothing past the count is written. */
		for (int i = N; i < WORDS; i++)
			CHECK(out_ptr[i] == 0xdeadbeefu,
			      "stride %u: word %d past the count was written (0x%08x)",
			      stride, i, out_ptr[i]);
		CHECK(gem_sync(fd, out, DRM_STRELA_SYNC_FINI | DRM_STRELA_SYNC_READ, 0, BYTES) == 0,
		      "sync failed: %s", strerror(errno));
	}

	munmap(in_ptr, BYTES);
	munmap(out_ptr, BYTES);
}
/* A binding with no buffer is an error, not a way to say "unused": that is a
 * real handle with a count of 0. This one goes to the ioctl directly. */
static void test_zero_handle(int fd)
{
	__u32 config, in, out;
	struct drm_strela_submit args = { 0 };

	CHECK(make_buffers(fd, &config, &in, &out) == 0, "gem_new failed");
	args.out_syncobj = syncobj_new(fd);
	args.config = (struct drm_strela_binding){ .handle = config, .count = 80 };
	for (int i = 0; i < STRELA_NUM_IO_COLS; i++) {
		args.inputs[i] = (struct drm_strela_strided_binding){ .handle = in };
		args.outputs[i] = (struct drm_strela_binding){ .handle = out };
	}
	args.outputs[STRELA_NUM_IO_COLS - 1].handle = 0;

	CHECK(ioctl(fd, DRM_IOCTL_STRELA_SUBMIT, &args) < 0,
	      "submit with a zero handle succeeded");
	CHECK(errno == ENOENT, "unexpected errno %d (%s)", errno, strerror(errno));
	syncobj_put(fd, args.out_syncobj);
}

/* With a count of 0 the stride of a binding is not looked at. */
static void test_idle_binding(int fd)
{
	__u32 config, in, out;
	struct drm_strela_submit args = { 0 };

	CHECK(make_buffers(fd, &config, &in, &out) == 0, "gem_new failed");
	args.out_syncobj = syncobj_new(fd);
	args.config = (struct drm_strela_binding){ .handle = config, .count = 80 };
	args.inputs[0] = (struct drm_strela_strided_binding){ .handle = in, .count = 8, .stride = 1 };
	args.outputs[0] = (struct drm_strela_binding){ .handle = out, .count = 8 };
	for (int i = 1; i < STRELA_NUM_IO_COLS; i++) {
		args.inputs[i] = (struct drm_strela_strided_binding){
			.handle = in, .stride = ~0u };
		args.outputs[i] = (struct drm_strela_binding){ .handle = out };
	}

	CHECK(ioctl(fd, DRM_IOCTL_STRELA_SUBMIT, &args) == 0,
	      "submit failed: %s", strerror(errno));
	CHECK(syncobj_wait(fd, args.out_syncobj, 4000), "fence never signalled");
	CHECK(syncobj_status(fd, args.out_syncobj) > 0, "the job reported an error");
	syncobj_put(fd, args.out_syncobj);
}

/* The CGRA finishes a job when every output has received its count; what the
 * inputs do does not matter. An output asked for more words than its input
 * sends therefore never completes and the job is cancelled by the timeout
 * (DESIGN.md H13). The device must be usable afterwards. */
static void test_starved_output(int fd)
{
	__u32 config, in, out, sync;
	struct drm_strela_submit args = { 0 };

	CHECK(make_buffers(fd, &config, &in, &out) == 0, "gem_new failed");
	args.out_syncobj = syncobj_new(fd);
	args.config = (struct drm_strela_binding){ .handle = config, .count = 80 };
	args.inputs[0] = (struct drm_strela_strided_binding){ .handle = in, .count = 8, .stride = 1 };
	args.outputs[0] = (struct drm_strela_binding){ .handle = out, .count = 16 };

	CHECK(strela_submit(fd, &args) == 0, "submit failed: %s", strerror(errno));
	CHECK(syncobj_wait(fd, args.out_syncobj, 4000), "fence never signalled");
	CHECK(syncobj_status(fd, args.out_syncobj) < 0,
	      "a job whose output is starved completed");
	syncobj_put(fd, args.out_syncobj);

	sync = submit(fd, config, in, out);
	CHECK(sync != 0, "submit after the timeout failed: %s", strerror(errno));
	if (sync) {
		CHECK(syncobj_wait(fd, sync, 4000), "device did not recover");
		CHECK(syncobj_status(fd, sync) > 0, "the next job reported an error");
		syncobj_put(fd, sync);
	}
}


static void test_lib_job_resource_exhaustion(int fd) {
	strela_dev *dev = strela_dev_init(strela_minor(fd));

	strela_kernel kernel = strela_kernel_alloc(dev);
	strela_kernel_set(dev, kernel, bypass_kernel_bitstream);

	strela_conf conf = {0};

	for (int i = 0; i < 200; i++) {
		strela_job job = strela_job_config(dev, kernel, &conf);
		CHECK(job.valid, "job not valid");
		strela_job_free(dev, job);
	}

	// This should be a NOP at this point.
	strela_job_free_all(dev);

	{
		strela_job job = {0};
		for (int i = 0; i < 200; i++) {
			job = strela_job_config(dev, kernel, &conf);
			(void) job;
		}
		CHECK(!job.valid, "job shold not be valid");
	}

	/* We purposefully don't clean the jobs and leave them unconfigured
	 * strela_dev_init should clean jobs. */
	dev = strela_dev_init(strela_minor(fd));

	{
		/* Things before device initialization are invalidated. */
		strela_kernel kernel = strela_kernel_alloc(dev);
		strela_kernel_set(dev, kernel, bypass_kernel_bitstream);

		strela_job job = strela_job_config(dev, kernel, &conf);
		CHECK(job.valid, "job not valid");
		strela_job_free(dev, job);
	}
}

static void
test_lib_job_submit_and_wait(int fd) {
	strela_dev *dev = strela_dev_init(strela_minor(fd));

	strela_kernel kernel = strela_kernel_alloc(dev);
	strela_kernel_set(dev, kernel, bypass_kernel_bitstream);

	strela_conf conf = {0};

	for (int i = 0; i < 10; i++) {
		strela_job job = strela_job_config(dev, kernel, &conf);
		CHECK(job.valid, "job not valid");
		/* A job can run again once it is done, but not while it runs. */
		for (int run = 0; run < 3; run++) {
			strela_job_submit(dev, job);
			CHECK(strela_dev_ok(dev), "could not submit job (run %d)", run);
			strela_job_submit(dev, job);
			CHECK(!strela_dev_ok(dev), "a running job was submitted again");
			strela_dev_reset_err(dev);
			CHECK(strela_job_wait(dev, job, 2000), "job did not finish (run %d)", run);
			CHECK(strela_job_poll(dev, job) == STRELA_JOB_OK, "job failed (run %d)", run);
		}
		strela_job_free(dev, job);
	}

	strela_job jobs[10] = {0};
	for (int i = 0; i < 10; i++) {
		jobs[i] = strela_job_config(dev, kernel, &conf);
		CHECK(strela_dev_ok(dev), "could not config job %d", i);
	}
	for (int i = 0; i < 10; i++) {
		strela_job_submit(dev, jobs[i]);
		CHECK(strela_dev_ok(dev), "could not submit job %d", i);
	}
	for (int i = 0; i < 10; i++) {
		bool done = strela_job_wait(dev, jobs[i], 2000);
		CHECK(done, "job %d did not finish", i);
	}
}

/* Freeing a kernel never fails, whatever jobs still name it. One in the driver
 * is waited for, and every one is orphaned: it refuses to be submitted, first
 * time or again, since by then the kernel's slot may hold another kernel. */
static void
test_lib_kernel_free_with_jobs(int fd) {
	strela_dev *dev = strela_dev_init(strela_minor(fd));
	strela_conf conf = {0};
	strela_kernel kernel = strela_kernel_alloc(dev);
	strela_kernel reused;
	strela_job job;

	strela_kernel_set(dev, kernel, bypass_kernel_bitstream);
	CHECK(strela_dev_ok(dev), "initialization failed");

	/* Configured: orphaned, and still so once the slot holds a new kernel. */
	job = strela_job_config(dev, kernel, &conf);
	strela_kernel_free(dev, kernel);
	CHECK(strela_dev_ok(dev), "freeing a kernel that a configured job names failed");
	reused = strela_kernel_alloc(dev);
	CHECK(reused.handle == kernel.handle, "the kernel's slot was not reused");
	strela_kernel_set(dev, reused, bypass_kernel_bitstream);
	strela_job_submit(dev, job);
	CHECK(strela_dev_get_err(dev).errnum == -STRELA_ERR_BAD_ARG,
	      "a job whose kernel was freed was submitted");
	strela_dev_reset_err(dev);
	strela_job_free(dev, job);
	CHECK(strela_dev_ok(dev), "an orphaned job could not be freed");

	/* Orphaning belongs to the job: a new one on the reused slot runs. */
	CHECK(lib_run(dev, reused, &conf) == STRELA_JOB_OK,
	      "a job on the reused kernel did not complete");

	/* Submitted: the free returns once the job is out of the driver, and the
	 * job keeps its result but does not run again. */
	job = strela_job_config(dev, reused, &conf);
	strela_job_submit(dev, job);
	strela_kernel_free(dev, reused);
	CHECK(strela_dev_ok(dev), "freeing a kernel that a submitted job names failed");
	CHECK(strela_job_poll(dev, job) == STRELA_JOB_OK,
	      "the job was not finished, or lost its result, when its kernel was freed");
	strela_job_submit(dev, job);
	CHECK(strela_dev_get_err(dev).errnum == -STRELA_ERR_BAD_ARG,
	      "a job whose kernel was freed while it ran was submitted again");
	strela_dev_reset_err(dev);
	strela_job_free(dev, job);

	/* Done: does not run again once its kernel is freed. */
	kernel = strela_kernel_alloc(dev);
	strela_kernel_set(dev, kernel, bypass_kernel_bitstream);
	job = strela_job_config(dev, kernel, &conf);
	strela_job_submit(dev, job);
	CHECK(strela_job_wait(dev, job, 2000), "the job did not finish");
	strela_kernel_free(dev, kernel);
	strela_job_submit(dev, job);
	CHECK(strela_dev_get_err(dev).errnum == -STRELA_ERR_BAD_ARG,
	      "a finished job whose kernel was freed was submitted again");
	strela_dev_reset_err(dev);
	strela_job_free(dev, job);

	/* Freeing every kernel orphans too. */
	kernel = strela_kernel_alloc(dev);
	strela_kernel_set(dev, kernel, bypass_kernel_bitstream);
	job = strela_job_config(dev, kernel, &conf);
	strela_kernel_free_all(dev);
	strela_job_submit(dev, job);
	CHECK(strela_dev_get_err(dev).errnum == -STRELA_ERR_BAD_ARG,
	      "a job was submitted after freeing every kernel");
	strela_dev_reset_err(dev);
	strela_job_free(dev, job);
	CHECK(strela_dev_ok(dev), "the library failed: %d", strela_dev_get_err(dev).errnum);
}

/* Freeing a kernel never fails: an invalid handle and a second free of the same
 * kernel are ignored, rather than put its slot in the pool twice. Every other
 * use of a freed handle is refused. */
static void
test_lib_kernel_double_free(int fd) {
	strela_dev *dev = strela_dev_init(strela_minor(fd));
	strela_kernel kernel = strela_kernel_alloc(dev);
	strela_kernel invalid, a, b;
	strela_conf conf = {0};
	strela_job job;

	CHECK(strela_dev_ok(dev), "initialization failed");
	memset(&invalid, 0, sizeof invalid);
	strela_kernel_free(dev, invalid);
	CHECK(strela_dev_ok(dev), "freeing an invalid kernel failed");

	strela_kernel_free(dev, kernel);
	strela_kernel_set(dev, kernel, bypass_kernel_bitstream);
	CHECK(strela_dev_get_err(dev).errnum == -STRELA_ERR_BAD_ARG,
	      "a freed kernel was written");
	strela_dev_reset_err(dev);
	job = strela_job_config(dev, kernel, &conf);
	CHECK(!job.valid && strela_dev_get_err(dev).errnum == -STRELA_ERR_BAD_ARG,
	      "a job was configured with a freed kernel");
	strela_dev_reset_err(dev);

	/* A slot in the pool twice would be handed out to both of the next two
	 * allocations. */
	strela_kernel_free(dev, kernel);
	CHECK(strela_dev_ok(dev), "a double free failed");
	a = strela_kernel_alloc(dev);
	b = strela_kernel_alloc(dev);
	CHECK(strela_dev_ok(dev), "allocating after a double free failed");
	CHECK(a.handle != b.handle, "a double free handed out kernel %u twice", a.handle);

	strela_kernel_free_all(dev);
}

/* ------------------------------------------------------------------------- */

/* The allocator suite's random sequence: from the clock, unless given after the
 * suite name. A failure is reproducible only with its seed, so it is printed,
 * and `test_strela2 allocator <seed>` replays it. */
static unsigned allocator_seed;

/* Sizes from a few bytes to 1/64 of the arena, so the list fragments. */
static size_t random_allocation_size(size_t arena)
{
	int r = rand() % 100;

	if (r < 15)
		return rand() % 16 + 1;
	if (r < 80)
		return rand() % 2048 + 17;
	return rand() % (arena / 64) + 2065;
}

/* Random allocations and frees, with libstrela's first-fit policy, until the
 * arena runs out and well after. Each allocation is painted with its own byte
 * and checked when freed, so two that overlap show as a wrong byte. Alignments
 * run from below the allocator's minimum up to a page: 64 is the one libstrela
 * asks for, a cache line, so that syncing one buffer never touches another.
 * Freeing everything must coalesce the list back into the block it started
 * as. */
static void test_free_list_torture(int fd)
{
	enum { ARENA = 4 << 20, MAX_LIVE = 1000, ITERATIONS = 100000 };
	static const size_t alignments[] = { 8, 16, 64, 4096 };
	static struct {
		unsigned char *ptr;
		size_t size;
		unsigned char pattern;
	} live[MAX_LIVE];
	unsigned char *arena = malloc(ARENA);
	int count = 0;
	Free_List fl = { 0 };

	(void)fd;
	if (!arena) {
		CHECK(false, "no memory for the arena");
		return;
	}
	ksft_print_msg("seed %u\n", allocator_seed);
	srand(allocator_seed);
	free_list_init(&fl, arena, ARENA);
	fl.policy = Placement_Policy_Find_First;

	for (int i = 0; i < ITERATIONS && !failures; i++) {
		if (count == 0 || (count < MAX_LIVE && rand() % 2)) {
			size_t size = random_allocation_size(ARENA);
			size_t align = alignments[rand() % ARRAY_SIZE(alignments)];
			unsigned char *ptr = free_list_alloc(&fl, size, align);

			/* Full: the frees will make room. */
			if (!ptr)
				continue;
			CHECK((uintptr_t)ptr % align == 0,
			      "%zu bytes at %p are not %zu-byte aligned",
			      size, (void *)ptr, align);
			live[count].ptr = ptr;
			live[count].size = size;
			live[count].pattern = rand() & 0xFF;
			memset(ptr, live[count].pattern, size);
			count++;
		} else {
			int j = rand() % count;

			for (size_t k = 0; k < live[j].size; k++) {
				if (live[j].ptr[k] != live[j].pattern) {
					CHECK(false,
					      "byte %zu of the %zu at %p is 0x%02x, not 0x%02x",
					      k, live[j].size, (void *)live[j].ptr,
					      live[j].ptr[k], live[j].pattern);
					break;
				}
			}
			free_list_free(&fl, live[j].ptr);
			live[j] = live[--count];
		}
	}
	while (count)
		free_list_free(&fl, live[--count].ptr);

	CHECK(fl.used == 0, "%zu bytes in use after freeing everything", fl.used);
	CHECK(fl.head && !fl.head->next && fl.head->block_size == fl.size,
	      "the free list did not coalesce back into one block");
	free(arena);
}

struct test {
	const char *name;
	void (*fn)(int fd);
};

/* Each suite needs the module loaded with different parameters, and parameters
 * are fixed at load time, so the harness (tests/qemu_init.c) reloads the module
 * between suites and passes the suite name here. */
static const struct test core_tests[] = {
	{ "single job completes", test_single_job },
	{ "a job copies its enabled columns", test_data_is_copied },
	{ "input stride selects words, 0 repeats the first", test_input_stride },
	{ "gem sync checks its arguments", test_gem_sync_args },
	{ "jobs complete in order", test_fifo_order },
	{ "buffers outlive their handles", test_buffers_outlive_handles },
	{ "bad handle is rejected cleanly", test_bad_handle },
	{ "a zero handle is rejected", test_zero_handle },
	{ "an idle binding ignores its stride", test_idle_binding },
	{ "a starved output times out", test_starved_output },
	{ "two processes share a device", test_two_processes },
	{ "jobs chained by fences run in order", test_fence_chain },
	{ "the CPU's cache does not overwrite device output",
	  test_cache_flood_keeps_output },
};

/* Needs slow jobs and shallow queues. */
static const struct test queue_tests[] = {
	{ "submit is asynchronous", test_submit_is_async },
	{ "devices are independent", test_devices_are_independent },
	{ "job waits for an in-fence", test_in_fence },
	{ "bad in-fence is rejected", test_in_fence_bad_handle },
	{ "work left in flight at unload", test_leave_work_queued },
};

/* Needs jobs longer than the driver's timeout. */
static const struct test timeout_tests[] = {
	{ "job timeout is survivable", test_timeout },
};

static const struct test library_tests[] = {
	{ "basic functionality", test_lib_basic },
	{ "all devices open at once", test_lib_all_devices_at_once },
	{ "memory can be exhausted",  test_lib_allocator_exhaustion },
	{ "freeing all kernels frees each once",  test_lib_kernel_free_all },
	{ "four way bypass",  test_lib_bypass },
	{ "syncs leave neighbours and headers alone",  test_lib_sync_stress },
	{ "basic job system resource exhaustion" , test_lib_job_resource_exhaustion },
	{ "submit and wait for some jobs", test_lib_job_submit_and_wait },
	{ "freeing a kernel waits for or orphans its jobs", test_lib_kernel_free_with_jobs },
	{ "a kernel is freed once", test_lib_kernel_double_free },
	// { "test partial relu",  test_lib_partial_relu },
};

/* libstrela's allocator alone: it needs no device, but runs under every
 * architecture the harness emulates. */
static const struct test allocator_tests[] = {
	{ "free list torture", test_free_list_torture },
};

static const struct {
	const char *name;
	const struct test *tests;
	size_t count;
} suites[] = {
	{ "core", core_tests, ARRAY_SIZE(core_tests) },
	{ "queue", queue_tests, ARRAY_SIZE(queue_tests) },
	{ "timeout", timeout_tests, ARRAY_SIZE(timeout_tests) },
	{ "library", library_tests, ARRAY_SIZE(library_tests) },
	{ "allocator", allocator_tests, ARRAY_SIZE(allocator_tests) },
};

/*   test_strela2 [suite] [seed]
 *
 * The seed is for the allocator suite. */
int main(int argc, char **argv)
{
	const char *wanted = argc > 1 ? argv[1] : "core";
	const struct test *tests = NULL;
	size_t count = 0;
	int fd;

	for (size_t i = 0; i < ARRAY_SIZE(suites); i++) {
		if (strcmp(suites[i].name, wanted) == 0) {
			tests = suites[i].tests;
			count = suites[i].count;
			break;
		}
	}

	if (!tests) {
		fprintf(stderr, "unknown suite '%s'\n", wanted);
		return 2;
	}
	if (argc > 2) {
		allocator_seed = (unsigned)strtoul(argv[2], NULL, 0);
	} else {
		/* The seconds alone would barely change under QEMU: with no RTC
		 * the clock starts at boot. */
		struct timespec ts;

		clock_gettime(CLOCK_REALTIME, &ts);
		allocator_seed = (unsigned)(ts.tv_sec ^ ts.tv_nsec);
	}

	fd = strela_open(0);

	ksft_print_header();
	ksft_set_plan(count);

	if (fd < 0) {
		ksft_exit_skip("no STRELA device found; is the module loaded?\n");
		return 1;
	}

	for (size_t i = 0; i < count; i++) {
		unsigned int before = ksft_test_num();

		failures = 0;
		tests[i].fn(fd);

		/* A test that reported its own result (a skip) is left alone. */
		if (ksft_test_num() != before)
			continue;

		if (failures)
			ksft_test_result_fail("%s\n", tests[i].name);
		else
			ksft_test_result_pass("%s\n", tests[i].name);
	}

	close(fd);
	ksft_finished();
}
