// SPDX-License-Identifier: GPL-2.0-only
/*
 * The file operations of /dev/rga: open, release and every ioctl.
 *
 * One open file is one session.  session->lock protects its handles and
 * requests, and is held while a request is turned into a job.  Release closes
 * the session to new work first, then aborts and waits for what is left.
 *
 * Errnos are part of the ABI (ABI.rst).  A modern request that is well formed
 * and fails anyway always gets -EFAULT, from config as from submit; the real
 * reason goes to the debugfs event ring.  A legacy blit gets the reason itself.
 */

#include "rga_drv.h"
#include <kunit/visibility.h>

/* The vendor driver that this one is compatible with. */
#define DRIVER_VERSION			"1.3.11"
#define DRIVER_MAJOR_VERSION		1
#define DRIVER_MINOR_VERSION		3
#define DRIVER_REVISION_VERSION		11

VISIBLE_IF_KUNIT void rk_rga_session_init(struct rk_rga_session *session,
					  struct rk_rga_service *rga)
{
	mutex_init(&session->lock);
	spin_lock_init(&session->job_lock);
	init_waitqueue_head(&session->job_wait);
	idr_init(&session->imports);
	idr_init(&session->requests);
	session->rga = rga;
	INIT_LIST_HEAD(&session->service_node);
	INIT_LIST_HEAD(&session->jobs);
}

VISIBLE_IF_KUNIT void rk_rga_session_link(struct rk_rga_session *session)
{
	struct rk_rga_service *rga = session->rga;

	mutex_lock(&rga->session_lock);
	list_add_tail(&session->service_node, &rga->sessions);
	mutex_unlock(&rga->session_lock);
}

VISIBLE_IF_KUNIT void rk_rga_session_unlink(struct rk_rga_session *session)
{
	struct rk_rga_service *rga = session->rga;

	mutex_lock(&rga->session_lock);
	list_del(&session->service_node);
	mutex_unlock(&rga->session_lock);
}

VISIBLE_IF_KUNIT int rk_rga_import_one(struct rk_rga_session *session,
				       struct rga_external_buffer *buffer,
				       struct rk_rga_import **import_out)
{
	struct rk_rga_import *import;
	int handle;
	int ret;

	switch (buffer->type) {
	case RGA_DMA_BUFFER:
		ret = rk_rga_import_dmabuf(session->rga, buffer, &import);
		break;
	case RGA_VIRTUAL_ADDRESS:
		ret = rk_rga_import_userptr(session->rga, buffer, &import);
		break;
	default:
		return -EOPNOTSUPP;
	}
	if (ret)
		return ret;

	mutex_lock(&session->lock);
	handle = idr_alloc(&session->imports, import, 1, 0, GFP_KERNEL);
	if (handle >= 0) {
		/* For the caller, whoever releases the handle meanwhile. */
		refcount_inc(&import->refs);
	}
	mutex_unlock(&session->lock);
	if (handle < 0) {
		rk_rga_import_put(import);
		return handle;
	}

	buffer->handle = handle;
	*import_out = import;

	return handle;
}

/* What the import and the release ioctl take.  The caller frees the array. */
static struct rga_external_buffer *
rk_rga_copy_pool(unsigned long arg, struct rga_buffer_pool *pool)
{
	if (copy_from_user(pool, (void __user *)arg, sizeof(*pool)))
		return ERR_PTR(-EFAULT);
	if (pool->size > RGA_BUFFER_POOL_SIZE_MAX)
		return ERR_PTR(-EFBIG);
	if (!pool->buffers_ptr)
		return ERR_PTR(-EFAULT);

	return memdup_array_user(u64_to_user_ptr(pool->buffers_ptr), pool->size,
				 sizeof(struct rga_external_buffer));
}

/*
 * Take back @handle, unless another thread that shares the file has released it
 * and got the same number for a buffer of its own: idr_alloc() hands out the
 * lowest free one.
 */
VISIBLE_IF_KUNIT void rk_rga_undo_import(struct rk_rga_session *session,
					 int handle,
					 struct rk_rga_import *import)
{
	bool ours;

	scoped_guard(mutex, &session->lock) {
		ours = idr_find(&session->imports, handle) == import;
		if (ours)
			idr_remove(&session->imports, handle);
	}
	if (ours)
		rk_rga_import_put(import);
}

static long rk_rga_ioctl_import_buffer(unsigned long arg,
				       struct rk_rga_session *session)
{
	struct rk_rga_import *imports[RGA_BUFFER_POOL_SIZE_MAX];
	struct rga_external_buffer *buffers;
	struct rga_buffer_pool pool;
	int ret = 0;
	u32 count;

	buffers = rk_rga_copy_pool(arg, &pool);
	if (IS_ERR(buffers))
		return PTR_ERR(buffers);

	for (count = 0; count < pool.size; count++) {
		ret = rk_rga_import_one(session, &buffers[count],
					&imports[count]);
		if (ret < 0)
			break;
	}
	if (ret >= 0 && copy_to_user(u64_to_user_ptr(pool.buffers_ptr), buffers,
				     sizeof(*buffers) * pool.size))
		ret = -EFAULT;

	while (count--) {
		if (ret < 0)
			rk_rga_undo_import(session, buffers[count].handle,
					   imports[count]);
		rk_rga_import_put(imports[count]);
	}
	kfree(buffers);

	return ret;
}

static long rk_rga_ioctl_release_buffer(unsigned long arg,
					struct rk_rga_session *session)
{
	struct rga_external_buffer *buffers;
	struct rga_buffer_pool pool;
	int ret = 0;

	buffers = rk_rga_copy_pool(arg, &pool);
	if (IS_ERR(buffers))
		return PTR_ERR(buffers);

	for (u32 i = 0; i < pool.size; i++) {
		struct rk_rga_import *import;

		scoped_guard(mutex, &session->lock)
			import = idr_remove(&session->imports, buffers[i].handle);
		if (!import) {
			ret = -EINVAL;
			break;
		}
		rk_rga_import_put(import);
	}
	kfree(buffers);

	return ret;
}

static long rk_rga_ioctl_request_create(unsigned long arg,
					struct rk_rga_session *session)
{
	__u32 flags;
	int id;

	if (copy_from_user(&flags, (void __user *)arg, sizeof(flags)))
		return -EFAULT;

	/* The lock keeps the id from being cancelled before it is returned. */
	mutex_lock(&session->lock);
	id = idr_alloc(&session->requests, session, 1, 0, GFP_KERNEL);
	if (id >= 0 && copy_to_user((void __user *)arg, &id, sizeof(id))) {
		idr_remove(&session->requests, id);
		id = -EFAULT;
	}
	mutex_unlock(&session->lock);

	return id < 0 ? id : 0;
}

VISIBLE_IF_KUNIT int rk_rga_request_check(const struct rga_user_request *user)
{
	if (!user->id)
		return -EINVAL;
	if (!user->task_ptr)
		return -EINVAL;
	if (!user->task_num)
		return -EINVAL;
	if (user->task_num > RGA_TASK_NUM_MAX)
		return -EFBIG;
	if (user->sync_mode != RGA_BLIT_SYNC &&
	    user->sync_mode != RGA_BLIT_ASYNC)
		return -EINVAL;

	return 0;
}

/* The job that @uarg describes.  @consume: its id is used up. */
static struct rk_rga_job *
rk_rga_request_to_job(struct rk_rga_session *session,
		      const struct rga_user_request __user *uarg, bool consume)
{
	struct rga_user_request user;
	struct rk_rga_job *job;
	struct rga_req *tasks;
	int ret;

	if (copy_from_user(&user, uarg, sizeof(user)))
		return ERR_PTR(-EFAULT);

	ret = rk_rga_request_check(&user);
	if (ret)
		return ERR_PTR(ret);

	tasks = memdup_array_user(u64_to_user_ptr(user.task_ptr), user.task_num,
				  sizeof(*tasks));
	if (IS_ERR(tasks))
		job = ERR_CAST(tasks);
	else
		job = rk_rga_job_create(session, &user, tasks, consume);
	if (!IS_ERR(job))
		return job;

	/* From here on only -EFAULT gets out, so keep what it stands for. */
	rk_rga_debug_record(session->rga, RK_RGA_DEBUG_REJECT_CONFIG, NULL, 0,
			    PTR_ERR(job), 0, 0);

	return ERR_PTR(-EFAULT);
}

static long rk_rga_ioctl_request_submit(unsigned long arg,
					struct rk_rga_session *session)
{
	struct rga_user_request __user *uarg = (void __user *)arg;
	struct rk_rga_job *job;
	int ret;

	job = rk_rga_request_to_job(session, uarg, true);
	if (IS_ERR(job))
		return PTR_ERR(job);

	ret = rk_rga_job_submit(session, job,
				(__s32 __user *)&uarg->release_fence_fd);
	rk_rga_job_put(job);
	if (!ret)
		return 0;

	rk_rga_debug_record(session->rga, RK_RGA_DEBUG_REJECT_SUBMIT, NULL, 0,
			    ret, 0, 0);

	return -EFAULT;
}

/* Build the job only to find out whether that works. */
static long rk_rga_ioctl_request_config(unsigned long arg,
					struct rk_rga_session *session)
{
	struct rk_rga_job *job;

	job = rk_rga_request_to_job(session, (void __user *)arg, false);
	if (IS_ERR(job))
		return PTR_ERR(job);
	rk_rga_job_put(job);

	return 0;
}

static long rk_rga_ioctl_request_cancel(unsigned long arg,
					struct rk_rga_session *session)
{
	void *found;
	__u32 id;

	if (copy_from_user(&id, (void __user *)arg, sizeof(id)))
		return -EFAULT;

	mutex_lock(&session->lock);
	found = idr_remove(&session->requests, id);
	mutex_unlock(&session->lock);

	return found ? 0 : -EINVAL;
}

static long rk_rga_ioctl_get_version(struct rk_rga_service *rga,
				     unsigned long arg)
{
	char version[RGA_VERSION_SIZE] = "0.00";
	struct rk_rga_hw *hw;

	mutex_lock(&rga->hw_lock);
	hw = list_first_entry_or_null(&rga->hw_list, struct rk_rga_hw, node);
	if (hw)
		snprintf(version, sizeof(version), "%x.%02x",
			 hw->version.major, hw->version.minor);
	mutex_unlock(&rga->hw_lock);

	if (copy_to_user((void __user *)arg, version, sizeof(version)))
		return -EFAULT;

	return 0;
}

static long rk_rga_ioctl_get_rga2_version(struct rk_rga_service *rga,
					  unsigned long arg)
{
	struct rga_version_t version = {};
	struct rk_rga_hw *hw;
	bool found = false;

	mutex_lock(&rga->hw_lock);
	list_for_each_entry(hw, &rga->hw_list, node) {
		if (hw->core_mask & RK_RGA_CORE_RGA2_MASK) {
			version = hw->version;
			found = true;
			break;
		}
	}
	mutex_unlock(&rga->hw_lock);

	if (!found)
		return -EFAULT;
	if (copy_to_user((void __user *)arg, version.str, sizeof(version.str)))
		return -EFAULT;

	/* BSP/librga compatibility: success is reported as a positive result. */
	return true;
}

static long rk_rga_ioctl_get_hw_versions(struct rk_rga_service *rga,
					 unsigned long arg)
{
	struct rga_hw_versions_t versions = {};
	struct rk_rga_hw *hw;

	mutex_lock(&rga->hw_lock);
	list_for_each_entry(hw, &rga->hw_list, node)
		versions.version[versions.size++] = hw->version;
	mutex_unlock(&rga->hw_lock);

	if (copy_to_user((void __user *)arg, &versions, sizeof(versions)))
		return -EFAULT;

	return true;
}

static long rk_rga_ioctl_get_driver_version(unsigned long arg)
{
	struct rga_version_t version = {
		.major = DRIVER_MAJOR_VERSION,
		.minor = DRIVER_MINOR_VERSION,
		.revision = DRIVER_REVISION_VERSION,
	};

	strscpy((char *)version.str, DRIVER_VERSION, sizeof(version.str));

	if (copy_to_user((void __user *)arg, &version, sizeof(version)))
		return -EFAULT;

	return true;
}

static long rk_rga_ioctl_blit(unsigned long arg, struct rk_rga_session *session,
			      __u32 sync_mode)
{
	const struct rga_user_request request = {
		.task_num = 1,
		.sync_mode = sync_mode,
		.acquire_fence_fd = -1,
	};
	struct rga_req __user *uarg = (void __user *)arg;
	struct rk_rga_job *job;
	struct rga_req *task;
	int ret;

	task = memdup_user(uarg, sizeof(*task));
	if (IS_ERR(task))
		return PTR_ERR(task);

	job = rk_rga_job_create(session, &request, task, false);
	if (IS_ERR(job))
		return PTR_ERR(job);

	ret = rk_rga_job_submit(session, job, &uarg->out_fence_fd);
	rk_rga_job_put(job);

	return ret;
}

VISIBLE_IF_KUNIT long rk_rga_ioctl(struct file *file, unsigned int cmd,
				   unsigned long arg)
{
	struct rk_rga_session *session = file->private_data;

	if (!session)
		return -EINVAL;

	atomic_inc(&session->rga->stats.ioctl_count);

	switch (cmd) {
	case RGA_BLIT_SYNC:
	case RGA_BLIT_ASYNC:
		return rk_rga_ioctl_blit(arg, session, cmd);
	case RGA_CACHE_FLUSH:
	case RGA_FLUSH:
	case RGA2_FLUSH:
	case RGA_GET_RESULT:
	case RGA2_GET_RESULT:
		return 0;
	case RGA_GET_VERSION:
		return rk_rga_ioctl_get_version(session->rga, arg);
	case RGA2_GET_VERSION:
		return rk_rga_ioctl_get_rga2_version(session->rga, arg);
	case RGA_IOC_GET_HW_VERSION:
		return rk_rga_ioctl_get_hw_versions(session->rga, arg);
	case RGA_IOC_GET_DRVIER_VERSION:
		return rk_rga_ioctl_get_driver_version(arg);
	case RGA_IOC_IMPORT_BUFFER:
		return rk_rga_ioctl_import_buffer(arg, session);
	case RGA_IOC_RELEASE_BUFFER:
		return rk_rga_ioctl_release_buffer(arg, session);
	case RGA_IOC_REQUEST_CREATE:
		return rk_rga_ioctl_request_create(arg, session);
	case RGA_IOC_REQUEST_SUBMIT:
		return rk_rga_ioctl_request_submit(arg, session);
	case RGA_IOC_REQUEST_CONFIG:
		return rk_rga_ioctl_request_config(arg, session);
	case RGA_IOC_REQUEST_CANCEL:
		return rk_rga_ioctl_request_cancel(arg, session);
	case RGA_IMPORT_DMA:
	case RGA_RELEASE_DMA:
	default:
		return -EINVAL;
	}
}

static int rk_rga_open(struct inode *inode, struct file *file)
{
	/* misc_open() leaves the miscdevice here. */
	struct rk_rga_service *rga = container_of(file->private_data,
						  struct rk_rga_service,
						  miscdev);
	struct rk_rga_session *session;

	session = kzalloc(sizeof(*session), GFP_KERNEL);
	if (!session)
		return -ENOMEM;

	rk_rga_session_init(session, rga);
	rk_rga_session_link(session);
	file->private_data = session;

	return nonseekable_open(inode, file);
}

VISIBLE_IF_KUNIT int rk_rga_release(struct inode *inode, struct file *file)
{
	struct rk_rga_session *session = file->private_data;
	struct rk_rga_import *import;
	int id;

	if (!session)
		return 0;

	rk_rga_session_unlink(session);
	rk_rga_session_end_jobs(session);

	idr_for_each_entry(&session->imports, import, id)
		rk_rga_import_put(import);
	idr_destroy(&session->imports);
	idr_destroy(&session->requests);
	kfree(session);
	file->private_data = NULL;

	return 0;
}

const struct file_operations rk_rga_fops = {
	.owner		= THIS_MODULE,
	.open		= rk_rga_open,
	.release	= rk_rga_release,
	.unlocked_ioctl	= rk_rga_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl	= rk_rga_ioctl,
#endif
	.llseek		= noop_llseek,
};
