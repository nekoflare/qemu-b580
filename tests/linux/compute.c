// Vulkan in the VM (tests/linux.sh, test=vulkan): a compute shader fills a
// buffer by this computer's own driver for the card (anv), and the CPU works
// out the same. Everything's in whole numbers, so all of them have to be
// equal. The picture goes to the file that's named.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan.h>

enum { W = 256, H = 256 };
static const uint32_t SHADER[] =
#include "compute.spv.h"
    ;

static void done(VkResult r, const char *what) {
  printf("compute: %s: %s\n", r == VK_SUCCESS ? "yes" : "NO", what);
  fflush(stdout);
  if (r == VK_SUCCESS) return;
  printf("compute: it says %d\n", r);
  exit(1);
}
/** What compute.comp does. */
static uint32_t right(int32_t ax, int32_t ay) {
  const int32_t cx = ax * 3 * 4096 / W - 2 * 4096 - 1024, cy = ay * 3 * 4096 / H - 3 * 2048;
  int32_t x = 0, y = 0;
  uint32_t n = 0;
  while (n < 100 && x * x + y * y < 4 * 4096 * 4096) {
    const int32_t next = ((x * x - y * y) >> 12) + cx;
    y = ((2 * x * y) >> 12) + cy;
    x = next;
    n++;
  }
  return n | (uint32_t)(ax ^ ay) << 16;
}

int main(int argc, char **argv) {
  VkInstance instance;
  done(vkCreateInstance(
           &(VkInstanceCreateInfo){.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
                                   .pApplicationInfo = &(VkApplicationInfo){.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
                                                                            .apiVersion = VK_API_VERSION_1_1}},
           NULL, &instance),
       "an instance");
  VkPhysicalDevice all[8], card = VK_NULL_HANDLE;
  uint32_t n = 8;
  vkEnumeratePhysicalDevices(instance, &n, all);
  for (uint32_t i = 0; i < n; i++) {
    VkPhysicalDeviceProperties p;
    vkGetPhysicalDeviceProperties(all[i], &p);
    printf("compute: %s, %04x:%04x, Vulkan %u.%u\n", p.deviceName, p.vendorID, p.deviceID,
           VK_API_VERSION_MAJOR(p.apiVersion), VK_API_VERSION_MINOR(p.apiVersion));
    if (p.vendorID == 0x8086 && p.deviceID == 0xe20b) card = all[i];
  }
  done(card != VK_NULL_HANDLE ? VK_SUCCESS : VK_ERROR_INITIALIZATION_FAILED, "the card is there");

  VkQueueFamilyProperties families[16];
  uint32_t there = 16, family = 0;
  vkGetPhysicalDeviceQueueFamilyProperties(card, &there, families);
  while (family < there && !(families[family].queueFlags & VK_QUEUE_COMPUTE_BIT)) family++;
  VkDevice device = VK_NULL_HANDLE;
  done(family == there
           ? VK_ERROR_INITIALIZATION_FAILED
           : vkCreateDevice(card,
                            &(VkDeviceCreateInfo){
                                .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
                                .queueCreateInfoCount = 1,
                                .pQueueCreateInfos =
                                    &(VkDeviceQueueCreateInfo){.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                                                               .queueFamilyIndex = family,
                                                               .queueCount = 1,
                                                               .pQueuePriorities = &(float){1}}},
                            NULL, &device),
       "a device");
  VkQueue queue;
  vkGetDeviceQueue(device, family, 0, &queue);

  VkBuffer buffer;
  done(vkCreateBuffer(device,
                      &(VkBufferCreateInfo){.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                            .size = W * H * 4,
                                            .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT},
                      NULL, &buffer),
       "a buffer");
  VkMemoryRequirements needs;
  vkGetBufferMemoryRequirements(device, buffer, &needs);
  VkPhysicalDeviceMemoryProperties memories;
  vkGetPhysicalDeviceMemoryProperties(card, &memories);
  const VkMemoryPropertyFlags wanted = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
  uint32_t kind = 0;
  while (kind < memories.memoryTypeCount &&
         (!(needs.memoryTypeBits >> kind & 1) || (memories.memoryTypes[kind].propertyFlags & wanted) != wanted))
    kind++;
  VkDeviceMemory memory;
  uint32_t *seen;
  done(vkAllocateMemory(device,
                        &(VkMemoryAllocateInfo){.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
                                                .allocationSize = needs.size,
                                                .memoryTypeIndex = kind},
                        NULL, &memory),
       "memory");
  done(vkBindBufferMemory(device, buffer, memory, 0), "the buffer is in it");
  done(vkMapMemory(device, memory, 0, VK_WHOLE_SIZE, 0, (void **)&seen), "the CPU has it");
  memset(seen, 0xee, W * H * 4);

  VkShaderModule module;
  done(vkCreateShaderModule(device,
                            &(VkShaderModuleCreateInfo){.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
                                                        .codeSize = sizeof SHADER,
                                                        .pCode = SHADER},
                            NULL, &module),
       "a shader");
  VkDescriptorSetLayout sets;
  vkCreateDescriptorSetLayout(
      device,
      &(VkDescriptorSetLayoutCreateInfo){
          .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
          .bindingCount = 1,
          .pBindings = &(VkDescriptorSetLayoutBinding){.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                                       .descriptorCount = 1,
                                                       .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT}},
      NULL, &sets);
  VkPipelineLayout layout;
  vkCreatePipelineLayout(
      device,
      &(VkPipelineLayoutCreateInfo){.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
                                    .setLayoutCount = 1,
                                    .pSetLayouts = &sets,
                                    .pushConstantRangeCount = 1,
                                    .pPushConstantRanges = &(VkPushConstantRange){VK_SHADER_STAGE_COMPUTE_BIT, 0, 8}},
      NULL, &layout);
  VkPipeline pipeline;
  done(vkCreateComputePipelines(
           device, VK_NULL_HANDLE, 1,
           &(VkComputePipelineCreateInfo){.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
                                          .layout = layout,
                                          .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                                                    .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                                                    .module = module,
                                                    .pName = "main"}},
           NULL, &pipeline),
       "it's compiled");
  VkDescriptorPool pool;
  vkCreateDescriptorPool(
      device,
      &(VkDescriptorPoolCreateInfo){.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
                                    .maxSets = 1,
                                    .poolSizeCount = 1,
                                    .pPoolSizes = &(VkDescriptorPoolSize){VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1}},
      NULL, &pool);
  VkDescriptorSet set;
  done(vkAllocateDescriptorSets(device,
                                &(VkDescriptorSetAllocateInfo){.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
                                                               .descriptorPool = pool,
                                                               .descriptorSetCount = 1,
                                                               .pSetLayouts = &sets},
                                &set),
       "a set of descriptors");
  vkUpdateDescriptorSets(device, 1,
                         &(VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                                 .dstSet = set,
                                                 .descriptorCount = 1,
                                                 .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
                                                 .pBufferInfo = &(VkDescriptorBufferInfo){buffer, 0, VK_WHOLE_SIZE}},
                         0, NULL);

  VkCommandPool commands;
  vkCreateCommandPool(
      device,
      &(VkCommandPoolCreateInfo){.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = family}, NULL,
      &commands);
  VkCommandBuffer list;
  vkAllocateCommandBuffers(device,
                           &(VkCommandBufferAllocateInfo){.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
                                                          .commandPool = commands,
                                                          .commandBufferCount = 1},
                           &list);
  vkBeginCommandBuffer(list, &(VkCommandBufferBeginInfo){.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO});
  vkCmdBindPipeline(list, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
  vkCmdBindDescriptorSets(list, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, NULL);
  vkCmdPushConstants(list, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, 8, (const int32_t[2]){W, H});
  vkCmdDispatch(list, W / 8, H / 8, 1);
  vkCmdPipelineBarrier(list, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1,
                       &(VkMemoryBarrier){.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                                          .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
                                          .dstAccessMask = VK_ACCESS_HOST_READ_BIT},
                       0, NULL, 0, NULL);
  done(vkEndCommandBuffer(list), "commands");
  VkFence fence;
  vkCreateFence(device, &(VkFenceCreateInfo){.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO}, NULL, &fence);
  done(vkQueueSubmit(
           queue, 1,
           &(VkSubmitInfo){.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &list},
           fence),
       "they're on their way");
  done(vkWaitForFences(device, 1, &fence, VK_TRUE, 60ull * 1000 * 1000 * 1000), "they end");

  uint32_t wrong = 0;
  FILE *f = argc > 1 ? fopen(argv[1], "wb") : NULL;
  if (f != NULL) fprintf(f, "P6 %d %d 255\n", W, H);
  for (int y = 0; y < H; y++)
    for (int x = 0; x < W; x++) {
      const uint32_t is = seen[y * W + x];
      if (is != right(x, y) && wrong++ == 0) printf("compute: at %d, %d is %08x, not %08x\n", x, y, is, right(x, y));
      if (f != NULL) fwrite((const uint8_t[3]){(uint8_t)(is * 9), (uint8_t)(is * 5), (uint8_t)(is * 2)}, 3, 1, f);
    }
  if (f != NULL) fclose(f);
  printf("compute: %u of %d numbers are wrong\n", wrong, W * H);
  vkDeviceWaitIdle(device);
  vkDestroyDevice(device, NULL);
  vkDestroyInstance(instance, NULL);
  return wrong != 0;
}
