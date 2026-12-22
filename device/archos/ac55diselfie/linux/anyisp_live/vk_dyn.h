#ifndef VK_DYN_H
#define VK_DYN_H

#define VK_NO_PROTOTYPES
#include <dlfcn.h>
#include <stdio.h>
#include <vulkan/vulkan.h>

static PFN_vkGetInstanceProcAddr pfn_gipa;
static PFN_vkCreateInstance p_vkCreateInstance;
static PFN_vkDestroyInstance p_vkDestroyInstance;
static PFN_vkEnumeratePhysicalDevices p_vkEnumeratePhysicalDevices;
static PFN_vkGetPhysicalDeviceProperties p_vkGetPhysicalDeviceProperties;
static PFN_vkGetPhysicalDeviceQueueFamilyProperties p_vkGetPhysicalDeviceQueueFamilyProperties;
static PFN_vkGetPhysicalDeviceMemoryProperties p_vkGetPhysicalDeviceMemoryProperties;
static PFN_vkEnumerateDeviceExtensionProperties p_vkEnumerateDeviceExtensionProperties;
static PFN_vkCreateDevice p_vkCreateDevice;
static PFN_vkGetDeviceProcAddr p_vkGetDeviceProcAddr;

static PFN_vkDestroyDevice p_vkDestroyDevice;
static PFN_vkGetDeviceQueue p_vkGetDeviceQueue;
static PFN_vkDeviceWaitIdle p_vkDeviceWaitIdle;
static PFN_vkCreateCommandPool p_vkCreateCommandPool;
static PFN_vkDestroyCommandPool p_vkDestroyCommandPool;
static PFN_vkAllocateCommandBuffers p_vkAllocateCommandBuffers;
static PFN_vkResetCommandBuffer p_vkResetCommandBuffer;
static PFN_vkBeginCommandBuffer p_vkBeginCommandBuffer;
static PFN_vkEndCommandBuffer p_vkEndCommandBuffer;
static PFN_vkCreateFence p_vkCreateFence;
static PFN_vkDestroyFence p_vkDestroyFence;
static PFN_vkResetFences p_vkResetFences;
static PFN_vkWaitForFences p_vkWaitForFences;
static PFN_vkQueueSubmit p_vkQueueSubmit;
static PFN_vkCreateSampler p_vkCreateSampler;
static PFN_vkDestroySampler p_vkDestroySampler;
static PFN_vkCreateImage p_vkCreateImage;
static PFN_vkDestroyImage p_vkDestroyImage;
static PFN_vkGetImageMemoryRequirements p_vkGetImageMemoryRequirements;
static PFN_vkBindImageMemory p_vkBindImageMemory;
static PFN_vkCreateImageView p_vkCreateImageView;
static PFN_vkDestroyImageView p_vkDestroyImageView;
static PFN_vkCreateBuffer p_vkCreateBuffer;
static PFN_vkDestroyBuffer p_vkDestroyBuffer;
static PFN_vkGetBufferMemoryRequirements p_vkGetBufferMemoryRequirements;
static PFN_vkBindBufferMemory p_vkBindBufferMemory;
static PFN_vkAllocateMemory p_vkAllocateMemory;
static PFN_vkFreeMemory p_vkFreeMemory;
static PFN_vkMapMemory p_vkMapMemory;
static PFN_vkUnmapMemory p_vkUnmapMemory;
static PFN_vkCreateDescriptorSetLayout p_vkCreateDescriptorSetLayout;
static PFN_vkDestroyDescriptorSetLayout p_vkDestroyDescriptorSetLayout;
static PFN_vkCreatePipelineLayout p_vkCreatePipelineLayout;
static PFN_vkDestroyPipelineLayout p_vkDestroyPipelineLayout;
static PFN_vkCreateShaderModule p_vkCreateShaderModule;
static PFN_vkDestroyShaderModule p_vkDestroyShaderModule;
static PFN_vkCreateComputePipelines p_vkCreateComputePipelines;
static PFN_vkDestroyPipeline p_vkDestroyPipeline;
static PFN_vkCreateDescriptorPool p_vkCreateDescriptorPool;
static PFN_vkDestroyDescriptorPool p_vkDestroyDescriptorPool;
static PFN_vkAllocateDescriptorSets p_vkAllocateDescriptorSets;
static PFN_vkUpdateDescriptorSets p_vkUpdateDescriptorSets;
static PFN_vkCmdPipelineBarrier p_vkCmdPipelineBarrier;
static PFN_vkCmdCopyBufferToImage p_vkCmdCopyBufferToImage;
static PFN_vkCmdCopyImageToBuffer p_vkCmdCopyImageToBuffer;
static PFN_vkCmdBindPipeline p_vkCmdBindPipeline;
static PFN_vkCmdBindDescriptorSets p_vkCmdBindDescriptorSets;
static PFN_vkCmdPushConstants p_vkCmdPushConstants;
static PFN_vkCmdDispatch p_vkCmdDispatch;
static PFN_vkCreateRenderPass p_vkCreateRenderPass;
static PFN_vkDestroyRenderPass p_vkDestroyRenderPass;
static PFN_vkCreateFramebuffer p_vkCreateFramebuffer;
static PFN_vkDestroyFramebuffer p_vkDestroyFramebuffer;
static PFN_vkCreateGraphicsPipelines p_vkCreateGraphicsPipelines;
static PFN_vkCmdBeginRenderPass p_vkCmdBeginRenderPass;
static PFN_vkCmdEndRenderPass p_vkCmdEndRenderPass;
static PFN_vkCmdDraw p_vkCmdDraw;
static PFN_vkGetImageSubresourceLayout p_vkGetImageSubresourceLayout;

static int vk_dyn_load_global(void) {
    void *h = dlopen("/tmp/vk/libvulkan_freedreno.so", RTLD_NOW | RTLD_LOCAL);
    if (!h) {
        fprintf(stderr, "[vk] dlopen failed: %s\n", dlerror());
        return -1;
    }
    pfn_gipa = (PFN_vkGetInstanceProcAddr)dlsym(h, "vk_icdGetInstanceProcAddr");
    if (!pfn_gipa) return -1;
    p_vkCreateInstance = (PFN_vkCreateInstance)pfn_gipa(VK_NULL_HANDLE, "vkCreateInstance");
    return p_vkCreateInstance ? 0 : -1;
}

#define LD_I(fn) p_##fn = (PFN_##fn)pfn_gipa(inst, #fn)
static void vk_dyn_load_instance(VkInstance inst) {
    LD_I(vkDestroyInstance);
    LD_I(vkEnumeratePhysicalDevices);
    LD_I(vkGetPhysicalDeviceProperties);
    LD_I(vkGetPhysicalDeviceQueueFamilyProperties);
    LD_I(vkGetPhysicalDeviceMemoryProperties);
    LD_I(vkEnumerateDeviceExtensionProperties);
    LD_I(vkCreateDevice);
    LD_I(vkGetDeviceProcAddr);
}
#undef LD_I

#define LD_D(fn) p_##fn = (PFN_##fn)p_vkGetDeviceProcAddr(dev, #fn)
static void vk_dyn_load_device(VkDevice dev) {
    LD_D(vkDestroyDevice);
    LD_D(vkGetDeviceQueue);
    LD_D(vkDeviceWaitIdle);
    LD_D(vkCreateCommandPool);
    LD_D(vkDestroyCommandPool);
    LD_D(vkAllocateCommandBuffers);
    LD_D(vkResetCommandBuffer);
    LD_D(vkBeginCommandBuffer);
    LD_D(vkEndCommandBuffer);
    LD_D(vkCreateFence);
    LD_D(vkDestroyFence);
    LD_D(vkResetFences);
    LD_D(vkWaitForFences);
    LD_D(vkQueueSubmit);
    LD_D(vkCreateSampler);
    LD_D(vkDestroySampler);
    LD_D(vkCreateImage);
    LD_D(vkDestroyImage);
    LD_D(vkGetImageMemoryRequirements);
    LD_D(vkBindImageMemory);
    LD_D(vkCreateImageView);
    LD_D(vkDestroyImageView);
    LD_D(vkCreateBuffer);
    LD_D(vkDestroyBuffer);
    LD_D(vkGetBufferMemoryRequirements);
    LD_D(vkBindBufferMemory);
    LD_D(vkAllocateMemory);
    LD_D(vkFreeMemory);
    LD_D(vkMapMemory);
    LD_D(vkUnmapMemory);
    LD_D(vkCreateDescriptorSetLayout);
    LD_D(vkDestroyDescriptorSetLayout);
    LD_D(vkCreatePipelineLayout);
    LD_D(vkDestroyPipelineLayout);
    LD_D(vkCreateShaderModule);
    LD_D(vkDestroyShaderModule);
    LD_D(vkCreateComputePipelines);
    LD_D(vkDestroyPipeline);
    LD_D(vkCreateDescriptorPool);
    LD_D(vkDestroyDescriptorPool);
    LD_D(vkAllocateDescriptorSets);
    LD_D(vkUpdateDescriptorSets);
    LD_D(vkCmdPipelineBarrier);
    LD_D(vkCmdCopyBufferToImage);
    LD_D(vkCmdCopyImageToBuffer);
    LD_D(vkCmdBindPipeline);
    LD_D(vkCmdBindDescriptorSets);
    LD_D(vkCmdPushConstants);
    LD_D(vkCmdDispatch);
    LD_D(vkCreateRenderPass);
    LD_D(vkDestroyRenderPass);
    LD_D(vkCreateFramebuffer);
    LD_D(vkDestroyFramebuffer);
    LD_D(vkCreateGraphicsPipelines);
    LD_D(vkCmdBeginRenderPass);
    LD_D(vkCmdEndRenderPass);
    LD_D(vkCmdDraw);
    LD_D(vkGetImageSubresourceLayout);
}
#undef LD_D

#define vkCreateInstance p_vkCreateInstance
#define vkDestroyInstance p_vkDestroyInstance
#define vkEnumeratePhysicalDevices p_vkEnumeratePhysicalDevices
#define vkGetPhysicalDeviceProperties p_vkGetPhysicalDeviceProperties
#define vkGetPhysicalDeviceQueueFamilyProperties p_vkGetPhysicalDeviceQueueFamilyProperties
#define vkGetPhysicalDeviceMemoryProperties p_vkGetPhysicalDeviceMemoryProperties
#define vkEnumerateDeviceExtensionProperties p_vkEnumerateDeviceExtensionProperties
#define vkCreateDevice p_vkCreateDevice
#define vkGetDeviceProcAddr p_vkGetDeviceProcAddr
#define vkDestroyDevice p_vkDestroyDevice
#define vkGetDeviceQueue p_vkGetDeviceQueue
#define vkDeviceWaitIdle p_vkDeviceWaitIdle
#define vkCreateCommandPool p_vkCreateCommandPool
#define vkDestroyCommandPool p_vkDestroyCommandPool
#define vkAllocateCommandBuffers p_vkAllocateCommandBuffers
#define vkResetCommandBuffer p_vkResetCommandBuffer
#define vkBeginCommandBuffer p_vkBeginCommandBuffer
#define vkEndCommandBuffer p_vkEndCommandBuffer
#define vkCreateFence p_vkCreateFence
#define vkDestroyFence p_vkDestroyFence
#define vkResetFences p_vkResetFences
#define vkWaitForFences p_vkWaitForFences
#define vkQueueSubmit p_vkQueueSubmit
#define vkCreateSampler p_vkCreateSampler
#define vkDestroySampler p_vkDestroySampler
#define vkCreateImage p_vkCreateImage
#define vkDestroyImage p_vkDestroyImage
#define vkGetImageMemoryRequirements p_vkGetImageMemoryRequirements
#define vkBindImageMemory p_vkBindImageMemory
#define vkCreateImageView p_vkCreateImageView
#define vkDestroyImageView p_vkDestroyImageView
#define vkCreateBuffer p_vkCreateBuffer
#define vkDestroyBuffer p_vkDestroyBuffer
#define vkGetBufferMemoryRequirements p_vkGetBufferMemoryRequirements
#define vkBindBufferMemory p_vkBindBufferMemory
#define vkAllocateMemory p_vkAllocateMemory
#define vkFreeMemory p_vkFreeMemory
#define vkMapMemory p_vkMapMemory
#define vkUnmapMemory p_vkUnmapMemory
#define vkCreateDescriptorSetLayout p_vkCreateDescriptorSetLayout
#define vkDestroyDescriptorSetLayout p_vkDestroyDescriptorSetLayout
#define vkCreatePipelineLayout p_vkCreatePipelineLayout
#define vkDestroyPipelineLayout p_vkDestroyPipelineLayout
#define vkCreateShaderModule p_vkCreateShaderModule
#define vkDestroyShaderModule p_vkDestroyShaderModule
#define vkCreateComputePipelines p_vkCreateComputePipelines
#define vkDestroyPipeline p_vkDestroyPipeline
#define vkCreateDescriptorPool p_vkCreateDescriptorPool
#define vkDestroyDescriptorPool p_vkDestroyDescriptorPool
#define vkAllocateDescriptorSets p_vkAllocateDescriptorSets
#define vkUpdateDescriptorSets p_vkUpdateDescriptorSets
#define vkCmdPipelineBarrier p_vkCmdPipelineBarrier
#define vkCmdCopyBufferToImage p_vkCmdCopyBufferToImage
#define vkCmdCopyImageToBuffer p_vkCmdCopyImageToBuffer
#define vkCmdBindPipeline p_vkCmdBindPipeline
#define vkCmdBindDescriptorSets p_vkCmdBindDescriptorSets
#define vkCmdPushConstants p_vkCmdPushConstants
#define vkCmdDispatch p_vkCmdDispatch
#define vkCreateRenderPass p_vkCreateRenderPass
#define vkDestroyRenderPass p_vkDestroyRenderPass
#define vkCreateFramebuffer p_vkCreateFramebuffer
#define vkDestroyFramebuffer p_vkDestroyFramebuffer
#define vkCreateGraphicsPipelines p_vkCreateGraphicsPipelines
#define vkCmdBeginRenderPass p_vkCmdBeginRenderPass
#define vkCmdEndRenderPass p_vkCmdEndRenderPass
#define vkCmdDraw p_vkCmdDraw
#define vkGetImageSubresourceLayout p_vkGetImageSubresourceLayout

#endif
