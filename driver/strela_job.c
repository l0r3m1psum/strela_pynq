// SPDX-License-Identifier: GPL-2.0
/* Jobs: validating a submit, handing it to the scheduler, and reporting back.
 *
 * drm_sched owns the queue, the ordering, the timeout and the job lifetime.
 * What is left here is starting a job on the hardware, moving it from one run
 * to the next, and saying when it is done. */

#include <linux/dma-fence.h>
#include <linux/file.h>
#include <linux/ktime.h>
#include <linux/overflow.h>
#include <linux/slab.h>
#include <linux/sync_file.h>
#include <linux/uaccess.h>
#include <linux/xarray.h>

#include <drm/drm_file.h>
#include <drm/drm_gem.h>
#include <drm/drm_gem_dma_helper.h>
#include <drm/drm_print.h>
#include <drm/gpu_scheduler.h>

#include "strela_core.h"
#include "strela_device.h"
#include "strela_drm.h"
#include "strela_drv.h"
#include "strela_job.h"
#include "strela_registers.h"

#define CREATE_TRACE_POINTS
#include "strela_trace.h"

/* The size register packs stride and total byte count into 16 bits each
 * (STRELA_MKINPSIZE), so no column can move 64 KiB or more in one job.
 * TODO: confirm against the RTL; the old driver never checked this. */
#define STRELA_MAX_COLUMN_BYTES 0xFFFFu

static void strela_job_put_bindings(struct strela_job *job)
{
	struct drm_gem_object *obj;
	unsigned long handle;

	xa_for_each(&job->bos, handle, obj) {
		drm_gem_object_put(obj);
	}
	xa_destroy(&job->bos);
	kvfree(job->runs);
}

/* Called by whichever backend finished a phase: the interrupt handler for real
 * hardware, strela_sim_work() for a simulated one. */
void strela_job_phase_done(struct strela_device *sdev,
				  enum strela_job_phase finished_phase)
{
	struct strela_job *job;
	unsigned long flags;

	spin_lock_irqsave(&sdev->lock, flags);

	if (!sdev->active || sdev->active->phase != finished_phase) {
		/* Spurious or late completion. */
		spin_unlock_irqrestore(&sdev->lock, flags);
		return;
	}

	job = sdev->active;

	switch (finished_phase) {
	case STRELA_JOB_PHASE_CONFIG:
		/* The CGRA is configured over the data lines, so the state has
		 * to be cleared before execution starts. */
		job->phase = STRELA_JOB_PHASE_EXEC;
		strela_hw_start(sdev, STRELA_JOB_PHASE_EXEC);
		break;
	case STRELA_JOB_PHASE_EXEC:
		if (job->traced)
			strela_hw_add_exec_counters(sdev, job);

		/* The configuration is still loaded: only the columns change
		 * from one run to the next. */
		if (job->run + 1 < job->run_count) {
			WRITE_ONCE(job->run, job->run + 1);
			/* This starts the next "run" with a different DMA configuration.
			 * This will then will make another interrupt fire; it is a bit like
			 * setting a timer that calls us again. */
			strela_hw_program_run(sdev, &job->runs[job->run]);
			strela_hw_start(sdev, STRELA_JOB_PHASE_EXEC);
			break;
		}

		/* TODO: post-sync (invalidate) the ranges the job wrote before
		 * telling anyone it is finished.
		 *
		 * Signalled with the lock still held (it is the fence's lock
		 * too), so whoever takes it next cannot find this job half
		 * finished. */
		if (job->traced) {
			u64 elapsed = ktime_get_ns() - job->started_ns;
			trace_strela_job_done(job, elapsed);
		}
		dma_fence_signal_locked(job->hw_fence);
		sdev->active = NULL;
		break;
	}

	spin_unlock_irqrestore(&sdev->lock, flags);
}

static const char *strela_fence_driver_name(struct dma_fence *fence)
{
	return "strela";
}

static const char *strela_fence_timeline_name(struct dma_fence *fence)
{
	return "strela-hw";
}

static const struct dma_fence_ops strela_fence_ops = {
	.get_driver_name = strela_fence_driver_name,
	.get_timeline_name = strela_fence_timeline_name,
};

static struct dma_fence *strela_run_job(struct drm_sched_job *base)
{
	struct strela_job *job = to_strela_job(base);
	struct strela_device *sdev = job->sdev;
	unsigned long flags;

	/* A job with no runs never touches the device: it is done as soon as
	 * its turn comes. It still waits for its turn, so its fence signals
	 * after every earlier job and after its in-fence, as any job's does. */
	if (!job->run_count) {
		dma_fence_signal(job->hw_fence);
		return dma_fence_get(job->hw_fence);
	}

	spin_lock_irqsave(&sdev->lock, flags);

	/* The scheduler must not hand us a second job while one is on the device. */
	drm_WARN_ON(&sdev->drm, sdev->active);

	job->phase = STRELA_JOB_PHASE_CONFIG;
	job->run = 0;
	job->traced = trace_strela_job_done_enabled();
	if (job->traced) {
		job->started_ns = ktime_get_ns();
		job->exec_cycles = 0;
		job->stall_cycles = 0;
	}
	sdev->active = job;

	/* TODO: pre-sync (flush) the ranges this job reads, so the compiler's
	 * stream.cmd.flush maps onto the job instead of a separate ioctl. */

	strela_hw_program_config(sdev, &job->config);
	strela_hw_program_run(sdev, &job->runs[0]);
	strela_hw_start(sdev, STRELA_JOB_PHASE_CONFIG);
	spin_unlock_irqrestore(&sdev->lock, flags);

	/* The scheduler holds this reference until the fence signals; free_job()
	 * drops ours. */
	return dma_fence_get(job->hw_fence);
}

/* Take whatever is on the device off it. The job itself is the caller's to
 * finish: nothing here signals a fence. */
static void strela_job_abort(struct strela_device *sdev)
{
	unsigned long flags;

	spin_lock_irqsave(&sdev->lock, flags);
	sdev->active = NULL;
	spin_unlock_irqrestore(&sdev->lock, flags);

	strela_hw_stop(sdev);
}

/* Stop, reset, start, in that order. drm_sched_stop() parks the scheduler and
 * drops the hung job's hardware fence; drm_sched_start() then finishes the job
 * with -ECANCELED and lets it be freed. */
static enum drm_gpu_sched_stat strela_timedout_job(struct drm_sched_job *base)
{
	struct strela_job *job = to_strela_job(base);
	struct strela_device *sdev = job->sdev;
	u32 run = READ_ONCE(job->run);

	/* A run finished since the last look: a long job, not a hung one.
	 * Put it back where drm_sched_job_timedout() took it from, and the
	 * timer is rearmed (as etnaviv_sched_timedout_job() does). */
	if (run != job->run_at_timeout) {
		job->run_at_timeout = run;
		spin_lock(&sdev->sched.job_list_lock);
		list_add(&base->list, &sdev->sched.pending_list);
		spin_unlock(&sdev->sched.job_list_lock);
		return DRM_GPU_SCHED_STAT_NOMINAL;
	}

	drm_err(&sdev->drm, "job %llu timed out in run %u of %u\n",
		job->hw_fence->seqno, run, job->run_count);

	drm_sched_stop(&sdev->sched, base);
	strela_job_abort(sdev);
	drm_sched_start(&sdev->sched);

	return DRM_GPU_SCHED_STAT_NOMINAL;
}

static void strela_free_job(struct drm_sched_job *base)
{
	struct strela_job *job = to_strela_job(base);

	drm_sched_job_cleanup(base);
	strela_job_put_bindings(job);
	dma_fence_put(job->hw_fence);
	kfree(job);
}

static const struct drm_sched_backend_ops strela_sched_ops = {
	.run_job = strela_run_job,
	.timedout_job = strela_timedout_job,
	.free_job = strela_free_job,
};

/* One run-queue and one credit: a single engine that runs jobs in order, one
 * at a time, because a single CTRL register cannot be pipelined. */
int strela_job_init(struct strela_device *sdev)
{
	return drm_sched_init(&sdev->sched, &strela_sched_ops,
			      /*submit_wq=*/NULL, /*num_rqs=*/1, /*credit_limit=*/1,
			      /*hang_limit=*/0,
			      msecs_to_jiffies(STRELA_JOB_TIMEOUT_MS),
			      /*timeout_wq=*/NULL, /*score=*/NULL,
			      "strela", sdev->drm.dev);
}

void strela_job_fini(struct strela_device *sdev)
{
	struct drm_sched_job *base, *tmp;

	/* A timeout handler that is still running ends by restarting the
	 * scheduler's work items, which would undo drm_sched_fini() stopping
	 * them and leave one to run on a torn-down scheduler. Let it finish. */
	cancel_delayed_work_sync(&sdev->sched.work_tdr);

	drm_sched_fini(&sdev->sched);
	strela_job_abort(sdev);

	/* drm_sched_fini() leaves the jobs that were started on its pending
	 * list: at most one unfinished, the rest waiting to be freed. Newer
	 * kernels hand them to a .cancel_job callback instead. */
	list_for_each_entry_safe(base, tmp, &sdev->sched.pending_list, list) {
		struct strela_job *job = to_strela_job(base);

		list_del_init(&base->list);
		if (!dma_fence_is_signaled(job->hw_fence)) {
			dma_fence_set_error(job->hw_fence, -ENODEV);
			dma_fence_signal(job->hw_fence);
		}
		strela_free_job(base);
	}
}

/* Does a binding fit its buffer and the hardware's registers?
 * Returns 0 or a negative errno.
 */
static int strela_binding_check(u64 obj_size,
				const struct drm_strela_strided_binding *b)
{
	u64 stride = max(b->stride, 1u);
	u64 span_bytes = (u64)b->count * stride * STRELA_WORD_SIZE;
	u64 end = (u64)b->offset * STRELA_WORD_SIZE + span_bytes;

	/* The size register packs the stride in the high half and the total
	 * byte count in the low half (STRELA_MKINPSIZE), so anything from
	 * 64 KiB upwards would silently corrupt the stride field. */
	if (span_bytes > STRELA_MAX_COLUMN_BYTES)
		return -EINVAL;
	/* The hardware ignores the stride of a column that moves nothing. */
	if (b->count && stride * STRELA_WORD_SIZE > STRELA_MAX_COLUMN_BYTES)
		return -EINVAL;

	/* TODO(Diego): I guess here we could add support for any offset when
	 * count is null. */
	if (end > obj_size)
		return -EINVAL;

	return 0;
}

/* The buffer object a handle names. The job takes one reference per distinct
 * object, released when the job is freed: that is what stops a buffer from
 * going away under a queued job. A batch names the same few objects in every
 * run, so each is looked up once. */
static struct drm_gem_object *strela_job_bo(struct strela_job *job,
					    struct drm_file *file_priv,
					    u32 handle)
{
	struct drm_gem_object *obj = xa_load(&job->bos, handle);
	int ret;

	if (obj)
		return obj;

	obj = drm_gem_object_lookup(file_priv, handle);
	if (!obj)
		return ERR_PTR(-ENOENT);

	ret = xa_err(xa_store(&job->bos, handle, obj, GFP_KERNEL));
	if (ret) {
		drm_gem_object_put(obj);
		return ERR_PTR(ret);
	}
	return obj;
}

/* Resolve one binding against its buffer.
 *
 * Every binding names a buffer, a column that moves nothing included: that one
 * has a count of 0. The address registers therefore only ever hold addresses
 * the client owns. */
static int strela_strided_binding_get(struct strela_job *job,
				      struct drm_file *file_priv,
				      const struct drm_strela_strided_binding *src,
				      struct strela_binding *dst)
{
	struct drm_gem_object *obj;
	int ret;

	obj = strela_job_bo(job, file_priv, src->handle);
	if (IS_ERR(obj))
		return PTR_ERR(obj);

	ret = strela_binding_check(obj->size, src);
	if (ret)
		return ret;

	dst->obj = obj;
	dst->offset = src->offset;
	dst->count = src->count;
	return 0;
}

/* The config and the outputs have no stride: they are contiguous words. */
static int strela_binding_get(struct strela_job *job,
			      struct drm_file *file_priv,
			      const struct drm_strela_binding *src,
			      struct strela_binding *dst)
{
	struct drm_strela_strided_binding strided = {
		src->handle, src->offset, src->count, 1
	};

	return strela_strided_binding_get(job, file_priv, &strided, dst);
}

/* Resolve the config and every run. One bad binding rejects the whole job. */
static int strela_job_get_bindings(struct strela_job *job,
				   struct drm_file *file_priv,
				   const struct drm_strela_binding *config,
				   const struct drm_strela_run *src_runs,
				   u32 run_count)
{
	u32 r;
	int i, ret;

	ret = strela_binding_get(job, file_priv, config, &job->config);
	if (ret)
		return ret;

	job->runs = kvcalloc(run_count, sizeof(*job->runs), GFP_KERNEL);
	if (!job->runs)
		return -ENOMEM;
	job->run_count = run_count;

	for (r = 0; r < run_count; r++) {
		const struct drm_strela_run *src = &src_runs[r];
		struct strela_run *dst = &job->runs[r];

		for (i = 0; i < STRELA_NUM_IO_COLS; i++) {
			ret = strela_strided_binding_get(job, file_priv,
							 &src->inputs[i],
							 &dst->inputs[i]);
			if (ret)
				return ret;
			dst->input_strides[i] = src->inputs[i].stride;

			ret = strela_binding_get(job, file_priv,
						 &src->outputs[i],
						 &dst->outputs[i]);
			if (ret)
				return ret;
		}
	}

	return 0;
}

int strela_submit_ioctl(struct drm_device *drm, void *data,
			       struct drm_file *file_priv)
{
	struct strela_device *sdev = to_strela_device(drm);
	struct strela_file_priv *priv = to_strela_file_priv(file_priv);
	struct drm_strela_submit *args = data;
	struct drm_strela_run *src_runs;
	struct sync_file *sync_file;
	struct dma_fence *finished;
	struct strela_job *job;
	int out_fence_fd;
	int ret;
	unsigned long flags;

	/* Every error returns -1, also the ones before the fd is reserved. */
	args->out_fence_fd = -1;
	/* No runs is a job too (see strela_run_job()). The allocations below
	 * then return ZERO_SIZE_PTR, which kvfree() takes. */
	if (args->run_count > DRM_STRELA_MAX_RUNS)
		return -EINVAL;

	src_runs = kvmalloc_array(args->run_count, sizeof(*src_runs), GFP_KERNEL);
	if (!src_runs)
		return -ENOMEM;
	if (copy_from_user(src_runs, u64_to_user_ptr(args->runs),
			   array_size(args->run_count, sizeof(*src_runs)))) {
		ret = -EFAULT;
		goto out;
	}

	job = kzalloc(sizeof(*job), GFP_KERNEL);
	if (!job) {
		ret = -ENOMEM;
		goto out;
	}
	job->sdev = sdev;
	xa_init(&job->bos);

	ret = strela_job_get_bindings(job, file_priv, &args->config, src_runs,
				      args->run_count);
	if (ret)
		goto err_put;

	job->hw_fence = kzalloc(sizeof(*job->hw_fence), GFP_KERNEL);
	if (!job->hw_fence) {
		ret = -ENOMEM;
		goto err_put;
	}

	spin_lock_irqsave(&sdev->lock, flags);
	dma_fence_init(job->hw_fence, &strela_fence_ops, &sdev->lock,
		       sdev->fence_context, ++sdev->fence_seqno);
	spin_unlock_irqrestore(&sdev->lock, flags);

	/* One credit each: the device runs one job at a time. */
	ret = drm_sched_job_init(&job->base, &priv->entity, 1, file_priv);
	if (ret)
		goto err_fence_put;

	if (args->in_fence_fd != -1) {
		/* The scheduler holds the job back until that fence signals, so
		 * a job can wait on work finished elsewhere. */
		struct dma_fence *in_fence = sync_file_get_fence(args->in_fence_fd);

		if (!in_fence) {
			ret = -EINVAL;   /* not a sync_file */
			goto err_cleanup;
		}
		/* Takes the reference, also when it fails. */
		ret = drm_sched_job_add_dependency(&job->base, in_fence);
		if (ret)
			goto err_cleanup;
	}

	/* Reserved before arming, because after arming the scheduler owns the
	 * job and the only way out is to push it. */
	out_fence_fd = get_unused_fd_flags(O_CLOEXEC);
	if (out_fence_fd < 0) {
		ret = out_fence_fd;
		goto err_cleanup;
	}

	drm_sched_job_arm(&job->base);
	finished = dma_fence_get(&job->base.s_fence->finished);

	/* There is no making a sync_file before its fence exists, so this
	 * allocation is the one failure after the point of no return. The job
	 * then runs anyway, and is waited for before the error is returned:
	 * an error always means that nothing of this submit is left running. */
	sync_file = sync_file_create(finished);
	drm_sched_entity_push_job(&job->base);

	if (sync_file) {
		fd_install(out_fence_fd, sync_file->file);
		args->out_fence_fd = out_fence_fd;
		ret = 0;
	} else {
		dma_fence_wait(finished, false);   /* the timeout bounds it */
		put_unused_fd(out_fence_fd);
		ret = -ENOMEM;
	}
	dma_fence_put(finished);
	goto out;

err_cleanup:
	drm_sched_job_cleanup(&job->base);
err_fence_put:
	dma_fence_put(job->hw_fence);
err_put:
	strela_job_put_bindings(job);
	kfree(job);
out:
	kvfree(src_runs);
	return ret;
}

#if IS_ENABLED(CONFIG_KUNIT)

#include <kunit/test.h>

struct strela_binding_case {
	const char *name;
	u64 obj_size;
	struct drm_strela_strided_binding binding;
	int expected;
};

static const struct strela_binding_case strela_binding_cases[] = {
	{ "exact fit", 64, { .handle = 1, .offset = 0, .count = 16, .stride = 1 }, 0 },
	{ "offset to the end", 64, { .handle = 1, .offset = 8, .count = 8, .stride = 1 }, 0 },
	{ "empty count", 64, { .handle = 1, .offset = 0, .count = 0, .stride = 1 }, 0 },
	{ "stride zero is supported", 64, { .handle = 1, .offset = 0, .count = 16, .stride = 0 }, 0 },
	{ "one word past the end", 64, { .handle = 1, .offset = 0, .count = 17, .stride = 1 }, -EINVAL },
	{ "empty count ignores stride", 64, { .handle = 1, .offset = 16, .count = 0, .stride = 0x40000000 }, 0 },
	{ "offset past the end", 64, { .handle = 1, .offset = 17, .count = 0, .stride = 1 }, -EINVAL },
	{ "strided past the end", 64, { .handle = 1, .offset = 0, .count = 16, .stride = 2 }, -EINVAL },
	{ "count overflows u32", U64_MAX, { .handle = 1, .offset = 0, .count = 0x40000000, .stride = 4 }, -EINVAL },
	{ "stride overflows u32", U64_MAX, { .handle = 1, .offset = 0, .count = 4, .stride = 0x40000000 }, -EINVAL },
	{ "largest encodable span", 0x100000, { .handle = 1, .offset = 0, .count = 0x3FFF, .stride = 1 }, 0 },
	{ "one word too large to encode", 0x100000, { .handle = 1, .offset = 0, .count = 0x4000, .stride = 1 }, -EINVAL },
};

static void strela_binding_case_desc(const struct strela_binding_case *c,
				     char *desc)
{
	strscpy(desc, c->name, KUNIT_PARAM_DESC_SIZE);
}

KUNIT_ARRAY_PARAM(strela_binding, strela_binding_cases,
		  strela_binding_case_desc);

static void strela_binding_check_test(struct kunit *test)
{
	const struct strela_binding_case *c = test->param_value;

	KUNIT_EXPECT_EQ_MSG(test, strela_binding_check(c->obj_size, &c->binding),
			    c->expected, "case: %s", c->name);
}

static struct kunit_case strela_test_cases[] = {
	KUNIT_CASE_PARAM(strela_binding_check_test, strela_binding_gen_params),
	{}
};

static struct kunit_suite strela_test_suite = {
	.name = "strela",
	.test_cases = strela_test_cases,
};
kunit_test_suite(strela_test_suite);

#endif /* CONFIG_KUNIT */
