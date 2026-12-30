/* stride_vulkan.h -- Vulkan compute backend for Stride (--vulkan).
 *
 * Mirrors the execution contract of stride_gpu_compute.h (the GLES
 * transform-feedback backend) with native Vulkan storage buffers:
 * generated code uploads SoA field columns to SSBOs, dispatches
 * compute shaders (SPIR-V compiled at build time by glslangValidator
 * and embedded in the generated C), and downloads on sync points.
 * Failures before dispatch return 0 so the CPU loop runs instead;
 * failures after submission are fatal (exit) because the GPU may
 * already have executed -- exactly like the GL path's store checks.
 *
 * Buffers live in HOST_VISIBLE memory (coherent when available), so
 * upload/download are plain memcpy; this is a correctness-first
 * backend (validated bit-exact vs CPU on Mesa lavapipe). Linking:
 * -lvulkan (MinGW: -lvulkan-1). Headers: vendored under
 * runtime/vulkan/ (Khronos Vulkan-Headers; see docs/SPEC.md).
 *
 * Set STRIDE_VK_DEBUG=1 to log each dispatch to stderr (the test
 * suite uses this to prove the GPU path actually ran).
 */
#ifndef STRIDE_VULKAN_H
#define STRIDE_VULKAN_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vulkan/vulkan.h"

typedef struct {
    VkBuffer buf;
    VkDeviceMemory mem;
    void *mapped;
    size_t cap_bytes;
    size_t elem_size;
    size_t count;  /* elements currently valid in the buffer */
    int coherent;
} StrideVkBuf;

typedef struct {
    VkPipeline pipe;
    VkPipelineLayout layout;
    VkDescriptorSetLayout dsl;
    uint32_t push_size;
    int nbind;
} StrideVkPipe;

static VkInstance g_vk_inst;
static VkPhysicalDevice g_vk_phys;
static VkDevice g_vk_dev;
static VkQueue g_vk_queue;
static VkCommandPool g_vk_pool;
static uint32_t g_vk_max_push;
static int g_vk_state; /* 0 = uninit, 1 = ready, -1 = unavailable */
static unsigned long g_vk_dispatches;

static int stride_vk_init(void) {
    if (g_vk_state != 0) return g_vk_state == 1;
    g_vk_state = -1;
    VkApplicationInfo app;
    memset(&app, 0, sizeof app);
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.apiVersion = VK_API_VERSION_1_0;
    app.pApplicationName = "stride";
    VkInstanceCreateInfo ii;
    memset(&ii, 0, sizeof ii);
    ii.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ii.pApplicationInfo = &app;
    if (vkCreateInstance(&ii, NULL, &g_vk_inst) != VK_SUCCESS) return 0;
    uint32_t ndev = 0;
    if (vkEnumeratePhysicalDevices(g_vk_inst, &ndev, NULL) != VK_SUCCESS || ndev == 0)
        return 0;
    VkPhysicalDevice *devs = (VkPhysicalDevice *)malloc(ndev * sizeof(VkPhysicalDevice));
    if (!devs) return 0;
    if (vkEnumeratePhysicalDevices(g_vk_inst, &ndev, devs) != VK_SUCCESS) {
        free(devs);
        return 0;
    }
    VkPhysicalDevice best = VK_NULL_HANDLE;
    uint32_t best_qfam = 0;
    int best_score = -1;
    for (uint32_t d = 0; d < ndev; d++) {
        VkPhysicalDeviceProperties props;
        vkGetPhysicalDeviceProperties(devs[d], &props);
        int score = props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 4
                  : props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 3
                  : props.deviceType == VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU ? 2
                  : props.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU ? 1 : 0;
        uint32_t nq = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(devs[d], &nq, NULL);
        if (nq == 0) continue;
        VkQueueFamilyProperties *qps =
            (VkQueueFamilyProperties *)malloc(nq * sizeof(VkQueueFamilyProperties));
        if (!qps) continue;
        vkGetPhysicalDeviceQueueFamilyProperties(devs[d], &nq, qps);
        for (uint32_t q = 0; q < nq; q++) {
            if ((qps[q].queueFlags & VK_QUEUE_COMPUTE_BIT) && score > best_score) {
                best = devs[d];
                best_qfam = q;
                best_score = score;
            }
        }
        free(qps);
    }
    free(devs);
    if (best == VK_NULL_HANDLE) return 0;
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qi;
    memset(&qi, 0, sizeof qi);
    qi.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qi.queueFamilyIndex = best_qfam;
    qi.queueCount = 1;
    qi.pQueuePriorities = &prio;
    VkDeviceCreateInfo di;
    memset(&di, 0, sizeof di);
    di.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    di.queueCreateInfoCount = 1;
    di.pQueueCreateInfos = &qi;
    if (vkCreateDevice(best, &di, NULL, &g_vk_dev) != VK_SUCCESS) return 0;
    g_vk_phys = best;
    vkGetDeviceQueue(g_vk_dev, best_qfam, 0, &g_vk_queue);
    VkPhysicalDeviceProperties lim;
    vkGetPhysicalDeviceProperties(best, &lim);
    g_vk_max_push = lim.limits.maxPushConstantsSize;
    VkCommandPoolCreateInfo cpi;
    memset(&cpi, 0, sizeof cpi);
    cpi.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    cpi.queueFamilyIndex = best_qfam;
    if (vkCreateCommandPool(g_vk_dev, &cpi, NULL, &g_vk_pool) != VK_SUCCESS) return 0;
    g_vk_state = 1;
    return 1;
}

/* Same entry point the generated kernel wrappers probe (defined by
 * stride_gpu_compute.h on the GL backend). */
static int stride_gpu_compute_available(void) { return stride_vk_init(); }

static uint32_t stride_vk_mem_type(uint32_t filter, VkMemoryPropertyFlags want) {
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(g_vk_phys, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
        if ((filter & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want)
            return i;
    return UINT32_MAX;
}

static void stride_vk_buf_destroy(StrideVkBuf *b) {
    if (b->mapped) vkUnmapMemory(g_vk_dev, b->mem);
    if (b->buf) vkDestroyBuffer(g_vk_dev, b->buf, NULL);
    if (b->mem) vkFreeMemory(g_vk_dev, b->mem, NULL);
    memset(b, 0, sizeof *b);
}

static int stride_vk_buf_create(StrideVkBuf *b, size_t bytes, size_t elem_size,
                                const void *data) {
    stride_vk_buf_destroy(b);
    VkBufferCreateInfo ci;
    memset(&ci, 0, sizeof ci);
    ci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    ci.size = (VkDeviceSize)bytes;
    ci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT
             | VK_BUFFER_USAGE_TRANSFER_DST_BIT
             | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VkBuffer buf = VK_NULL_HANDLE;
    if (vkCreateBuffer(g_vk_dev, &ci, NULL, &buf) != VK_SUCCESS) return 0;
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(g_vk_dev, buf, &req);
    uint32_t mt = stride_vk_mem_type(req.memoryTypeBits,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    int coherent = 1;
    if (mt == UINT32_MAX) {
        coherent = 0;
        mt = stride_vk_mem_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    }
    if (mt == UINT32_MAX) {
        vkDestroyBuffer(g_vk_dev, buf, NULL);
        return 0;
    }
    VkMemoryAllocateInfo ai;
    memset(&ai, 0, sizeof ai);
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.allocationSize = req.size;
    ai.memoryTypeIndex = mt;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    if (vkAllocateMemory(g_vk_dev, &ai, NULL, &mem) != VK_SUCCESS) {
        vkDestroyBuffer(g_vk_dev, buf, NULL);
        return 0;
    }
    if (vkBindBufferMemory(g_vk_dev, buf, mem, 0) != VK_SUCCESS) {
        vkFreeMemory(g_vk_dev, mem, NULL);
        vkDestroyBuffer(g_vk_dev, buf, NULL);
        return 0;
    }
    void *mapped = NULL;
    if (vkMapMemory(g_vk_dev, mem, 0, VK_WHOLE_SIZE, 0, &mapped) != VK_SUCCESS) {
        vkFreeMemory(g_vk_dev, mem, NULL);
        vkDestroyBuffer(g_vk_dev, buf, NULL);
        return 0;
    }
    memcpy(mapped, data, bytes);
    if (!coherent) {
        VkMappedMemoryRange rng;
        memset(&rng, 0, sizeof rng);
        rng.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
        rng.memory = mem;
        rng.size = VK_WHOLE_SIZE;
        vkFlushMappedMemoryRanges(g_vk_dev, 1, &rng);
    }
    b->buf = buf;
    b->mem = mem;
    b->mapped = mapped;
    b->cap_bytes = bytes;
    b->elem_size = elem_size;
    b->count = elem_size ? bytes / elem_size : 0;
    b->coherent = coherent;
    return 1;
}

static int stride_vk_buf_upload(StrideVkBuf *b, size_t count, size_t elem_size,
                                const void *data) {
    if (!stride_vk_init()) return 0;
    size_t bytes = count * elem_size;
    if (bytes == 0) return 1;
    if (!b->buf || b->cap_bytes < bytes || b->elem_size != elem_size)
        return stride_vk_buf_create(b, bytes, elem_size, data);
    memcpy(b->mapped, data, bytes);
    b->count = count;
    if (!b->coherent) {
        VkMappedMemoryRange rng;
        memset(&rng, 0, sizeof rng);
        rng.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
        rng.memory = b->mem;
        rng.size = VK_WHOLE_SIZE;
        vkFlushMappedMemoryRanges(g_vk_dev, 1, &rng);
    }
    return 1;
}

static int stride_vk_buf_fetch(const StrideVkBuf *b, size_t count, size_t elem_size,
                               void *out) {
    if (!stride_vk_init()) return 0;
    size_t bytes = count * elem_size;
    if (!b->buf || !b->mapped || bytes > b->cap_bytes) return 0;
    if (!b->coherent) {
        VkMappedMemoryRange rng;
        memset(&rng, 0, sizeof rng);
        rng.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
        rng.memory = b->mem;
        rng.size = VK_WHOLE_SIZE;
        vkInvalidateMappedMemoryRanges(g_vk_dev, 1, &rng);
    }
    memcpy(out, b->mapped, bytes);
    return 1;
}

static int stride_vk_make_pipeline(StrideVkPipe *p, const uint32_t *spv,
                                   size_t words, int nbind, uint32_t push_size) {
    if (!stride_vk_init()) return 0;
    memset(p, 0, sizeof *p);
    if (nbind < 1 || push_size > g_vk_max_push) return 0;
    VkDescriptorSetLayoutBinding *bindings = (VkDescriptorSetLayoutBinding *)
        calloc((size_t)nbind, sizeof(VkDescriptorSetLayoutBinding));
    if (!bindings) return 0;
    for (int i = 0; i < nbind; i++) {
        bindings[i].binding = (uint32_t)i;
        bindings[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        bindings[i].descriptorCount = 1;
        bindings[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo dci;
    memset(&dci, 0, sizeof dci);
    dci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    dci.bindingCount = (uint32_t)nbind;
    dci.pBindings = bindings;
    VkDescriptorSetLayout dsl = VK_NULL_HANDLE;
    VkResult r = vkCreateDescriptorSetLayout(g_vk_dev, &dci, NULL, &dsl);
    free(bindings);
    if (r != VK_SUCCESS) return 0;
    VkPushConstantRange pcr;
    memset(&pcr, 0, sizeof pcr);
    pcr.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    pcr.size = push_size;
    VkPipelineLayoutCreateInfo lci;
    memset(&lci, 0, sizeof lci);
    lci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    lci.setLayoutCount = 1;
    lci.pSetLayouts = &dsl;
    lci.pushConstantRangeCount = push_size ? 1 : 0;
    lci.pPushConstantRanges = push_size ? &pcr : NULL;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    if (vkCreatePipelineLayout(g_vk_dev, &lci, NULL, &layout) != VK_SUCCESS) {
        vkDestroyDescriptorSetLayout(g_vk_dev, dsl, NULL);
        return 0;
    }
    VkShaderModuleCreateInfo sci;
    memset(&sci, 0, sizeof sci);
    sci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    sci.codeSize = words * sizeof(uint32_t);
    sci.pCode = spv;
    VkShaderModule mod = VK_NULL_HANDLE;
    if (vkCreateShaderModule(g_vk_dev, &sci, NULL, &mod) != VK_SUCCESS) {
        vkDestroyPipelineLayout(g_vk_dev, layout, NULL);
        vkDestroyDescriptorSetLayout(g_vk_dev, dsl, NULL);
        return 0;
    }
    VkPipelineShaderStageCreateInfo stage;
    memset(&stage, 0, sizeof stage);
    stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    stage.module = mod;
    stage.pName = "main";
    VkComputePipelineCreateInfo pci;
    memset(&pci, 0, sizeof pci);
    pci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    pci.stage = stage;
    pci.layout = layout;
    VkPipeline pipe = VK_NULL_HANDLE;
    r = vkCreateComputePipelines(g_vk_dev, VK_NULL_HANDLE, 1, &pci, NULL, &pipe);
    vkDestroyShaderModule(g_vk_dev, mod, NULL);
    if (r != VK_SUCCESS) {
        vkDestroyPipelineLayout(g_vk_dev, layout, NULL);
        vkDestroyDescriptorSetLayout(g_vk_dev, dsl, NULL);
        return 0;
    }
    p->pipe = pipe;
    p->layout = layout;
    p->dsl = dsl;
    p->push_size = push_size;
    p->nbind = nbind;
    return 1;
}

static int stride_vk_dispatch(StrideVkPipe *p, StrideVkBuf **bufs, int nbind,
                              const void *push, uint32_t push_size,
                              uint32_t groups) {
    if (!stride_vk_init()) return 0;
    if (nbind != p->nbind || push_size != p->push_size) return 0;
    for (int i = 0; i < nbind; i++)
        if (!bufs[i]->buf) return 0;
    VkDescriptorPoolSize pool_size;
    pool_size.type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    pool_size.descriptorCount = (uint32_t)nbind;
    VkDescriptorPoolCreateInfo poci;
    memset(&poci, 0, sizeof poci);
    poci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    poci.maxSets = 1;
    poci.poolSizeCount = 1;
    poci.pPoolSizes = &pool_size;
    VkDescriptorPool pool = VK_NULL_HANDLE;
    if (vkCreateDescriptorPool(g_vk_dev, &poci, NULL, &pool) != VK_SUCCESS) return 0;
    VkDescriptorSetLayout layouts[1] = { p->dsl };
    VkDescriptorSetAllocateInfo sai;
    memset(&sai, 0, sizeof sai);
    sai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    sai.descriptorPool = pool;
    sai.descriptorSetCount = 1;
    sai.pSetLayouts = layouts;
    VkDescriptorSet set = VK_NULL_HANDLE;
    if (vkAllocateDescriptorSets(g_vk_dev, &sai, &set) != VK_SUCCESS) {
        vkDestroyDescriptorPool(g_vk_dev, pool, NULL);
        return 0;
    }
    VkDescriptorBufferInfo *infos = (VkDescriptorBufferInfo *)
        calloc((size_t)nbind, sizeof(VkDescriptorBufferInfo));
    VkWriteDescriptorSet *writes = (VkWriteDescriptorSet *)
        calloc((size_t)nbind, sizeof(VkWriteDescriptorSet));
    if (!infos || !writes) {
        free(infos);
        free(writes);
        vkDestroyDescriptorPool(g_vk_dev, pool, NULL);
        return 0;
    }
    for (int i = 0; i < nbind; i++) {
        infos[i].buffer = bufs[i]->buf;
        infos[i].offset = 0;
        infos[i].range = VK_WHOLE_SIZE;
        writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        writes[i].dstSet = set;
        writes[i].dstBinding = (uint32_t)i;
        writes[i].dstArrayElement = 0;
        writes[i].descriptorCount = 1;
        writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        writes[i].pBufferInfo = &infos[i];
    }
    vkUpdateDescriptorSets(g_vk_dev, (uint32_t)nbind, writes, 0, NULL);
    free(infos);
    free(writes);
    VkCommandBufferAllocateInfo cai;
    memset(&cai, 0, sizeof cai);
    cai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cai.commandPool = g_vk_pool;
    cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cai.commandBufferCount = 1;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    if (vkAllocateCommandBuffers(g_vk_dev, &cai, &cmd) != VK_SUCCESS) {
        vkDestroyDescriptorPool(g_vk_dev, pool, NULL);
        return 0;
    }
    VkCommandBufferBeginInfo bi;
    memset(&bi, 0, sizeof bi);
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    int ok = vkBeginCommandBuffer(cmd, &bi) == VK_SUCCESS;
    if (ok) {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p->pipe);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p->layout,
                                0, 1, &set, 0, NULL);
        if (push_size)
            vkCmdPushConstants(cmd, p->layout, VK_SHADER_STAGE_COMPUTE_BIT,
                               0, push_size, push);
        vkCmdDispatch(cmd, groups, 1, 1);
        ok = vkEndCommandBuffer(cmd) == VK_SUCCESS;
    }
    if (!ok) {
        vkFreeCommandBuffers(g_vk_dev, g_vk_pool, 1, &cmd);
        vkDestroyDescriptorPool(g_vk_dev, pool, NULL);
        return 0;
    }
    VkSubmitInfo si;
    memset(&si, 0, sizeof si);
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    if (vkQueueSubmit(g_vk_queue, 1, &si, VK_NULL_HANDLE) != VK_SUCCESS) {
        vkFreeCommandBuffers(g_vk_dev, g_vk_pool, 1, &cmd);
        vkDestroyDescriptorPool(g_vk_dev, pool, NULL);
        return 0;
    }
    /* Submitted: the GPU may run the kernel, so no CPU fallback from
     * here on -- mirror the GL backend's post-dispatch fatal checks. */
    if (vkQueueWaitIdle(g_vk_queue) != VK_SUCCESS) {
        fprintf(stderr, "[stride-vk] queue wait failed after dispatch\n");
        exit(1);
    }
    g_vk_dispatches++;
    if (getenv("STRIDE_VK_DEBUG"))
        fprintf(stderr, "[stride-vk] dispatch #%lu groups=%u\n",
                g_vk_dispatches, groups);
    vkFreeCommandBuffers(g_vk_dev, g_vk_pool, 1, &cmd);
    vkDestroyDescriptorPool(g_vk_dev, pool, NULL);
    return 1;
}

#endif /* STRIDE_VULKAN_H */
