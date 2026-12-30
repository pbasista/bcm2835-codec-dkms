// SPDX-License-Identifier: GPL-2.0-only
/*
 * VideoCore SMEM transport and DMA-BUF importer for the external codec.
 * Firmware ABI inherited from Raspberry Pi's vc-sm-cma driver.
 * Copyright (c) 2018 Raspberry Pi (Trading) Ltd.
 */
#include <linux/atomic.h>
#include <linux/completion.h>
#include <linux/dma-buf.h>
#include <linux/dma-mapping.h>
#include <linux/log2.h>
#include <linux/mempool.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/raspberrypi/vchiq.h>
#include <linux/raspberrypi/vchiq_arm.h>
#include <linux/refcount.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>
#include <linux/workqueue.h>
#include <linux/xarray.h>

#include "bcm2835-codec-vchiq.h"
#include "vc_sm_defs.h"

#define RB_SM_TIMEOUT (5 * HZ)
#define RB_SM_EVENT BIT(31)

struct rb_sm {
	struct device *dev;
	struct vchiq_instance *vchiq;
	unsigned int service;
	struct workqueue_struct *workqueue;
	mempool_t requests;
	struct xarray buffers;
	u32 next_buffer_id;
	atomic_t transactions;
	struct mutex import_lock;
	spinlock_t reply_lock;
	u32 expected_reply;
	struct vc_sm_import_result reply;
	struct completion import_reply;
	struct completion version_reply;
	bool version_accepted;
	bool failed;
	bool stopping;
};

struct rb_sm_buffer {
	struct rb_sm *sm;
	refcount_t refs;
	struct work_struct released;
	struct dma_buf *dmabuf;
	struct dma_buf_attachment *attachment;
	struct sg_table *sgt;
	void *cpu_addr;
	dma_addr_t dma_addr;
	size_t size;
	u32 id;
	u32 handle;
	bool quarantined;
};

struct rb_sm_request {
	struct work_struct work;
	struct rb_sm *sm;
	struct vc_sm_vc_mem_request request;
};

static bool rb_sm_has_alias(dma_addr_t addr)
{
	return !upper_32_bits(addr) && (addr & BIT(31));
}

static u32 rb_sm_transaction(struct rb_sm *sm)
{
	return atomic_inc_return(&sm->transactions) & ~RB_SM_EVENT;
}

static int rb_sm_send(struct rb_sm *sm, enum vc_sm_msg_type type, u32 transaction,
		      const void *body, size_t size)
{
	struct {
		u32 type;
		u32 transaction;
		u8 data[VC_SM_MAX_MSG_LEN];
	} packet;
	int ret;

	packet.type = type;
	packet.transaction = transaction;
	memcpy(packet.data, body, size);
	ret = vchiq_use_service(sm->vchiq, sm->service);
	if (ret)
		return ret;
	ret = vchiq_queue_kernel_message(sm->vchiq, sm->service, &packet,
					offsetof(typeof(packet), data) + size);
	vchiq_release_service(sm->vchiq, sm->service);
	return ret;
}

static void rb_sm_buffer_put(struct rb_sm_buffer *buf)
{
	if (!refcount_dec_and_test(&buf->refs))
		return;

	if (buf->dmabuf) {
		if (buf->sgt)
			dma_buf_unmap_attachment_unlocked(buf->attachment, buf->sgt,
							 DMA_BIDIRECTIONAL);
		if (buf->attachment)
			dma_buf_detach(buf->dmabuf, buf->attachment);
		dma_buf_put(buf->dmabuf);
	} else if (buf->cpu_addr) {
		dma_free_coherent(buf->sm->dev, buf->size, buf->cpu_addr, buf->dma_addr);
	}
	if (buf->quarantined)
		module_put(THIS_MODULE);
	kfree(buf);
}

/*
 * Missing ownership acknowledgement is not consent to free the mapping.
 * Transfer the caller's reference to the existing RELEASED protocol without
 * sending FREE. Keep the driver's DMA translation alive even if userspace
 * tries to unload it after the decoder has stopped responding. A late RELEASED
 * balances the pin; a permanently failed peer requires a board reset.
 */
void rb_sm_quarantine(struct rb_sm_buffer *buf)
{
	__module_get(THIS_MODULE);
	buf->quarantined = true;
	rb_sm_buffer_put(buf);
}

static void rb_sm_released(struct work_struct *work)
{
	rb_sm_buffer_put(container_of(work, struct rb_sm_buffer, released));
}

static struct rb_sm_buffer *rb_sm_buffer_new(struct rb_sm *sm)
{
	struct rb_sm_buffer *buf = kzalloc_obj(*buf);

	if (buf) {
		buf->sm = sm;
		refcount_set(&buf->refs, 1);
		INIT_WORK(&buf->released, rb_sm_released);
	}
	return buf;
}

static int rb_sm_publish(struct rb_sm_buffer *buf)
{
	struct rb_sm *sm = buf->sm;
	int ret;

	/* The registry owns a reference until firmware's RELEASED notification. */
	refcount_inc(&buf->refs);
	ret = xa_alloc_cyclic(&sm->buffers, &buf->id, buf, XA_LIMIT(1, INT_MAX),
			      &sm->next_buffer_id, GFP_KERNEL);
	if (ret < 0) {
		rb_sm_buffer_put(buf);
		return ret;
	}
	return 0;
}

static void rb_sm_drop_registry(struct rb_sm *sm, u32 id)
{
	struct rb_sm_buffer *buf = xa_erase(&sm->buffers, id);

	if (buf)
		rb_sm_buffer_put(buf);
}

static void rb_sm_host_alloc(struct work_struct *work)
{
	struct rb_sm_request *job = container_of(work, struct rb_sm_request, work);
	const struct vc_sm_vc_mem_request *request = &job->request;
	struct vc_sm_vc_mem_request_result reply = { .trans_id = request->trans_id };
	struct rb_sm *sm = job->sm;
	struct rb_sm_buffer *buf = NULL;
	u64 size;
	int ret;

	if (READ_ONCE(sm->stopping))
		goto done;

	if (!request->size || (request->align && !is_power_of_2(request->align)))
		goto respond;
	size = ALIGN((u64)request->size, max_t(u32, PAGE_SIZE, request->align));
	if (size > U32_MAX)
		goto respond;

	buf = rb_sm_buffer_new(sm);
	if (!buf)
		goto respond;
	buf->size = size;
	buf->handle = request->vc_handle;
	buf->cpu_addr = dma_alloc_coherent(sm->dev, buf->size, &buf->dma_addr, GFP_KERNEL);
	if (!buf->cpu_addr || !rb_sm_has_alias(buf->dma_addr) || rb_sm_publish(buf))
		goto respond;
	reply.addr = buf->dma_addr;
	reply.kernel_id = buf->id;

respond:
	ret = rb_sm_send(sm, VC_SM_MSG_TYPE_VC_MEM_REQUEST_REPLY, rb_sm_transaction(sm),
			 &reply, sizeof(reply));
	if (ret && reply.kernel_id)
		rb_sm_drop_registry(sm, reply.kernel_id);
	if (buf)
		rb_sm_buffer_put(buf);
done:
	mempool_free(job, &sm->requests);
}

static void rb_sm_event(struct rb_sm *sm, struct vchiq_header *header, u32 type)
{
	struct rb_sm_buffer *buf;
	struct rb_sm_request *job;
	const struct vc_sm_released *released;

	switch (type) {
	case VC_SM_MSG_TYPE_CLIENT_VERSION:
		WRITE_ONCE(sm->version_accepted, true);
		complete(&sm->version_reply);
		break;
	case VC_SM_MSG_TYPE_RELEASED:
		if (header->size < sizeof(*released))
			break;
		released = (const void *)header->data;
		buf = xa_erase(&sm->buffers, released->kernel_id);
		if (buf)
			queue_work(sm->workqueue, &buf->released);
		break;
	case VC_SM_MSG_TYPE_VC_MEM_REQUEST:
		if (header->size < sizeof(job->request) || READ_ONCE(sm->stopping))
			break;
		job = mempool_alloc(&sm->requests, GFP_KERNEL);
		job->sm = sm;
		memcpy(&job->request, header->data, sizeof(job->request));
		INIT_WORK(&job->work, rb_sm_host_alloc);
		queue_work(sm->workqueue, &job->work);
		break;
	}
}

static int rb_sm_rx(struct vchiq_instance *instance, enum vchiq_reason reason,
		    struct vchiq_header *header, unsigned int service,
		    void *userdata, void __user *cb_userdata)
{
	struct rb_sm *sm = vchiq_get_service_userdata(instance, service);
	u32 transaction;

	if (reason == VCHIQ_SERVICE_CLOSED && sm) {
		WRITE_ONCE(sm->failed, true);
		complete(&sm->import_reply);
		complete(&sm->version_reply);
	}
	if (reason != VCHIQ_MESSAGE_AVAILABLE)
		return 0;
	if (!sm || header->size < sizeof(transaction))
		goto release_msg;

	memcpy(&transaction, header->data, sizeof(transaction));
	if (transaction & RB_SM_EVENT) {
		rb_sm_event(sm, header, transaction & ~RB_SM_EVENT);
	} else {
		spin_lock(&sm->reply_lock);
		if (sm->expected_reply == transaction && header->size >= sizeof(sm->reply)) {
			memcpy(&sm->reply, header->data, sizeof(sm->reply));
			complete(&sm->import_reply);
		}
		spin_unlock(&sm->reply_lock);
	}
release_msg:
	vchiq_release_message(instance, service, header);
	return 0;
}

int rb_sm_start(struct device *dev, struct rb_sm **out)
{
	struct vchiq_service_params_kernel params = {
		.fourcc = VCHIQ_MAKE_FOURCC('S', 'M', 'E', 'M'),
		.version = 1,
		.version_min = 0,
		.callback = rb_sm_rx,
	};
	const struct vc_sm_version version = { .version = 2 };
	struct rb_sm *sm;
	int ret;

	sm = kzalloc_obj(*sm);
	if (!sm)
		return -ENOMEM;
	sm->dev = dev;
	mutex_init(&sm->import_lock);
	spin_lock_init(&sm->reply_lock);
	init_completion(&sm->import_reply);
	init_completion(&sm->version_reply);
	xa_init_flags(&sm->buffers, XA_FLAGS_ALLOC1);
	ret = mempool_init_kmalloc_pool(&sm->requests, 8, sizeof(struct rb_sm_request));
	if (ret)
		goto err_free;
	sm->workqueue = alloc_ordered_workqueue("bcm2835-codec-sm", WQ_MEM_RECLAIM);
	if (!sm->workqueue) {
		ret = -ENOMEM;
		goto err_pool;
	}
	ret = rb_vchiq_initialise(dev, &sm->vchiq);
	if (ret)
		goto err_queue;
	ret = vchiq_connect(sm->vchiq);
	if (ret)
		goto err_shutdown;

	params.userdata = sm;
	ret = vchiq_open_service(sm->vchiq, &params, &sm->service);
	if (ret)
		goto err_shutdown;
	vchiq_release_service(sm->vchiq, sm->service);

	ret = rb_sm_send(sm, VC_SM_MSG_TYPE_CLIENT_VERSION, rb_sm_transaction(sm),
			 &version, sizeof(version));
	if (!ret && (!wait_for_completion_timeout(&sm->version_reply, RB_SM_TIMEOUT) ||
		     !READ_ONCE(sm->version_accepted)))
		ret = -EPROTONOSUPPORT;
	if (ret) {
		rb_sm_stop(sm);
		return dev_err_probe(dev, ret, "VideoCore SMEM v2 negotiation failed\n");
	}
	*out = sm;
	return 0;

err_shutdown:
	vchiq_shutdown(sm->vchiq);
err_queue:
	destroy_workqueue(sm->workqueue);
err_pool:
	mempool_exit(&sm->requests);
err_free:
	kfree(sm);
	return ret;
}

void rb_sm_stop(struct rb_sm *sm)
{
	struct rb_sm_buffer *buf;
	unsigned long id;

	WRITE_ONCE(sm->stopping, true);
	flush_workqueue(sm->workqueue);
	vchiq_use_service(sm->vchiq, sm->service);
	vchiq_close_service(sm->vchiq, sm->service);
	vchiq_shutdown(sm->vchiq);
	destroy_workqueue(sm->workqueue);

	/* The closed firmware service can no longer use or acknowledge buffers. */
	xa_for_each(&sm->buffers, id, buf)
		rb_sm_drop_registry(sm, id);
	xa_destroy(&sm->buffers);
	mempool_exit(&sm->requests);
	kfree(sm);
}

int rb_sm_import(struct device *dev, struct dma_buf *dmabuf, struct rb_sm_buffer **out)
{
	struct rb_codec_bus *bus = dev_get_platdata(dev);
	struct rb_sm *sm = bus->sm;
	struct vc_sm_import import = { .type = VC_SM_ALLOC_NON_CACHED };
	struct rb_sm_buffer *buf;
	u32 id;
	int ret;

	if (READ_ONCE(sm->failed))
		return -ENOTCONN;
	buf = rb_sm_buffer_new(sm);
	if (!buf)
		return -ENOMEM;
	get_dma_buf(dmabuf);
	buf->dmabuf = dmabuf;
	buf->attachment = dma_buf_attach(dmabuf, dev);
	if (IS_ERR(buf->attachment)) {
		ret = PTR_ERR(buf->attachment);
		buf->attachment = NULL;
		goto out_put;
	}
	buf->sgt = dma_buf_map_attachment_unlocked(buf->attachment, DMA_BIDIRECTIONAL);
	if (IS_ERR(buf->sgt)) {
		ret = PTR_ERR(buf->sgt);
		buf->sgt = NULL;
		goto out_put;
	}
	buf->dma_addr = sg_dma_address(buf->sgt->sgl);
	if (buf->sgt->nents != 1 || !rb_sm_has_alias(buf->dma_addr) ||
	    sg_dma_len(buf->sgt->sgl) < dmabuf->size) {
		ret = -ERANGE;
		goto out_put;
	}
	ret = rb_sm_publish(buf);
	if (ret)
		goto out_put;

	import.addr = buf->dma_addr;
	import.size = sg_dma_len(buf->sgt->sgl);
	import.allocator = current->tgid;
	import.kernel_id = buf->id;
	strscpy(import.name, "bcm2835-codec", sizeof(import.name));

	mutex_lock(&sm->import_lock);
	if (READ_ONCE(sm->failed)) {
		ret = -ENOTCONN;
		goto out_unlock;
	}
	id = rb_sm_transaction(sm);
	spin_lock(&sm->reply_lock);
	sm->expected_reply = id;
	memset(&sm->reply, 0, sizeof(sm->reply));
	reinit_completion(&sm->import_reply);
	spin_unlock(&sm->reply_lock);

	ret = rb_sm_send(sm, VC_SM_MSG_TYPE_IMPORT, id, &import, sizeof(import));
	if (!ret)
		wait_for_completion_timeout(&sm->import_reply, RB_SM_TIMEOUT);
	spin_lock(&sm->reply_lock);
	sm->expected_reply = 0;
	buf->handle = sm->reply.res_handle;
	if (!ret && sm->reply.trans_id != id) {
		/* The import may have reached VideoCore even if its reply did not. */
		WRITE_ONCE(sm->failed, true);
		spin_unlock(&sm->reply_lock);
		mutex_unlock(&sm->import_lock);
		rb_sm_quarantine(buf);
		return -ETIMEDOUT;
	}
	spin_unlock(&sm->reply_lock);
	if (!ret && buf->handle) {
		mutex_unlock(&sm->import_lock);
		*out = buf;
		return 0;
	}
	if (!ret)
		ret = -ENOMEM;

out_unlock:
	mutex_unlock(&sm->import_lock);
	rb_sm_drop_registry(sm, buf->id);
out_put:
	rb_sm_buffer_put(buf);
	return ret;
}

u32 rb_sm_handle(struct rb_sm_buffer *buf)
{
	return buf->handle;
}

void rb_sm_free(struct rb_sm_buffer *buf)
{
	struct rb_sm *sm = buf->sm;
	const struct vc_sm_free_t release = { .res_handle = buf->handle };
	int ret;

	ret = rb_sm_send(sm, VC_SM_MSG_TYPE_FREE, rb_sm_transaction(sm), &release, sizeof(release));
	if (ret) {
		dev_warn(sm->dev, "VideoCore buffer release failed: %d\n", ret);
		rb_sm_quarantine(buf);
		return;
	}
	rb_sm_buffer_put(buf);
}
