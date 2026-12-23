// SPDX-License-Identifier: GPL-2.0-only
/* Copyright 2019 Linaro, Ltd, Rob Herring <robh@kernel.org> */
/* Copyright 2019 Collabora ltd. */
/* Copyright 2024-2025 Tomeu Vizoso <tomeu@tomeuvizoso.net> */

#include <drm/drm_print.h>
#include <drm/drm_file.h>
#include <drm/drm_gem.h>
#include <drm/rocket_accel.h>
#include <linux/interrupt.h>
#include <linux/iommu.h>
#include <linux/platform_device.h>

#include "rocket_core.h"
#include "rocket_device.h"
#include "rocket_drv.h"
#include "rocket_job.h"
#include "rocket_registers.h"
#include <linux/dma-resv.h>
#include <linux/iosys-map.h>
#include <linux/bitops.h>
#include <drm/drm_gem_shmem_helper.h>
#include "rknpu_ioctl.h"

/* One vendor-ABI job may now run several 4095-task chunks back to back, and the
 * drm_sched TDR is armed once per job. A timeout lands in rocket_reset(), whose
 * IOMMU-stall path has soft-locked the box before -- keep it well above the
 * longest real job, but below the 5 s wait in the SUBMIT ioctl. */
#define JOB_TIMEOUT_MS 10000

/* rkopnu trace (2026-09-27): chunked-job diagnosis. Off by default; enable with
 * echo 1 > /sys/module/rkopnu/parameters/trace */
static bool rkopnu_trace;
module_param_named(trace, rkopnu_trace, bool, 0644);

static struct rocket_job *
to_rocket_job(struct drm_sched_job *sched_job)
{
	return container_of(sched_job, struct rocket_job, base);
}

/*
 * rkopnu: map a core_mask to the physical core index the job commits to
 * (vendor rknpu_wait_core_index). CORE0=1, CORE1=2, CORE2=4. Multi-core masks
 * (0x3 / 0x7) commit their first PC to core 0; the sibling cores are driven
 * from the same job via subcore_task[] on core 0's completion path.
 */
static int rknpu_wait_core_index(u32 core_mask)
{
	switch (core_mask) {
	case 0x2: /* CORE1 only */
		return 1;
	case 0x4: /* CORE2 only */
		return 2;
	default:  /* CORE0, 0x3, 0x7, AUTO(0) -> core 0 */
		return 0;
	}
}

static const char *rocket_fence_get_driver_name(struct dma_fence *fence)
{
	return "rocket";
}

static const char *rocket_fence_get_timeline_name(struct dma_fence *fence)
{
	return "rockchip-npu";
}

static const struct dma_fence_ops rocket_fence_ops = {
	.get_driver_name = rocket_fence_get_driver_name,
	.get_timeline_name = rocket_fence_get_timeline_name,
};

static struct dma_fence *rocket_fence_create(struct rocket_core *core)
{
	struct dma_fence *fence;

	fence = kzalloc_obj(*fence);
	if (!fence)
		return ERR_PTR(-ENOMEM);

	dma_fence_init(fence, &rocket_fence_ops, &core->fence_lock,
		       core->fence_context, ++core->emit_seqno);

	return fence;
}

static int
rocket_copy_tasks(struct drm_device *dev,
		  struct drm_file *file_priv,
		  struct drm_rocket_job *job,
		  struct rocket_job *rjob)
{
	int ret = 0;

	if (job->task_struct_size < sizeof(struct drm_rocket_task))
		return -EINVAL;

	rjob->task_count = job->task_count;

	if (!rjob->task_count)
		return 0;

	rjob->tasks = kvmalloc_objs(*rjob->tasks, job->task_count);
	if (!rjob->tasks) {
		drm_dbg(dev, "Failed to allocate task array\n");
		return -ENOMEM;
	}

	for (u32 i = 0; i < rjob->task_count; i++) {
		struct drm_rocket_task task = {0};

		if (copy_from_user(&task,
				   u64_to_user_ptr(job->tasks) + (size_t)i * job->task_struct_size,
				   sizeof(task))) {
			drm_dbg(dev, "Failed to copy incoming tasks\n");
			ret = -EFAULT;
			goto fail;
		}

		if (task.regcmd_count == 0) {
			drm_dbg(dev, "regcmd_count field in drm_rocket_task should be > 0.\n");
			ret = -EINVAL;
			goto fail;
		}

		rjob->tasks[i].regcmd = task.regcmd;
		rjob->tasks[i].regcmd_count = task.regcmd_count;
	}

	return 0;

fail:
	kvfree(rjob->tasks);
	rjob->tasks = NULL;
	return ret;
}

/* RK3588: PC TASK_CON carries the task count in 12 bits (vendor
 * rknpu_drv.c: .max_submit_number = (1 << 12) - 1). */
#define RKNPU_MAX_SUBMIT ((1 << 12) - 1)

static int rocket_job_hw_submit(struct rocket_core *core, struct rocket_job *job)
{
	const struct rkopnu_chunk *chunk;
	unsigned int extra_bit;

	if (atomic_read(&core->reset.pending))
		return 0;

	if (WARN_ON_ONCE(!job->rk_chunks || job->next_task_idx >= job->task_count))
		return -EINVAL;

	chunk = &job->rk_chunks[job->next_task_idx];
	atomic_set(&core->irq_error, 0);

	/* enable the PP pipeline (vendor rknpu enable writes = rocket CNA/CORE S_POINTER) */
	rocket_pc_writel(core, BASE_ADDRESS, 0x1);
	extra_bit = 0x10000000 * core->index;
	rocket_cna_writel(core, S_POINTER, CNA_S_POINTER_POINTER_PP_EN(1) |
					   CNA_S_POINTER_EXECUTER_PP_EN(1) |
					   CNA_S_POINTER_POINTER_PP_MODE(1) | extra_bit);
	rocket_core_writel(core, S_POINTER, CORE_S_POINTER_POINTER_PP_EN(1) |
					    CORE_S_POINTER_EXECUTER_PP_EN(1) |
					    CORE_S_POINTER_POINTER_PP_MODE(1) | extra_bit);

	/* PC program (vendor rknpu_job_subcore_commit_pc, rk3588: scale=2, extra=4, bits=12) */
	rocket_pc_writel(core, BASE_ADDRESS, chunk->regcmd_addr);
	rocket_pc_writel(core, REGISTER_AMOUNTS,
			 (chunk->regcfg_amount + 4 + 2 - 1) / 2 - 1);
	rocket_pc_writel(core, INTERRUPT_MASK, chunk->last_int_mask);
	job->rk_dbg_want_mask = chunk->last_int_mask;
	if (rkopnu_trace && job->task_count > 1)
		dev_info_ratelimited(core->dev, "trace submit chunk %u/%u ts=%u tn=%u mask first=0x%x last=0x%x pp=%u\n",
				     job->next_task_idx + 1, job->task_count, chunk->ts, chunk->tn,
				     chunk->first_int_mask, chunk->last_int_mask, job->rk_pp_en);
	rocket_pc_writel(core, INTERRUPT_CLEAR, chunk->first_int_mask);
	rocket_pc_writel(core, TASK_CON, ((0x6 | job->rk_pp_en) << 12) | chunk->tn);
	rocket_pc_writel(core, TASK_DMA_BASE_ADDR, (u32)job->rk_task_base_addr);
	rocket_pc_writel(core, OPERATION_ENABLE, 0x1);
	rocket_pc_writel(core, OPERATION_ENABLE, 0x0);
	return 0;
}

static int rocket_acquire_object_fences(struct drm_gem_object **bos,
					int bo_count,
					struct drm_sched_job *job,
					bool is_write)
{
	int i, ret;

	for (i = 0; i < bo_count; i++) {
		ret = dma_resv_reserve_fences(bos[i]->resv, 1);
		if (ret)
			return ret;

		ret = drm_sched_job_add_implicit_dependencies(job, bos[i],
							      is_write);
		if (ret)
			return ret;
	}

	return 0;
}

static void rocket_attach_object_fences(struct drm_gem_object **bos,
					int bo_count,
					struct dma_fence *fence)
{
	int i;

	for (i = 0; i < bo_count; i++)
		dma_resv_add_fence(bos[i]->resv, fence, DMA_RESV_USAGE_WRITE);
}

static int rocket_job_push(struct rocket_job *job)
{
	struct rocket_device *rdev = job->rdev;
	size_t total_bos = (size_t)job->in_bo_count + (size_t)job->out_bo_count;
	struct drm_gem_object **bos = NULL;
	struct ww_acquire_ctx acquire_ctx;
	int ret = 0;

	if (total_bos > 0) {
		bos = kvmalloc_array(total_bos, sizeof(void *), GFP_KERNEL);
		if (!bos)
			return -ENOMEM;
		if (job->in_bo_count)
			memcpy(bos, job->in_bos, (size_t)job->in_bo_count * sizeof(void *));
		if (job->out_bo_count)
			memcpy(&bos[job->in_bo_count], job->out_bos,
			       (size_t)job->out_bo_count * sizeof(void *));

		ret = drm_gem_lock_reservations(bos, total_bos, &acquire_ctx);
		if (ret)
			goto err;
	}

	scoped_guard(mutex, &rdev->sched_lock) {
		/* All fallible fence/dependency operations MUST precede drm_sched_job_arm(). */
		ret = rocket_acquire_object_fences(job->in_bos, job->in_bo_count, &job->base, false);
		if (ret)
			goto err_unlock;

		ret = rocket_acquire_object_fences(job->out_bos, job->out_bo_count, &job->base, true);
		if (ret)
			goto err_unlock;

		drm_sched_job_arm(&job->base);

		job->inference_done_fence = dma_fence_get(&job->base.s_fence->finished);

		kref_get(&job->refcount); /* put by scheduler job completion */

		drm_sched_entity_push_job(&job->base);
	}

	rocket_attach_object_fences(job->out_bos, job->out_bo_count, job->inference_done_fence);

err_unlock:
	if (total_bos > 0)
		drm_gem_unlock_reservations(bos, total_bos, &acquire_ctx);
err:
	kvfree(bos);

	return ret;
}

static void rocket_job_cleanup(struct kref *ref)
{
	struct rocket_job *job = container_of(ref, struct rocket_job,
						refcount);
	unsigned int i;

	rocket_iommu_domain_put(job->domain);

	dma_fence_put(job->done_fence);
	dma_fence_put(job->inference_done_fence);

	if (job->in_bos) {
		for (i = 0; i < job->in_bo_count; i++)
			drm_gem_object_put(job->in_bos[i]);

		kvfree(job->in_bos);
	}

	if (job->out_bos) {
		for (i = 0; i < job->out_bo_count; i++)
			drm_gem_object_put(job->out_bos[i]);

		kvfree(job->out_bos);
	}

	kvfree(job->tasks);
	kvfree(job->rk_chunks);

	kfree(job);
}

static void rocket_job_put(struct rocket_job *job)
{
	kref_put(&job->refcount, rocket_job_cleanup);
}

static void rocket_job_free(struct drm_sched_job *sched_job)
{
	struct rocket_job *job = to_rocket_job(sched_job);

	drm_sched_job_cleanup(sched_job);

	rocket_job_put(job);
}

static struct rocket_core *sched_to_core(struct rocket_device *rdev,
					 struct drm_gpu_scheduler *sched)
{
	unsigned int core;

	for (core = 0; core < rdev->max_cores; core++) {
		if (rdev->cores[core].dev && &rdev->cores[core].sched == sched)
			return &rdev->cores[core];
	}

	return NULL;
}

static struct dma_fence *rocket_job_run(struct drm_sched_job *sched_job)
{
	struct rocket_job *job = to_rocket_job(sched_job);
	struct rocket_device *rdev = job->rdev;
	struct rocket_core *core = sched_to_core(rdev, sched_job->sched);
	struct dma_fence *fence = NULL;
	int attach_err = 0;
	int ret;

	if (unlikely(job->base.s_fence->finished.error))
		return NULL;

	/*
	 * Nothing to execute: can happen if the job has finished while
	 * we were resetting the NPU.
	 */
	if (job->next_task_idx == job->task_count)
		return NULL;

	fence = rocket_fence_create(core);
	if (IS_ERR(fence))
		return fence;

	if (job->done_fence)
		dma_fence_put(job->done_fence);
	job->done_fence = dma_fence_get(fence);

	/*
	 * All three NPU cores share one physical NIU/interconnect and PMU
	 * idle-request handshake; resume (and later release) their power
	 * domains and clocks as a single unit rather than per-core, or a
	 * sibling core's independent gating can race this core's in-flight
	 * DMA traffic. See rocket_device_pm_get() in rocket_device.c.
	 */
	ret = rocket_device_pm_get(rdev);
	if (ret < 0) {
		dma_fence_set_error(fence, ret);
		dma_fence_signal(fence);
		return fence;
	}

	scoped_guard(mutex, &core->job_lock) {
		if (core->attached_domain != job->domain) {
			struct rocket_iommu_domain *old = core->attached_domain;

			scoped_guard(mutex, &rdev->pm_lock) {
				if (old)
					iommu_detach_group(NULL, core->iommu_group);
				attach_err = iommu_attach_group(job->domain->domain,
								core->iommu_group);
			}
			if (attach_err) {
				core->attached_domain = NULL;
			} else {
				kref_get(&job->domain->kref);
				core->attached_domain = job->domain;
			}
			if (old)
				rocket_iommu_domain_put(old);
		}
		if (!attach_err) {
			core->in_flight_job = job;
			attach_err = rocket_job_hw_submit(core, job);
			if (attach_err)
				core->in_flight_job = NULL;
		}
	}

	if (attach_err) {
		rocket_device_pm_put(rdev);
		dma_fence_set_error(fence, attach_err);
		dma_fence_signal(fence);
	}

	return fence;
}

static void rocket_job_handle_irq(struct rocket_core *core)
{
	scoped_guard(mutex, &core->job_lock) {
		struct rocket_job *job = core->in_flight_job;
		int irq_err;

		if (!job)
			return;

		if (rkopnu_trace && (job->task_count > 1 ||
		    !(core->dbg_irq_status & job->rk_dbg_want_mask)))
			dev_info_ratelimited(core->dev, "trace irq chunk %u/%u raw=0x%x status=0x%x want=0x%x\n",
					     job->next_task_idx + 1, job->task_count,
					     core->dbg_irq_raw, core->dbg_irq_status,
					     job->rk_dbg_want_mask);

		rocket_pc_writel(core, OPERATION_ENABLE, 0x0);
		rocket_pc_writel(core, INTERRUPT_CLEAR, 0xffffffff);

		irq_err = atomic_xchg(&core->irq_error, 0);
		if (!irq_err) {
			job->next_task_idx++;
			if (job->next_task_idx < job->task_count) {
				int err = rocket_job_hw_submit(core, job);

				if (!err)
					return;
				dma_fence_set_error(job->done_fence, err);
			}
		} else {
			dma_fence_set_error(job->done_fence, irq_err);
		}

		/* rkopnu perf: leave the domain attached (see rocket_job_run) */
		dma_fence_signal(job->done_fence);
		rocket_device_pm_put(core->rdev);
		core->in_flight_job = NULL;
	}
}

static void
rocket_reset(struct rocket_core *core, struct drm_sched_job *bad)
{
	if (!atomic_read(&core->reset.pending))
		return;

	drm_sched_stop(&core->sched, bad);

	/* Synchronize any in-flight hard/threaded IRQ before touching state or
	 * restarting the scheduler so a stale IRQ cannot complete the next job. */
	disable_irq(core->irq);

	scoped_guard(mutex, &core->job_lock) {
		if (core->in_flight_job)
			rocket_device_pm_put_noidle(core->rdev);

		if (core->attached_domain) {
			struct rocket_iommu_domain *old = core->attached_domain;

			scoped_guard(mutex, &core->rdev->pm_lock)
				iommu_detach_group(NULL, core->iommu_group);
			core->attached_domain = NULL;
			rocket_iommu_domain_put(old);
		}

		core->in_flight_job = NULL;
	}

	/* Proceed with reset now. */
	rocket_core_reset(core);
	atomic_set(&core->irq_error, 0);

	/* NPU has been reset, we can clear the reset pending bit. */
	atomic_set(&core->reset.pending, 0);

	enable_irq(core->irq);

	/* Restart the scheduler, propagating -ETIMEDOUT to detached/bad jobs so
	 * rkopnu_ioctl_submit() never reports false success on a reset job. */
	drm_sched_start(&core->sched, -ETIMEDOUT);
}

static enum drm_gpu_sched_stat rocket_job_timedout(struct drm_sched_job *sched_job)
{
	struct rocket_job *job = to_rocket_job(sched_job);
	struct rocket_device *rdev = job->rdev;
	struct rocket_core *core = sched_to_core(rdev, sched_job->sched);

	dev_err(core->dev, "NPU job timed out (#%u); int_raw=0x%x int_status=0x%x chunk %u/%u want=0x%x last_irq raw=0x%x status=0x%x",
		job->timeout_count + 1,
		rocket_pc_readl(core, INTERRUPT_RAW_STATUS),
		rocket_pc_readl(core, INTERRUPT_STATUS),
		job->next_task_idx, job->task_count, job->rk_dbg_want_mask,
		core->dbg_irq_raw, core->dbg_irq_status);

	atomic_set(&core->reset.pending, 1);
	rocket_reset(core, sched_job);

	/* Defense-in-depth: don't retry a stuck job forever (that races teardown
	 * -> drm_mm/list corruption -> Oops on close). Give up after a few. */
	if (++job->timeout_count > 3) {
		dev_err(core->dev, "NPU job stuck after %u timeouts; abandoning\n",
			job->timeout_count);
		return DRM_GPU_SCHED_STAT_ENODEV;
	}

	return DRM_GPU_SCHED_STAT_RESET;
}

static void rocket_reset_work(struct work_struct *work)
{
	struct rocket_core *core;

	core = container_of(work, struct rocket_core, reset.work);
	rocket_reset(core, NULL);
}

static const struct drm_sched_backend_ops rocket_sched_ops = {
	.run_job = rocket_job_run,
	.timedout_job = rocket_job_timedout,
	.free_job = rocket_job_free
};

static irqreturn_t rocket_job_irq_handler_thread(int irq, void *data)
{
	struct rocket_core *core = data;

	rocket_job_handle_irq(core);

	return IRQ_HANDLED;
}

static irqreturn_t rocket_job_irq_handler(int irq, void *data)
{
	struct rocket_core *core = data;
	u32 raw_status = rocket_pc_readl(core, INTERRUPT_RAW_STATUS);

	core->dbg_irq_raw = raw_status;
	core->dbg_irq_status = rocket_pc_readl(core, INTERRUPT_STATUS);

	WARN_ON(raw_status & PC_INTERRUPT_RAW_STATUS_DMA_READ_ERROR);
	WARN_ON(raw_status & PC_INTERRUPT_RAW_STATUS_DMA_WRITE_ERROR);

	if (raw_status & (PC_INTERRUPT_RAW_STATUS_DMA_READ_ERROR |
			  PC_INTERRUPT_RAW_STATUS_DMA_WRITE_ERROR))
		atomic_set(&core->irq_error, -EIO);

	/* rkopnu: wake on ANY raw interrupt - librknnrt's matmul completion lands on
	 * bits 30/31, not the DPU_0/1 bits (8/9) mainline rocket was RE'd against. */
	if (!raw_status)
		return IRQ_NONE;

	rocket_pc_writel(core, INTERRUPT_MASK, 0x0);

	return IRQ_WAKE_THREAD;
}

int rocket_job_init(struct rocket_core *core)
{
	struct drm_sched_init_args args = {
		.ops = &rocket_sched_ops,
		.num_rqs = DRM_SCHED_PRIORITY_COUNT,
		.credit_limit = 1,
		.timeout = msecs_to_jiffies(JOB_TIMEOUT_MS),
		.name = dev_name(core->dev),
		.dev = core->dev,
	};
	int ret;

	INIT_WORK(&core->reset.work, rocket_reset_work);
	spin_lock_init(&core->fence_lock);
	mutex_init(&core->job_lock);

	core->irq = platform_get_irq(to_platform_device(core->dev), 0);
	if (core->irq < 0)
		return core->irq;

	ret = devm_request_threaded_irq(core->dev, core->irq,
					rocket_job_irq_handler,
					rocket_job_irq_handler_thread,
					IRQF_SHARED, dev_name(core->dev),
					core);
	if (ret) {
		dev_err(core->dev, "failed to request job irq");
		return ret;
	}

	core->reset.wq = alloc_ordered_workqueue("rocket-reset-%d", 0, core->index);
	if (!core->reset.wq)
		return -ENOMEM;

	core->fence_context = dma_fence_context_alloc(1);

	args.timeout_wq = core->reset.wq;
	ret = drm_sched_init(&core->sched, &args);
	if (ret) {
		dev_err(core->dev, "Failed to create scheduler: %d.", ret);
		goto err_sched;
	}

	return 0;

err_sched:
	destroy_workqueue(core->reset.wq);
	return ret;
}

void rocket_job_fini(struct rocket_core *core)
{
	drm_sched_fini(&core->sched);

	cancel_work_sync(&core->reset.work);
	destroy_workqueue(core->reset.wq);
}

int rocket_job_open(struct rocket_file_priv *rocket_priv)
{
	struct rocket_device *rdev = rocket_priv->rdev;
	struct drm_gpu_scheduler **scheds;
	unsigned int core, inited = 0;
	int ret;

	if (rdev->num_cores == 0)
		return -ENODEV;

	scheds = kmalloc_objs(*scheds, rdev->num_cores);
	if (!scheds)
		return -ENOMEM;

	for (core = 0; core < rdev->num_cores; core++)
		scheds[core] = &rdev->cores[core].sched;

	ret = drm_sched_entity_init(&rocket_priv->sched_entity,
				    DRM_SCHED_PRIORITY_NORMAL,
				    scheds,
				    rdev->num_cores, NULL);
	if (WARN_ON(ret)) {
		kfree(scheds);
		return ret;
	}
	/* When num_cores == 1, drm_sched_entity_init does not keep scheds. */
	if (rocket_priv->sched_entity.sched_list != scheds)
		kfree(scheds);

	/* rkopnu: per-core entities so a SUBMIT can be pinned to the core
	 * selected by core_mask (see rocket_file_priv::core_entity). */
	for (core = 0; core < rdev->num_cores && core < 3; core++) {
		struct drm_gpu_scheduler *sched = &rdev->cores[core].sched;

		ret = drm_sched_entity_init(&rocket_priv->core_entity[core],
					    DRM_SCHED_PRIORITY_NORMAL,
					    &sched, 1, NULL);
		if (WARN_ON(ret)) {
			while (inited-- > 0)
				drm_sched_entity_destroy(&rocket_priv->core_entity[inited]);
			{
				struct drm_gpu_scheduler **sl = rocket_priv->sched_entity.sched_list;

				drm_sched_entity_destroy(&rocket_priv->sched_entity);
				kfree(sl);
			}
			return ret;
		}
		inited++;
	}

	return 0;
}

void rocket_job_close(struct rocket_file_priv *rocket_priv)
{
	struct rocket_device *rdev = rocket_priv->rdev;
	struct drm_sched_entity *entity = &rocket_priv->sched_entity;
	struct drm_gpu_scheduler **sched_list;
	unsigned int core, i;

	for (core = 0; core < rdev->num_cores && core < 3; core++)
		drm_sched_entity_destroy(&rocket_priv->core_entity[core]);

	sched_list = entity->sched_list;
	drm_sched_entity_destroy(entity);
	kfree(sched_list);

	for (core = 0; core < rdev->max_cores; core++) {
		struct rocket_core *rcore = &rdev->cores[core];

		if (!rcore->dev)
			continue;

		scoped_guard(mutex, &rcore->job_lock) {
			for (i = 0; i < ROCKET_MAX_IOMMU_DOMAINS; i++) {
				if (rocket_priv->domains[i] &&
				    rcore->attached_domain == rocket_priv->domains[i]) {
					/* Never detach while DMA is actively in flight; the kref
					 * owned by rcore->attached_domain keeps the domain alive
					 * until replaced, reset, or rocket_core_fini(). */
					if (rcore->in_flight_job &&
					    rcore->in_flight_job->domain == rcore->attached_domain)
						break;
					scoped_guard(mutex, &rdev->pm_lock)
						iommu_detach_group(NULL, rcore->iommu_group);
					rcore->attached_domain = NULL;
					rocket_iommu_domain_put(rocket_priv->domains[i]);
					break;
				}
			}
		}
	}
}

int rocket_job_is_idle(struct rocket_core *core)
{
	/* If there are any jobs in this HW queue, we're not idle */
	if (atomic_read(&core->sched.credit_count))
		return false;

	return true;
}

static int rocket_ioctl_submit_job(struct drm_device *dev, struct drm_file *file,
				   struct drm_rocket_job *job)
{
	struct rocket_device *rdev = to_rocket_device(dev);
	struct rocket_file_priv *file_priv = file->driver_priv;
	struct rocket_job *rjob = NULL;
	int ret = 0;

	if (job->task_count == 0)
		return -EINVAL;

	rjob = kzalloc_obj(*rjob);
	if (!rjob)
		return -ENOMEM;

	kref_init(&rjob->refcount);

	rjob->rdev = rdev;

	ret = drm_sched_job_init(&rjob->base,
				 &file_priv->sched_entity,
				 1, NULL, file->client_id);
	if (ret)
		goto out_put_job;

	ret = rocket_copy_tasks(dev, file, job, rjob);
	if (ret)
		goto out_cleanup_job;

	ret = drm_gem_objects_lookup(file, u64_to_user_ptr(job->in_bo_handles),
				     job->in_bo_handle_count, &rjob->in_bos);
	if (ret)
		goto out_cleanup_job;

	rjob->in_bo_count = job->in_bo_handle_count;

	ret = drm_gem_objects_lookup(file, u64_to_user_ptr(job->out_bo_handles),
				     job->out_bo_handle_count, &rjob->out_bos);
	if (ret)
		goto out_cleanup_job;

	rjob->out_bo_count = job->out_bo_handle_count;

	/* rkopnu multi-domain: native rocket uAPI has no domain-id field;
	 * always domain 0 (see the matching comment in rocket_gem.c -- this
	 * ioctl is unregistered/unreachable today, kept correct not deleted). */
	rjob->domain = rocket_iommu_domain_get(file_priv, 0);
	if (IS_ERR(rjob->domain)) {
		ret = PTR_ERR(rjob->domain);
		rjob->domain = NULL;
		goto out_cleanup_job;
	}

	ret = rocket_job_push(rjob);
	if (ret)
		goto out_cleanup_job;

out_cleanup_job:
	if (ret)
		drm_sched_job_cleanup(&rjob->base);
out_put_job:
	rocket_job_put(rjob);

	return ret;
}

int rocket_ioctl_submit(struct drm_device *dev, void *data, struct drm_file *file)
{
	struct drm_rocket_submit *args = data;
	struct drm_rocket_job *jobs;
	int ret = 0;
	unsigned int i = 0;

	if (args->job_count == 0)
		return 0;

	if (args->job_struct_size < sizeof(struct drm_rocket_job)) {
		drm_dbg(dev, "job_struct_size field in drm_rocket_submit struct is too small.\n");
		return -EINVAL;
	}

	if (args->reserved != 0) {
		drm_dbg(dev, "Reserved field in drm_rocket_submit struct should be 0.\n");
		return -EINVAL;
	}

	jobs = kvmalloc_objs(*jobs, args->job_count);
	if (!jobs) {
		drm_dbg(dev, "Failed to allocate incoming job array\n");
		return -ENOMEM;
	}

	for (i = 0; i < args->job_count; i++) {
		if (copy_from_user(&jobs[i],
				   u64_to_user_ptr(args->jobs) + (size_t)i * args->job_struct_size,
				   sizeof(*jobs))) {
			ret = -EFAULT;
			drm_dbg(dev, "Failed to copy incoming job array\n");
			goto exit;
		}
	}


	for (i = 0; i < args->job_count; i++) {
		ret = rocket_ioctl_submit_job(dev, file, &jobs[i]);
		if (ret)
			goto exit;
	}

exit:
	kvfree(jobs);

	return ret;
}

int rkopnu_ioctl_submit(struct drm_device *dev, void *data, struct drm_file *file)
{
	struct rocket_device *rdev = to_rocket_device(dev);
	struct rocket_file_priv *file_priv = file->driver_priv;
	struct rknpu_submit *args = data;
	struct drm_gem_object *task_gem;
	struct rknpu_task *tasks;
	struct rkopnu_chunk *chunks = NULL;
	struct rocket_job *rjob;
	struct iosys_map map;
	u32 ts, tn, use_core_num, n_chunks, c;
	size_t max_tasks;
	int ci, ret;

	if (args->task_number == 0)
		return 0;

	use_core_num = hweight32(args->core_mask & 0x7);
	if (use_core_num > 1)
		return -EOPNOTSUPP;

	if (!args->task_obj_addr || args->task_obj_addr > U32_MAX)
		return -EINVAL;

	task_gem = drm_gem_object_lookup(file, (u32)args->task_obj_addr);
	if (!task_gem)
		return -ENOENT;

	ci = rknpu_wait_core_index(args->core_mask);
	if (ci >= rdev->num_cores)
		ci = 0;

	ret = dma_resv_lock_interruptible(task_gem->resv, NULL);
	if (ret) {
		drm_gem_object_put(task_gem);
		return ret;
	}
	ret = drm_gem_vmap(task_gem, &map);
	if (ret) {
		dma_resv_unlock(task_gem->resv);
		drm_gem_object_put(task_gem);
		return ret;
	}
	tasks = (struct rknpu_task *)map.vaddr;
	max_tasks = task_gem->size / sizeof(struct rknpu_task);

	/* Select and bounds-check the per-core task slice while the task BO is mapped,
	 * pre-splitting into <=RKNPU_MAX_SUBMIT (4095) chunks so we can unmap task_gem
	 * immediately and a timeout can never leave rjob dangling into an unmapped BO. */
	ts = args->subcore_task[ci].task_start;
	tn = args->subcore_task[ci].task_number;
	if (tn == 0 || ts < args->task_start ||
	    (u64)ts + tn > (u64)args->task_start + args->task_number) {
		ts = args->task_start;
		tn = args->task_number;
	}
	if (tn == 0 || (u64)ts + tn > max_tasks) {
		ret = -EINVAL;
		goto out_unmap;
	}

	n_chunks = DIV_ROUND_UP(tn, RKNPU_MAX_SUBMIT);
	chunks = kvmalloc_array(n_chunks, sizeof(*chunks), GFP_KERNEL);
	if (!chunks) {
		ret = -ENOMEM;
		goto out_unmap;
	}

	for (c = 0; c < n_chunks; c++) {
		u32 c_off = c * RKNPU_MAX_SUBMIT;
		u32 c_ts = ts + c_off;
		u32 c_tn = min_t(u32, RKNPU_MAX_SUBMIT, tn - c_off);
		u32 regcfg = tasks[c_ts].regcfg_amount;

		if (regcfg > U32_MAX - 5) {
			ret = -EINVAL;
			goto out_unmap;
		}
		chunks[c].regcmd_addr = (u32)tasks[c_ts].regcmd_addr;
		chunks[c].regcfg_amount = regcfg;
		chunks[c].first_int_mask = tasks[c_ts].int_mask;
		chunks[c].last_int_mask = tasks[c_ts + c_tn - 1].int_mask;
		chunks[c].ts = c_ts;
		chunks[c].tn = c_tn;
	}

	drm_gem_vunmap(task_gem, &map);
	dma_resv_unlock(task_gem->resv);
	drm_gem_object_put(task_gem);

	rjob = kzalloc_obj(*rjob);
	if (!rjob) {
		kvfree(chunks);
		return -ENOMEM;
	}
	kref_init(&rjob->refcount);
	rjob->rdev = rdev;
	rjob->rk_chunks = chunks;
	rjob->task_count = n_chunks;

	ret = drm_sched_job_init(&rjob->base, &file_priv->core_entity[ci],
				 1, NULL, file->client_id);
	if (ret)
		goto out_put_job;

	rjob->tasks = NULL;
	rjob->rk_task_base_addr = args->task_base_addr;
	rjob->rk_pp_en = (args->flags & RKNPU_JOB_PINGPONG) ? 1 : 0;

	rjob->in_bo_count = 0;
	rjob->out_bo_count = 0;
	rjob->domain = rocket_iommu_domain_get(file_priv, (s32)args->iommu_domain_id);
	if (IS_ERR(rjob->domain)) {
		ret = PTR_ERR(rjob->domain);
		rjob->domain = NULL;
		goto out_cleanup;
	}

	ret = rocket_job_push(rjob);
	if (ret)
		goto out_cleanup;

	if (rjob->inference_done_fence) {
		long tout = dma_fence_wait_timeout(rjob->inference_done_fence,
						   false, msecs_to_jiffies(JOB_TIMEOUT_MS + 2000));
		if (tout <= 0) {
			drm_warn(dev, "rkopnu: submit wait unfinished (%ld)\n", tout);
			ret = tout == 0 ? -ETIMEDOUT : (int)tout;
			args->task_counter = 0;
			goto out_put_job;
		}
		if (rjob->inference_done_fence->error < 0) {
			ret = rjob->inference_done_fence->error;
			args->task_counter = 0;
			goto out_put_job;
		}
	}

	args->task_counter = args->task_number;
	ret = 0;
	goto out_put_job;

out_unmap:
	kvfree(chunks);
	drm_gem_vunmap(task_gem, &map);
	dma_resv_unlock(task_gem->resv);
	drm_gem_object_put(task_gem);
	return ret;

out_cleanup:
	if (ret)
		drm_sched_job_cleanup(&rjob->base);
out_put_job:
	rocket_job_put(rjob);
	return ret;
}
