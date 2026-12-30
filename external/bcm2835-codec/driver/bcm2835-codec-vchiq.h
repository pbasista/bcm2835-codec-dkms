/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef BCM2835_CODEC_VCHIQ_H
#define BCM2835_CODEC_VCHIQ_H

#include <linux/device.h>
#include <linux/types.h>

struct dma_buf;
struct platform_device;
struct vchiq_device;
struct vchiq_instance;
struct rb_sm;
struct rb_sm_buffer;
struct vb2_buffer;

struct rb_codec_bus {
	struct platform_device *supplier;
	struct vchiq_device *audio;
	struct rb_sm *sm;
	struct device_dma_parameters dma_parms;
};

int rb_vchiq_initialise(struct device *dev, struct vchiq_instance **instance);
int rb_sm_start(struct device *dev, struct rb_sm **out);
void rb_sm_stop(struct rb_sm *sm);
int rb_sm_import(struct device *dev, struct dma_buf *dmabuf,
		 struct rb_sm_buffer **out);
u32 rb_sm_handle(struct rb_sm_buffer *buf);
void rb_sm_quarantine(struct rb_sm_buffer *buf);
void rb_sm_free(struct rb_sm_buffer *buf);

int rb_codec_probe(struct device *dev);
void rb_codec_remove(struct device *dev);
int rb_vb2_export(struct vb2_buffer *vb, unsigned int plane,
		  unsigned int flags, struct dma_buf **dmabuf);

#endif
