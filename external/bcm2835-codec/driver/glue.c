// SPDX-License-Identifier: GPL-2.0-only
#include <linux/dma-buf.h>
#include <linux/dma-mapping.h>
#include <linux/fcntl.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/raspberrypi/vchiq.h>
#include <linux/raspberrypi/vchiq_arm.h>
#include <linux/raspberrypi/vchiq_bus.h>
#include <linux/workqueue.h>
#include <media/videobuf2-core.h>

#include "bcm2835-codec-vchiq.h"

#define RB_DRIVER_NAME "bcm2835-codec-external"

static struct platform_device *consumer;
static struct platform_device *supplier;
static int probe_error;

int rb_vb2_export(struct vb2_buffer *vb, unsigned int plane,
		  unsigned int flags, struct dma_buf **dmabuf)
{
	struct vb2_queue *q = vb->vb2_queue;
	struct dma_buf *buf;

	/* Same prerequisites as vb2_core_expbuf(), without allocating an fd. */
	if (q->memory != VB2_MEMORY_MMAP || !q->mem_ops->get_dmabuf ||
	    flags & ~(O_CLOEXEC | O_ACCMODE) || vb->type != q->type ||
	    plane >= vb->num_planes || vb2_fileio_is_active(q))
		return -EINVAL;

	buf = q->mem_ops->get_dmabuf(vb, vb->planes[plane].mem_priv,
				     flags & O_ACCMODE);
	if (IS_ERR_OR_NULL(buf))
		return -EINVAL;
	*dmabuf = buf;
	return 0;
}

int rb_vchiq_initialise(struct device *dev, struct vchiq_instance **instance)
{
	struct rb_codec_bus *bus = dev_get_platdata(dev);

	/* Use the public VCHIQ child and management types from the stock headers. */
	return vchiq_initialise(&bus->audio->drv_mgmt->state, instance);
}

struct rb_services_work {
	struct work_struct work;
	struct device *dev;
	bool stopping;
	int ret;
};

static void rb_services(struct work_struct *work)
{
	struct rb_services_work *job = container_of(work, struct rb_services_work, work);
	struct rb_codec_bus *bus = dev_get_platdata(job->dev);

	if (!job->stopping) {
		job->ret = rb_sm_start(job->dev, &bus->sm);
		if (job->ret)
			return;
		job->ret = rb_codec_probe(job->dev);
		if (!job->ret)
			return;
	} else {
		rb_codec_remove(job->dev);
	}
	rb_sm_stop(bus->sm);
	bus->sm = NULL;
}

static int rb_run_services(struct device *dev, bool stopping)
{
	struct rb_services_work job = { .dev = dev, .stopping = stopping };

	/* Stock VCHIQ close waits are interruptible. Do not let a signal to
	 * modprobe or rmmod abort teardown while callbacks still exist.
	 */
	INIT_WORK_ONSTACK(&job.work, rb_services);
	schedule_work(&job.work);
	flush_work(&job.work);
	destroy_work_on_stack(&job.work);
	return job.ret;
}

static int rb_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct rb_codec_bus *bus = dev_get_platdata(dev);
	struct device *parent = &bus->supplier->dev;
	struct device *child;
	int ret;

	/* The managed link also makes supplier removal unbind us first. */
	if (!device_link_add(dev, parent, DL_FLAG_AUTOREMOVE_CONSUMER)) {
		ret = -ENOMEM;
		goto fail;
	}

	/* A supplier unbinding in parallel may hold its device lock while
	 * waiting for this probe, so do not block acquiring that lock.
	 */
	if (!device_trylock(parent)) {
		ret = -EBUSY;
		goto fail;
	}
	if (!device_is_bound(parent) || strcmp(dev_driver_string(parent), "bcm2835_vchiq")) {
		ret = -ENODEV;
		goto unlock_parent;
	}

	child = device_find_child_by_name(parent, "bcm2835-codec");
	if (!child)
		child = device_find_child_by_name(parent, "vcsm-cma");
	if (child) {
		put_device(child);
		ret = -EBUSY;
		goto unlock_parent;
	}

	child = device_find_child_by_name(parent, "bcm2835-audio");
	if (!child) {
		ret = -ENODEV;
		goto unlock_parent;
	}
	device_unlock(parent);
	if (!child->bus || strcmp(child->bus->name, "vchiq-bus")) {
		ret = -ENODEV;
		goto put_child;
	}
	bus->audio = to_vchiq_device(child);
	if (!bus->audio->drv_mgmt) {
		ret = -ENODEV;
		goto put_child;
	}

	/* Inherit the actual supplier's DMA translation, not its DMA ops. */
	dev->dma_parms = &bus->dma_parms;
	ret = of_dma_configure(dev, parent->of_node, true);
	if (ret)
		goto put_child;
	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret)
		goto put_child;
	dma_set_max_seg_size(dev, 0x3fffffff);

	ret = rb_run_services(dev, false);
	if (!ret)
		return 0;
put_child:
	bus->audio = NULL;
	put_device(child);
	goto fail;
unlock_parent:
	device_unlock(parent);
fail:
	probe_error = ret;
	return dev_err_probe(dev, ret, "could not attach to stock VideoCore services\n");
}

static void rb_remove(struct platform_device *pdev)
{
	struct rb_codec_bus *bus = dev_get_platdata(&pdev->dev);

	rb_run_services(&pdev->dev, true);
	put_device(&bus->audio->dev);
	bus->audio = NULL;
}

static struct platform_driver rb_driver = {
	.remove = rb_remove,
	.driver = {
		.name = RB_DRIVER_NAME,
		.suppress_bind_attrs = true,
	},
};

static int __init rb_init(void)
{
	struct platform_device_info info = {
		.name = RB_DRIVER_NAME,
		.id = PLATFORM_DEVID_NONE,
		.dma_mask = DMA_BIT_MASK(32),
	};
	struct rb_codec_bus bus = {};
	struct device_node *node;
	int ret;

	if (!of_machine_is_compatible("brcm,bcm2837"))
		return -ENODEV;

	node = of_find_compatible_node(NULL, NULL, "brcm,bcm2836-vchiq");
	if (!node)
		node = of_find_compatible_node(NULL, NULL, "brcm,bcm2835-vchiq");
	if (!node)
		return -ENODEV;
	supplier = of_find_device_by_node(node);
	of_node_put(node);
	if (!supplier)
		return -ENODEV;

	bus.supplier = supplier;
	info.data = &bus;
	info.size_data = sizeof(bus);
	consumer = platform_device_register_full(&info);
	if (IS_ERR(consumer)) {
		ret = PTR_ERR(consumer);
		goto put_supplier;
	}

	/* Probe synchronously and never leave a deferred firmware callback. */
	ret = platform_driver_probe(&rb_driver, rb_probe);
	if (!ret)
		return 0;

	platform_device_unregister(consumer);
	if (probe_error)
		ret = probe_error;
put_supplier:
	put_device(&supplier->dev);
	return ret;
}
module_init(rb_init);

static void __exit rb_exit(void)
{
	platform_device_unregister(consumer);
	platform_driver_unregister(&rb_driver);
	put_device(&supplier->dev);
}
module_exit(rb_exit);

MODULE_DESCRIPTION("BCM2837 V4L2 hardware video decoder on stock VCHIQ");
MODULE_AUTHOR("Dave Stevenson and Raspberry Pi downstream kernel contributors");
MODULE_LICENSE("GPL");
MODULE_IMPORT_NS("DMA_BUF");
