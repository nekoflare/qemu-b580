// Copies of the textures that programs read by themselves, in the GPU's own
// memory: gpu_image.c. For one of the host's threads at a time, while no
// dispatch runs.
#pragma once
#include "gpu_device.h"

struct gpu_images;
struct worker;
struct gpu_images *gpu_images_new(struct card *c, struct gpu_device *d);
void gpu_images_free(struct gpu_images *a);
/**
 * Where the GPU has a copy of so many bytes of the guest's, from the beginning of a page on, for a dispatch that comes after
 * gpu_images_go(). 0: it hasn't, as it isn't worth it (yet) for so many pixels as are drawn with it, or some of it isn't there. epoch:
 * another one says that memory may have been written since.
 */
u64 gpu_image_of(struct gpu_images *a, const struct space *s, u64 from, u64 bytes, u64 epoch, u64 pixels);
/** All that were asked for since the last time are made what memory has now. false: they aren't. */
bool gpu_images_go(struct gpu_images *a, struct worker *w);
u64 gpu_images_copied(const struct gpu_images *a);
