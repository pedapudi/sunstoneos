/* SPDX-License-Identifier: MIT */
#include "workload.h"
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

enum {
    WORKGROUPS = 2,
    LOCAL_SIZE = 32,
    GUARD_WORDS = 2,
    COMPUTE_WORDS = WORKGROUPS * LOCAL_SIZE + 2 * GUARD_WORDS,
    TRANSFER_WORDS = 32,
    COPY_SRC = 7,
    COPY_DST = 4,
    COPY_WORDS = 24,
};

#define DEVICE_API(X) \
    X(DestroyDevice) X(GetDeviceQueue) X(CreateBuffer) X(GetBufferMemoryRequirements) \
    X(AllocateMemory) X(BindBufferMemory) X(MapMemory) X(UnmapMemory) X(DestroyBuffer) X(FreeMemory) \
    X(CreateDescriptorSetLayout) X(DestroyDescriptorSetLayout) X(CreateDescriptorPool) X(DestroyDescriptorPool) \
    X(AllocateDescriptorSets) X(UpdateDescriptorSets) X(CreatePipelineLayout) X(DestroyPipelineLayout) \
    X(CreateShaderModule) X(DestroyShaderModule) X(CreateComputePipelines) X(DestroyPipeline) \
    X(CreateCommandPool) X(DestroyCommandPool) X(AllocateCommandBuffers) X(BeginCommandBuffer) X(EndCommandBuffer) \
    X(CmdBindPipeline) X(CmdBindDescriptorSets) X(CmdDispatch) X(CmdCopyBuffer) X(CmdPipelineBarrier) \
    X(CmdPushConstants) X(CreateSemaphore) X(DestroySemaphore) X(CreateFence) X(DestroyFence) \
    X(ResetFences) X(QueueSubmit) X(WaitForFences)

struct driver {
#define MEMBER(name) PFN_vk##name name;
    DEVICE_API(MEMBER)
#undef MEMBER
    VkPhysicalDeviceMemoryProperties memory;
    VkDevice device;
};

struct buffer {
    VkBuffer buffer;
    VkDeviceMemory memory;
    uint32_t *words;
};

static VkResult make_buffer(const struct driver *v, struct buffer *b, size_t words, VkBufferUsageFlags usage)
{
    const VkBufferCreateInfo create = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = words * sizeof(uint32_t),
        .usage = usage,
    };
    VkResult r = v->CreateBuffer(v->device, &create, NULL, &b->buffer);
    if (r != VK_SUCCESS) return r;
    VkMemoryRequirements req;
    v->GetBufferMemoryRequirements(v->device, b->buffer, &req);
    const VkMemoryPropertyFlags required =
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    for (uint32_t i = 0; i < v->memory.memoryTypeCount; ++i) {
        if (!(req.memoryTypeBits & (1u << i)) || (v->memory.memoryTypes[i].propertyFlags & required) != required)
            continue;
        const VkMemoryAllocateInfo allocate = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .allocationSize = req.size,
            .memoryTypeIndex = i,
        };
        r = v->AllocateMemory(v->device, &allocate, NULL, &b->memory);
        if (r != VK_SUCCESS) return r;
        r = v->BindBufferMemory(v->device, b->buffer, b->memory, 0);
        if (r != VK_SUCCESS) return r;
        void *mapped;
        r = v->MapMemory(v->device, b->memory, 0, VK_WHOLE_SIZE, 0, &mapped);
        if (r == VK_SUCCESS) b->words = mapped;
        return r;
    }
    return VK_ERROR_FEATURE_NOT_PRESENT;
}

static uint32_t initial(unsigned i)
{
    return UINT32_C(0x12345678) + i * UINT32_C(0x01010101);
}

static uint32_t transformed(unsigned i)
{
    if (i < GUARD_WORDS || i >= COMPUTE_WORDS - GUARD_WORDS) return initial(i);
    return initial(i) * 17 + 23;
}

static void host_read(const struct driver *v, VkCommandBuffer cmd, VkPipelineStageFlags stage, VkAccessFlags access)
{
    const VkMemoryBarrier barrier = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = access,
        .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
    };
    v->CmdPipelineBarrier(cmd, stage, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &barrier, 0, NULL, 0, NULL);
}

enum {
    FILTER_WIDTH = 128, FILTER_HEIGHT = 64, FILTER_TAPS = 32, FILTER_CHANNELS = 4,
    FILTER_SOURCE_WIDTH = FILTER_WIDTH + FILTER_TAPS - 1,
    FILTER_SOURCE_WORDS = COMPUTE_FILTER_JOBS * FILTER_HEIGHT * FILTER_SOURCE_WIDTH * FILTER_CHANNELS,
    FILTER_RESULT_WORDS = COMPUTE_FILTER_JOBS * COMPUTE_FILTER_WORDS_PER_JOB,
    FILTER_WORDS = FILTER_TAPS + FILTER_SOURCE_WORDS + FILTER_RESULT_WORDS,
};

_Static_assert(FILTER_WIDTH * FILTER_HEIGHT * FILTER_CHANNELS == COMPUTE_FILTER_WORDS_PER_JOB,
               "filter result dimensions match the receipt");
_Static_assert(COMPUTE_FILTER_WORDS_PER_JOB * FILTER_TAPS == COMPUTE_FILTER_MACS_PER_JOB,
               "filter work matches the receipt");

static uint32_t filter_pixel(unsigned i, unsigned round)
{
    return 1 + ((i ^ (i >> 8)) * 83u + round * 53u) % 255u;
}

static uint32_t filter_weight(unsigned tap)
{
    return 1 + (tap < FILTER_TAPS / 2 ? tap : FILTER_TAPS - 1 - tap);
}

static void prepare_filter(float *buffer, unsigned round, unsigned source_period)
{
    for (unsigned i = 0; i < FILTER_TAPS; ++i) buffer[i] = (float)filter_weight(i);
    for (unsigned i = 0; i < FILTER_SOURCE_WORDS; ++i)
        buffer[FILTER_TAPS + i] = (float)filter_pixel(i % source_period, round);
    memset(&buffer[FILTER_TAPS + FILTER_SOURCE_WORDS], 0, FILTER_RESULT_WORDS * sizeof(float));
}

static void verify_filter(const float *buffer, unsigned round, unsigned source_rows,
                          struct compute_filter_result *out)
{
    const float *result = &buffer[FILTER_TAPS + FILTER_SOURCE_WORDS];
    for (unsigned row = 0; row < COMPUTE_FILTER_JOBS * FILTER_HEIGHT; ++row) {
        const unsigned source_row = row % source_rows;
        for (unsigned x = 0; x < FILTER_WIDTH; ++x) {
            for (unsigned channel = 0; channel < FILTER_CHANNELS; ++channel) {
                const unsigned source = (source_row * FILTER_SOURCE_WIDTH + x) * FILTER_CHANNELS + channel;
                uint32_t expected = 0;
                for (unsigned tap = 0; tap < FILTER_TAPS; ++tap)
                    expected += filter_pixel(source + tap * FILTER_CHANNELS, round) * filter_weight(tap);
                const unsigned at = (row * FILTER_WIDTH + x) * FILTER_CHANNELS + channel;
                out->common.compute_differences += result[at] != (float)expected;
            }
        }
    }
    out->checked_words += FILTER_RESULT_WORDS;
}

static void run(PFN_vkGetInstanceProcAddr gipa, const uint32_t *code, size_t bytes,
                struct compute_transfer_result *out, struct compute_filter_result *filter,
                enum compute_filter_mode filter_mode, uint64_t (*now_us)(void), uint64_t (*read_kicks)(void))
{
    *out = (struct compute_transfer_result){.magic = COMPUTE_TRANSFER_MAGIC, .version = filter ? 2 : 1};
    VkInstance instance = VK_NULL_HANDLE;
    PFN_vkDestroyInstance destroy_instance = NULL;
    struct driver v = {0};
    struct buffer source = {0}, destination = {0};
    VkQueueFamilyProperties *families = NULL;
    VkDescriptorSetLayout set_layout = VK_NULL_HANDLE;
    VkDescriptorPool descriptor_pool = VK_NULL_HANDLE;
    VkPipelineLayout layout = VK_NULL_HANDLE;
    VkShaderModule shader = VK_NULL_HANDLE;
    VkPipeline pipeline = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkSemaphore ready = VK_NULL_HANDLE;
    VkFence fence[2] = {0};
    bool filter_in_flight = false;
#define CHECK(call) do { VkResult status = (call); if (status != VK_SUCCESS) { \
    out->vk_result = status; out->failure_line = __LINE__; goto cleanup; } } while (0)
#define INSTANCE(name) PFN_vk##name name = (PFN_vk##name)gipa(instance, "vk" #name); \
    if (!name) { CHECK(VK_ERROR_INITIALIZATION_FAILED); }
    INSTANCE(CreateInstance);
    const VkApplicationInfo application = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_2};
    const VkInstanceCreateInfo instance_info = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &application};
    CHECK(CreateInstance(&instance_info, NULL, &instance));
    INSTANCE(DestroyInstance);
    destroy_instance = DestroyInstance;
    INSTANCE(EnumeratePhysicalDevices);
    INSTANCE(GetPhysicalDeviceProperties);
    INSTANCE(GetPhysicalDeviceQueueFamilyProperties);
    INSTANCE(GetPhysicalDeviceMemoryProperties);
    INSTANCE(CreateDevice);
    INSTANCE(GetDeviceProcAddr);

    uint32_t count = 1;
    VkPhysicalDevice physical;
    VkResult listed = EnumeratePhysicalDevices(instance, &count, &physical);
    if (listed != VK_INCOMPLETE) CHECK(listed);
    if (!count) CHECK(VK_ERROR_INITIALIZATION_FAILED);
    VkPhysicalDeviceProperties properties;
    GetPhysicalDeviceProperties(physical, &properties);
    memcpy(out->device, properties.deviceName, sizeof out->device);
    GetPhysicalDeviceMemoryProperties(physical, &v.memory);
    GetPhysicalDeviceQueueFamilyProperties(physical, &count, NULL);
    families = calloc(count, sizeof *families);
    if (!families) CHECK(VK_ERROR_OUT_OF_HOST_MEMORY);
    GetPhysicalDeviceQueueFamilyProperties(physical, &count, families);
    uint32_t family = 0;
    /* Vulkan compute queues support transfer operations. */
    while (family < count && !(families[family].queueFlags & VK_QUEUE_COMPUTE_BIT)) ++family;
    if (family == count) CHECK(VK_ERROR_FEATURE_NOT_PRESENT);
    const float priority = 1;
    const VkDeviceQueueCreateInfo queue_info = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &priority,
    };
    const VkDeviceCreateInfo device_info = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue_info,
    };
    CHECK(CreateDevice(physical, &device_info, NULL, &v.device));
#define LOAD(name) v.name = (PFN_vk##name)GetDeviceProcAddr(v.device, "vk" #name); \
    if (!v.name) { CHECK(VK_ERROR_INITIALIZATION_FAILED); }
    DEVICE_API(LOAD)
#undef LOAD

    VkQueue queue;
    v.GetDeviceQueue(v.device, family, 0, &queue);
    const uint32_t sentinel = UINT32_C(0xedcba987);
    if (filter) {
        CHECK(make_buffer(&v, &source, FILTER_WORDS, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT));
    } else {
        CHECK(make_buffer(&v, &source, COMPUTE_WORDS,
                          VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT));
        CHECK(make_buffer(&v, &destination, TRANSFER_WORDS, VK_BUFFER_USAGE_TRANSFER_DST_BIT));
        for (unsigned i = 0; i < COMPUTE_WORDS; ++i) source.words[i] = initial(i);
        for (unsigned i = 0; i < TRANSFER_WORDS; ++i) destination.words[i] = sentinel;
    }

    const VkDescriptorSetLayoutBinding binding = {
        .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        .descriptorCount = 1,
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
    };
    const VkDescriptorSetLayoutCreateInfo set_layout_info = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .bindingCount = 1, .pBindings = &binding,
    };
    CHECK(v.CreateDescriptorSetLayout(v.device, &set_layout_info, NULL, &set_layout));
    const VkDescriptorPoolSize pool_size = {
        .type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 1,
    };
    const VkDescriptorPoolCreateInfo descriptor_pool_info = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &pool_size,
    };
    CHECK(v.CreateDescriptorPool(v.device, &descriptor_pool_info, NULL, &descriptor_pool));
    const VkDescriptorSetAllocateInfo descriptor_info = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = descriptor_pool, .descriptorSetCount = 1, .pSetLayouts = &set_layout,
    };
    VkDescriptorSet set;
    CHECK(v.AllocateDescriptorSets(v.device, &descriptor_info, &set));
    const VkDescriptorBufferInfo descriptor = {.buffer = source.buffer, .range = VK_WHOLE_SIZE};
    const VkWriteDescriptorSet write = {
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = set, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
        .pBufferInfo = &descriptor,
    };
    v.UpdateDescriptorSets(v.device, 1, &write, 0, NULL);
    const VkPushConstantRange push = {.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT, .size = sizeof(uint32_t)};
    const VkPipelineLayoutCreateInfo layout_info = {
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .setLayoutCount = 1, .pSetLayouts = &set_layout,
        .pushConstantRangeCount = filter != NULL, .pPushConstantRanges = filter ? &push : NULL,
    };
    CHECK(v.CreatePipelineLayout(v.device, &layout_info, NULL, &layout));
    const VkShaderModuleCreateInfo shader_info = {
        .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = bytes, .pCode = code,
    };
    CHECK(v.CreateShaderModule(v.device, &shader_info, NULL, &shader));
    const VkComputePipelineCreateInfo pipeline_info = {
        .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
        .stage = {
            .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = shader, .pName = "main",
        },
        .layout = layout,
    };
    CHECK(v.CreateComputePipelines(v.device, VK_NULL_HANDLE, 1, &pipeline_info, NULL, &pipeline));

    const VkCommandPoolCreateInfo pool_info = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = family,
    };
    CHECK(v.CreateCommandPool(v.device, &pool_info, NULL, &pool));
    const bool framing = filter_mode == COMPUTE_FILTER_FRAMING_COMPARE;
    const VkCommandBufferAllocateInfo commands = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
        .commandBufferCount = filter ? COMPUTE_FILTER_JOBS + framing : 2,
    };
    VkCommandBuffer command[COMPUTE_FILTER_JOBS + 1];
    CHECK(v.AllocateCommandBuffers(v.device, &commands, command));
    const VkCommandBufferBeginInfo begin = {
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = filter ? 0 : VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
    };
    const VkFenceCreateInfo fence_info = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    if (filter) {
        for (uint32_t i = 0; i < commands.commandBufferCount; ++i) {
            const bool combined = i == COMPUTE_FILTER_JOBS;
            const uint32_t first = combined ? 0 : i;
            const uint32_t end = combined ? COMPUTE_FILTER_JOBS : i + 1;
            CHECK(v.BeginCommandBuffer(command[i], &begin));
            v.CmdBindPipeline(command[i], VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
            v.CmdBindDescriptorSets(command[i], VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, NULL);
            for (uint32_t image = first; image < end; ++image) {
                /* The locality shader uses bit three to restrict source addresses. */
                uint32_t packed = image | (filter_mode == COMPUTE_FILTER_LOCALITY_SHORT ? COMPUTE_FILTER_JOBS : 0);
                v.CmdPushConstants(command[i], layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(packed), &packed);
                v.CmdDispatch(command[i], FILTER_WIDTH / 8, FILTER_HEIGHT / 4, 1);
            }
            if (end == COMPUTE_FILTER_JOBS)
                host_read(&v, command[i], VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT);
            CHECK(v.EndCommandBuffer(command[i]));
        }
        CHECK(v.CreateFence(v.device, &fence_info, NULL, &fence[0]));
        const VkSubmitInfo batch = {
            .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
            .commandBufferCount = COMPUTE_FILTER_JOBS, .pCommandBuffers = command,
        };
        const VkSubmitInfo combined = {
            .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
            .commandBufferCount = 1, .pCommandBuffers = &command[COMPUTE_FILTER_JOBS],
        };
        const unsigned cohorts = compute_filter_cohorts(filter_mode);
        const bool locality = filter_mode == COMPUTE_FILTER_LOCALITY_FULL || filter_mode == COMPUTE_FILTER_LOCALITY_SHORT;
        const unsigned source_rows = locality ? 4 : COMPUTE_FILTER_JOBS * FILTER_HEIGHT;
        const unsigned source_period = source_rows * FILTER_SOURCE_WIDTH * FILTER_CHANNELS;
        VkSubmitInfo singles[COMPUTE_FILTER_JOBS];
        for (uint32_t i = 0; i < COMPUTE_FILTER_JOBS; ++i) {
            singles[i] = batch;
            singles[i].commandBufferCount = 1;
            singles[i].pCommandBuffers = &command[i];
        }
        if (cohorts == 2) {
            filter[1].common = *out;
            if (framing) filter[1].common.version = 3;
        }
        for (unsigned round = 0; round < COMPUTE_FILTER_ROUNDS; ++round) {
            for (unsigned slot = 0; slot < cohorts; ++slot) {
                const unsigned alternate = cohorts == 2 && ((round + slot) & 1u);
                struct compute_filter_result *sample = &filter[alternate];
                out = &sample->common;
                prepare_filter((float *)source.words, round, source_period);
                const uint64_t kicks_before = read_kicks ? read_kicks() : 0;
                if (kicks_before == UINT64_MAX) CHECK(VK_ERROR_DEVICE_LOST);
                const uint64_t start = now_us();
                const VkSubmitInfo *submits = &batch;
                if (alternate) submits = framing ? &combined : singles;
                const unsigned submit_count = alternate && !framing ? COMPUTE_FILTER_JOBS : 1;
                for (unsigned i = 0; i < submit_count; ++i) {
                    const VkFence completion = i + 1 == submit_count ? fence[0] : VK_NULL_HANDLE;
                    filter_in_flight = true;
                    CHECK(v.QueueSubmit(queue, 1, &submits[i], completion));
                }
                const uint64_t submitted = now_us();
                ++out->submissions;
                CHECK(v.WaitForFences(v.device, 1, fence, VK_TRUE, UINT64_C(1000000000)));
                const uint64_t complete = now_us();
                ++out->fences;
                filter_in_flight = false;
                sample->jobs += COMPUTE_FILTER_JOBS;
                if (round) {
                    sample->submit_us += submitted - start;
                    sample->elapsed_us += complete - start;
                }
                if (read_kicks) {
                    const uint64_t kicks_after = read_kicks();
                    if (kicks_after == UINT64_MAX || kicks_after < kicks_before) CHECK(VK_ERROR_DEVICE_LOST);
                    sample->kicks += kicks_after - kicks_before;
                }
                verify_filter((const float *)source.words, round, source_rows, sample);
                CHECK(v.ResetFences(v.device, 1, fence));
            }
        }
        goto cleanup;
    }
    CHECK(v.BeginCommandBuffer(command[0], &begin));
    v.CmdBindPipeline(command[0], VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
    v.CmdBindDescriptorSets(command[0], VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, NULL);
    v.CmdDispatch(command[0], WORKGROUPS, 1, 1);
    host_read(&v, command[0], VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT);
    CHECK(v.EndCommandBuffer(command[0]));
    CHECK(v.BeginCommandBuffer(command[1], &begin));
    const VkBufferCopy copy = {
        .srcOffset = COPY_SRC * sizeof(uint32_t),
        .dstOffset = COPY_DST * sizeof(uint32_t),
        .size = COPY_WORDS * sizeof(uint32_t),
    };
    v.CmdCopyBuffer(command[1], source.buffer, destination.buffer, 1, &copy);
    host_read(&v, command[1], VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
    CHECK(v.EndCommandBuffer(command[1]));

    const VkSemaphoreCreateInfo semaphore_info = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    CHECK(v.CreateSemaphore(v.device, &semaphore_info, NULL, &ready));
    for (unsigned i = 0; i < 2; ++i) CHECK(v.CreateFence(v.device, &fence_info, NULL, &fence[i]));
    const VkPipelineStageFlags transfer_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    const VkSubmitInfo submit[] = {
        {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &command[0],
         .signalSemaphoreCount = 1, .pSignalSemaphores = &ready},
        {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &command[1],
         .waitSemaphoreCount = 1, .pWaitSemaphores = &ready, .pWaitDstStageMask = &transfer_stage},
    };
    for (unsigned i = 0; i < 2; ++i) {
        CHECK(v.QueueSubmit(queue, 1, &submit[i], fence[i]));
        ++out->submissions;
    }
    for (unsigned i = 0; i < 2; ++i) {
        CHECK(v.WaitForFences(v.device, 1, &fence[i], VK_TRUE, UINT64_C(200000000)));
        ++out->fences;
    }
    for (unsigned i = 0; i < COMPUTE_WORDS; ++i)
        out->compute_differences += source.words[i] != transformed(i);
    for (unsigned i = 0; i < TRANSFER_WORDS; ++i) {
        const uint32_t expected = (i >= COPY_DST && i < COPY_DST + COPY_WORDS)
            ? transformed(i - COPY_DST + COPY_SRC) : sentinel;
        out->transfer_differences += destination.words[i] != expected;
    }

cleanup:
    free(families);
    /* A pending fence gives no permission to retire its resources. */
    if (filter_in_flight || out->submissions != out->fences) return;
    for (unsigned i = 0; i < 2; ++i) if (fence[i]) v.DestroyFence(v.device, fence[i], NULL);
    if (ready) v.DestroySemaphore(v.device, ready, NULL);
    if (pool) v.DestroyCommandPool(v.device, pool, NULL);
    if (pipeline) v.DestroyPipeline(v.device, pipeline, NULL);
    if (shader) v.DestroyShaderModule(v.device, shader, NULL);
    if (layout) v.DestroyPipelineLayout(v.device, layout, NULL);
    if (descriptor_pool) v.DestroyDescriptorPool(v.device, descriptor_pool, NULL);
    if (set_layout) v.DestroyDescriptorSetLayout(v.device, set_layout, NULL);
    struct buffer *buffers[] = {&source, &destination};
    for (unsigned i = 0; i < 2; ++i) {
        struct buffer *b = buffers[i];
        if (b->words) v.UnmapMemory(v.device, b->memory);
        if (b->buffer) v.DestroyBuffer(v.device, b->buffer, NULL);
        if (b->memory) v.FreeMemory(v.device, b->memory, NULL);
    }
    if (v.device && v.DestroyDevice) v.DestroyDevice(v.device, NULL);
    if (instance && destroy_instance) destroy_instance(instance, NULL);
#undef INSTANCE
#undef CHECK
}

void compute_transfer_run(PFN_vkGetInstanceProcAddr gipa, const uint32_t *code,
                          size_t bytes, struct compute_transfer_result *out)
{
    run(gipa, code, bytes, out, NULL, COMPUTE_FILTER_BATCHED, NULL, NULL);
}

void compute_filter_run(PFN_vkGetInstanceProcAddr gipa, const uint32_t *code,
                        size_t bytes, enum compute_filter_mode mode,
                        uint64_t (*now_us)(void), uint64_t (*read_kicks)(void),
                        struct compute_filter_result *out)
{
    for (unsigned i = 0; i < compute_filter_cohorts(mode); ++i) out[i] = (struct compute_filter_result){0};
    run(gipa, code, bytes, &out->common, out, mode, now_us, read_kicks);
}
